// HTTP/HTTPS client core on top of WinHTTP. See http_client.h.
#include "http_client.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <winhttp.h>

#include <algorithm>
#include <chrono>
#include <cstring>

#pragma comment(lib, "winhttp.lib")
#pragma comment(lib, "ws2_32.lib")

#ifndef WINHTTP_OPTION_DECOMPRESSION
#define WINHTTP_OPTION_DECOMPRESSION 118
#define WINHTTP_DECOMPRESSION_FLAG_GZIP 0x00000001
#define WINHTTP_DECOMPRESSION_FLAG_DEFLATE 0x00000002
#define WINHTTP_DECOMPRESSION_FLAG_ALL (WINHTTP_DECOMPRESSION_FLAG_GZIP | WINHTTP_DECOMPRESSION_FLAG_DEFLATE)
#endif
#ifndef WINHTTP_OPTION_ENABLE_HTTP_PROTOCOL
#define WINHTTP_OPTION_ENABLE_HTTP_PROTOCOL 133
#define WINHTTP_PROTOCOL_FLAG_HTTP2 0x1
#endif

namespace httpc {
namespace {

using Clock = std::chrono::steady_clock;

std::atomic<int> g_liveThreads{0};

struct ThreadCounter {
    ThreadCounter() { ++g_liveThreads; }
    ~ThreadCounter() { --g_liveThreads; }
};

enum AbortReason { kNotAborted = 0, kCancelled = 1, kTimedOut = 2, kShutdown = 3 };

std::wstring Widen(const std::string& s) {
    if (s.empty()) return std::wstring();
    const int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), (int)s.size(), nullptr, 0);
    if (n <= 0) return std::wstring();
    std::wstring w((size_t)n, L'\0');
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), (int)s.size(), &w[0], n);
    return w;
}

std::string Narrow(const wchar_t* w, size_t len) {
    if (!w || !len) return std::string();
    const int n = WideCharToMultiByte(CP_UTF8, 0, w, (int)len, nullptr, 0, nullptr, nullptr);
    if (n <= 0) return std::string();
    std::string s((size_t)n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w, (int)len, &s[0], n, nullptr, nullptr);
    return s;
}

std::string ErrorText(DWORD code) {
    wchar_t* buffer = nullptr;
    DWORD flags = FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_IGNORE_INSERTS;
    HMODULE module = nullptr;
    if (code >= WINHTTP_ERROR_BASE && code <= WINHTTP_ERROR_LAST) {
        module = GetModuleHandleW(L"winhttp.dll");
        flags |= FORMAT_MESSAGE_FROM_HMODULE;
    } else {
        flags |= FORMAT_MESSAGE_FROM_SYSTEM;
    }
    const DWORD len = FormatMessageW(flags, module, code, 0, (LPWSTR)&buffer, 0, nullptr);
    std::string text = len ? Narrow(buffer, len) : std::string();
    if (buffer) LocalFree(buffer);
    while (!text.empty() && (text.back() == '\r' || text.back() == '\n' || text.back() == ' ' || text.back() == '.'))
        text.pop_back();
    if (text.empty()) text = "error";
    return text + " (" + std::to_string(code) + ")";
}

bool StartsWithNoCase(const std::string& s, const char* prefix) {
    const size_t n = strlen(prefix);
    return s.size() >= n && _strnicmp(s.c_str(), prefix, n) == 0;
}

bool HasControlChars(const std::string& s) {
    for (unsigned char c : s)
        if (c < 0x20 || c == 0x7f) return true;
    return false;
}

std::string Trim(const std::string& s) {
    size_t b = 0, e = s.size();
    while (b < e && (s[b] == ' ' || s[b] == '\t' || s[b] == '\r' || s[b] == '\n')) ++b;
    while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r' || s[e - 1] == '\n')) --e;
    return s.substr(b, e - b);
}

std::string Lower(std::string s) {
    for (char& c : s)
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
    return s;
}

std::string Upper(std::string s) {
    for (char& c : s)
        if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
    return s;
}

bool ValidHeader(const std::string& h) {
    const size_t colon = h.find(':');
    if (colon == std::string::npos || colon == 0) return false;
    for (size_t i = 0; i < colon; ++i) {
        const unsigned char c = (unsigned char)h[i];
        if (c <= 0x20 || c >= 0x7f) return false; // token characters only
    }
    for (size_t i = colon + 1; i < h.size(); ++i) {
        const unsigned char c = (unsigned char)h[i];
        if ((c < 0x20 && c != '\t') || c == 0x7f) return false; // no CR/LF injection
    }
    return true;
}

bool HeaderNamed(const std::string& h, const char* name) {
    const size_t colon = h.find(':');
    return colon != std::string::npos && Lower(Trim(h.substr(0, colon))) == name;
}

bool ParseBool(const std::string& v, bool* out) {
    if (v == "1" || v == "true") { *out = true; return true; }
    if (v == "0" || v == "false") { *out = false; return true; }
    return false;
}

const char* const kMethods[] = {"GET", "POST", "PUT", "PATCH", "DELETE", "HEAD"};

// Errors that a different proxy mode cannot fix.
bool Definitive(DWORD err) {
    return err == ERROR_WINHTTP_CANNOT_CONNECT || err == ERROR_WINHTTP_NAME_NOT_RESOLVED ||
           err == ERROR_WINHTTP_TIMEOUT || err == ERROR_WINHTTP_SECURE_FAILURE ||
           err == ERROR_WINHTTP_OPERATION_CANCELLED || err == ERROR_WINHTTP_REDIRECT_FAILED ||
           err == ERROR_WINHTTP_CONNECTION_ERROR || err == ERROR_WINHTTP_INVALID_SERVER_RESPONSE;
}

constexpr int kMaxRedirects = 5;

void EnsureWinsock() {
    static const bool ok = [] {
        WSADATA wsa = {};
        return WSAStartup(MAKEWORD(2, 2), &wsa) == 0;
    }();
    (void)ok;
}

bool ParseIpv4Strict(const std::string& s, unsigned char out[4]) {
    int part = 0;
    size_t i = 0;
    while (part < 4) {
        if (i >= s.size() || !isdigit((unsigned char)s[i])) return false;
        // "0177" is octal for Windows (127): reject leading zeros.
        if (s[i] == '0' && i + 1 < s.size() && isdigit((unsigned char)s[i + 1])) return false;
        unsigned v = 0;
        size_t digits = 0;
        while (i < s.size() && isdigit((unsigned char)s[i]) && digits < 4) {
            v = v * 10 + (unsigned)(s[i] - '0');
            ++i;
            ++digits;
        }
        if (v > 255) return false;
        out[part++] = (unsigned char)v;
        if (part < 4) {
            if (i >= s.size() || s[i] != '.') return false;
            ++i;
        }
    }
    return i == s.size();
}

bool IsBlockedIpv4(const unsigned char a[4]) {
    if (a[0] == 0) return true;                                  // 0.0.0.0/8
    if (a[0] == 10) return true;                                 // 10.0.0.0/8
    if (a[0] == 100 && a[1] >= 64 && a[1] <= 127) return true;   // 100.64.0.0/10 (CGNAT)
    if (a[0] == 127) return true;                                // 127.0.0.0/8 (loopback)
    if (a[0] == 169 && a[1] == 254) return true;                 // 169.254.0.0/16 (link-local / metadata)
    if (a[0] == 172 && a[1] >= 16 && a[1] <= 31) return true;    // 172.16.0.0/12
    if (a[0] == 192 && a[1] == 0 && (a[2] == 0 || a[2] == 2)) return true; // 192.0.0.0/24, TEST-NET-1
    if (a[0] == 192 && a[1] == 168) return true;                 // 192.168.0.0/16
    if (a[0] == 198 && (a[1] == 18 || a[1] == 19)) return true;  // 198.18.0.0/15
    if (a[0] == 198 && a[1] == 51 && a[2] == 100) return true;   // TEST-NET-2
    if (a[0] == 203 && a[1] == 0 && a[2] == 113) return true;    // TEST-NET-3
    if (a[0] >= 224) return true;                                // multicast, reserved, broadcast
    return false;
}

bool IsBlockedIpv6(const unsigned char b[16]) {
    bool allZeroPrefix12 = true;
    for (int i = 0; i < 12; ++i)
        if (b[i] != 0) { allZeroPrefix12 = false; break; }
    if (allZeroPrefix12) {
        if (b[12] == 0 && b[13] == 0 && b[14] == 0 && (b[15] == 0 || b[15] == 1)) return true; // ::, ::1
        return true; // deprecated IPv4-compatible ::/96 (also catches ::a.b.c.d)
    }
    bool isV4Mapped = true;
    for (int i = 0; i < 10; ++i)
        if (b[i] != 0) { isV4Mapped = false; break; }
    if (isV4Mapped && b[10] == 0xff && b[11] == 0xff) {
        return IsBlockedIpv4(b + 12); // ::ffff:a.b.c.d
    }
    if (b[0] == 0x00 && b[1] == 0x64 && b[2] == 0xff && b[3] == 0x9b) return true; // NAT64 64:ff9b::/96 & 64:ff9b:1::/48
    if (b[0] == 0x01 && b[1] == 0x00) {
        bool z = true;
        for (int i = 2; i < 8; ++i) if (b[i] != 0) { z = false; break; }
        if (z) return true; // 100::/64 discard
    }
    if (b[0] == 0x20 && b[1] == 0x01 && b[2] == 0x0d && b[3] == 0xb8) return true; // 2001:db8::/32
    if (b[0] == 0x20 && b[1] == 0x02) return IsBlockedIpv4(b + 2);                 // 2002::/16 (6to4)
    if ((b[0] & 0xfe) == 0xfc) return true;                                        // fc00::/7 (ULA)
    if (b[0] == 0xfe && (b[1] & 0xc0) == 0x80) return true;                        // fe80::/10 (link-local)
    if (b[0] == 0xfe && (b[1] & 0xc0) == 0xc0) return true;                        // fec0::/10 (site-local)
    if (b[0] == 0xff) return true;                                                 // ff00::/8 (multicast)
    return false;
}

std::string StripBracketsAndZone(std::string h) {
    if (!h.empty() && h.front() == '[' && h.back() == ']') h = h.substr(1, h.size() - 2);
    const size_t pct = h.find('%');
    if (pct != std::string::npos) h.resize(pct);
    return h;
}

void CALLBACK PeerStatusCallback(HINTERNET, DWORD_PTR context, DWORD status, LPVOID info, DWORD infoLen) {
    if (status != WINHTTP_CALLBACK_STATUS_CONNECTED_TO_SERVER || !context || !info || infoLen == 0) return;
    auto* blocked = reinterpret_cast<std::atomic<bool>*>(context);
    const wchar_t* ipPtr = static_cast<const wchar_t*>(info);
    // WinHTTP passes dwStatusInformationLength in WCHARs (including null terminator) for CONNECTED_TO_SERVER.
    size_t wcharLen = infoLen;
    while (wcharLen > 0 && ipPtr[wcharLen - 1] == L'\0') --wcharLen;
    if (wcharLen == 0) return;
    if (IsBlockedIpLiteral(std::wstring(ipPtr, wcharLen))) {
        blocked->store(true, std::memory_order_release);
    }
}

bool CheckPeerConnectionInfo(HINTERNET request, std::string* error) {
    WINHTTP_CONNECTION_INFO info = {};
    info.cbSize = sizeof(info);
    DWORD size = sizeof(info);
    if (!WinHttpQueryOption(request, WINHTTP_OPTION_CONNECTION_INFO, &info, &size)) {
        if (error) *error = "failed to verify connected peer address";
        return false;
    }
    if (IsBlockedSockaddr(&info.RemoteAddress, sizeof(info.RemoteAddress))) {
        if (error) *error = "connected peer resolved to a blocked local network address";
        return false;
    }
    return true;
}

bool CrackHttpUrl(const std::string& url, bool* outSecure, std::wstring* outHost, uint16_t* outPort,
                  std::wstring* outPath) {
    if (url.size() > 8192 || HasControlChars(url)) return false;
    bool secure = false;
    if (StartsWithNoCase(url, "http://")) secure = false;
    else if (StartsWithNoCase(url, "https://")) secure = true;
    else return false;
    const std::wstring wide = Widen(url);
    if (wide.empty()) return false;
    URL_COMPONENTS parts = {};
    parts.dwStructSize = sizeof(parts);
    parts.dwHostNameLength = (DWORD)-1;
    parts.dwUrlPathLength = (DWORD)-1;
    parts.dwExtraInfoLength = (DWORD)-1;
    if (!WinHttpCrackUrl(wide.c_str(), (DWORD)wide.size(), 0, &parts) || !parts.dwHostNameLength) return false;
    *outSecure = secure;
    outHost->assign(parts.lpszHostName, parts.dwHostNameLength);
    *outPort = parts.nPort;
    outPath->assign(parts.lpszUrlPath ? parts.lpszUrlPath : L"", parts.dwUrlPathLength);
    if (parts.lpszExtraInfo && parts.dwExtraInfoLength) {
        std::wstring extra(parts.lpszExtraInfo, parts.dwExtraInfoLength);
        const size_t hash = extra.find(L'#');
        if (hash != std::wstring::npos) extra.resize(hash);
        *outPath += extra;
    }
    if (outPath->empty()) *outPath = L"/";
    return true;
}

std::string HostHeaderValue(const std::wstring& host, bool secure, uint16_t port) {
    std::string h = Narrow(host.data(), host.size());
    const bool defaultPort = (secure && port == 443) || (!secure && port == 80);
    if (!defaultPort) h += ":" + std::to_string(port);
    return h;
}

// Raw CRLF header block -> lower-case names, duplicates joined. Skips the status line.
void ParseHeaders(const std::string& raw, std::vector<std::pair<std::string, std::string>>* out) {
    size_t pos = raw.find("\r\n");
    if (pos == std::string::npos) return;
    pos += 2;
    while (pos < raw.size()) {
        size_t end = raw.find("\r\n", pos);
        if (end == std::string::npos) end = raw.size();
        const std::string line = raw.substr(pos, end - pos);
        pos = end + 2;
        const size_t colon = line.find(':');
        if (colon == std::string::npos || colon == 0) continue;
        const std::string name = Lower(Trim(line.substr(0, colon)));
        const std::string value = Trim(line.substr(colon + 1));
        if (name.empty()) continue;
        auto it = std::find_if(out->begin(), out->end(), [&](const auto& p) { return p.first == name; });
        if (it == out->end()) out->emplace_back(name, value);
        else it->second += ", " + value;
    }
}

} // namespace

bool IsBlockedSockaddr(const void* addr, int addrLen) {
    if (!addr || addrLen < (int)sizeof(ADDRESS_FAMILY)) return true;
    const auto* sa = static_cast<const sockaddr*>(addr);
    if (sa->sa_family == AF_INET) {
        if (addrLen < (int)sizeof(sockaddr_in)) return true;
        const auto* sin = reinterpret_cast<const sockaddr_in*>(sa);
        unsigned char b[4];
        std::memcpy(b, &sin->sin_addr, 4);
        return IsBlockedIpv4(b);
    }
    if (sa->sa_family == AF_INET6) {
        if (addrLen < (int)sizeof(sockaddr_in6)) return true;
        const auto* sin6 = reinterpret_cast<const sockaddr_in6*>(sa);
        unsigned char b[16];
        std::memcpy(b, &sin6->sin6_addr, 16);
        return IsBlockedIpv6(b);
    }
    return true; // unknown address family: fail closed
}

bool IsBlockedIpLiteral(const std::wstring& ip) {
    std::string s = StripBracketsAndZone(Trim(Narrow(ip.data(), ip.size())));
    if (s.empty()) return true;
    EnsureWinsock();
    in_addr v4 = {};
    if (inet_pton(AF_INET, s.c_str(), &v4) == 1) {
        unsigned char b[4];
        std::memcpy(b, &v4, 4);
        return IsBlockedIpv4(b);
    }
    in6_addr v6 = {};
    if (inet_pton(AF_INET6, s.c_str(), &v6) == 1) {
        unsigned char b[16];
        std::memcpy(b, &v6, 16);
        return IsBlockedIpv6(b);
    }
    return true; // unparseable: fail closed
}

bool IsBlockedHostLiteral(const std::string& rawHost) {
    std::string host = Lower(Trim(rawHost));
    while (!host.empty() && host.back() == '.') host.pop_back();
    if (host.empty()) return true;
    if (host == "localhost" || (host.size() > 10 && host.compare(host.size() - 10, 10, ".localhost") == 0))
        return true;
    unsigned char a[4];
    if (ParseIpv4Strict(host, a)) return IsBlockedIpv4(a);
    if (!host.empty() && host.front() == '[') {
        const std::string inner = StripBracketsAndZone(host);
        EnsureWinsock();
        in6_addr v6 = {};
        if (inet_pton(AF_INET6, inner.c_str(), &v6) != 1) return true; // fail closed
        unsigned char b[16];
        std::memcpy(b, &v6, 16);
        return IsBlockedIpv6(b);
    }
    if (host.find(':') != std::string::npos) return true; // unbracketed IPv6 or malformed: fail closed
    // Reject ambiguous numeric IPv4 forms (decimal "2130706433", hex "0x7f.1", octal "0177.0.0.1").
    if (isdigit((unsigned char)host[0]) && host.find_first_not_of("0123456789abcdefx.") == std::string::npos)
        return true;
    return false;
}

bool ResolveAndValidateHost(const std::string& rawHost, uint16_t port, std::string* outPinnedIp,
                            bool* outIsIpv6, std::string* error) {
    const std::string host = StripBracketsAndZone(Trim(rawHost));
    if (host.empty()) {
        if (error) *error = "empty host";
        return false;
    }
    if (IsBlockedHostLiteral(rawHost)) {
        if (error) *error = "local network address blocked by local_network setting: " + rawHost;
        return false;
    }
    EnsureWinsock();
    addrinfo hints = {};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    const std::string portStr = std::to_string(port);
    addrinfo* res = nullptr;
    const int rc = getaddrinfo(host.c_str(), portStr.c_str(), &hints, &res);
    if (rc != 0 || !res) {
        if (error) *error = "DNS resolution failed for " + rawHost;
        return false;
    }
    std::string pickedV4, pickedV6;
    bool blocked = false;
    std::string blockedIp;
    for (addrinfo* p = res; p; p = p->ai_next) {
        if (IsBlockedSockaddr(p->ai_addr, (int)p->ai_addrlen)) {
            blocked = true;
            char buf[INET6_ADDRSTRLEN] = {};
            if (p->ai_family == AF_INET) {
                inet_ntop(AF_INET, &reinterpret_cast<sockaddr_in*>(p->ai_addr)->sin_addr, buf, sizeof(buf));
            } else if (p->ai_family == AF_INET6) {
                inet_ntop(AF_INET6, &reinterpret_cast<sockaddr_in6*>(p->ai_addr)->sin6_addr, buf, sizeof(buf));
            }
            blockedIp = buf;
            break;
        }
        char buf[INET6_ADDRSTRLEN] = {};
        if (p->ai_family == AF_INET && pickedV4.empty()) {
            if (inet_ntop(AF_INET, &reinterpret_cast<sockaddr_in*>(p->ai_addr)->sin_addr, buf, sizeof(buf)))
                pickedV4 = buf;
        } else if (p->ai_family == AF_INET6 && pickedV6.empty()) {
            if (inet_ntop(AF_INET6, &reinterpret_cast<sockaddr_in6*>(p->ai_addr)->sin6_addr, buf, sizeof(buf)))
                pickedV6 = buf;
        }
    }
    freeaddrinfo(res);
    if (blocked) {
        if (error) *error = "host " + rawHost + " resolved to blocked local network address " + blockedIp;
        return false;
    }
    if (!pickedV4.empty()) {
        if (outPinnedIp) *outPinnedIp = pickedV4;
        if (outIsIpv6) *outIsIpv6 = false;
        return true;
    }
    if (!pickedV6.empty()) {
        if (outPinnedIp) *outPinnedIp = pickedV6;
        if (outIsIpv6) *outIsIpv6 = true;
        return true;
    }
    if (error) *error = "no usable address resolved for " + rawHost;
    return false;
}

bool ResolveRedirectUrl(const std::string& baseUrl, const std::string& rawLocation, std::string* outUrl) {
    if (!outUrl) return false;
    std::string loc = Trim(rawLocation);
    const size_t hash = loc.find('#');
    if (hash != std::string::npos) loc.resize(hash);
    if (loc.empty() || loc.size() > 8192 || HasControlChars(loc)) return false;
    if (loc.find("://") != std::string::npos) {
        *outUrl = loc;
        return true;
    }
    const size_t schemeEnd = baseUrl.find("://");
    if (schemeEnd == std::string::npos) return false;
    const std::string scheme = Lower(baseUrl.substr(0, schemeEnd));
    const size_t authStart = schemeEnd + 3;
    const size_t pathStart = baseUrl.find_first_of("/?#", authStart);
    const std::string authority = baseUrl.substr(authStart, pathStart == std::string::npos ? std::string::npos : pathStart - authStart);
    if (loc.size() >= 2 && loc[0] == '/' && loc[1] == '/') {
        *outUrl = scheme + ":" + loc;
        return true;
    }
    if (loc[0] == '/') {
        *outUrl = scheme + "://" + authority + loc;
        return true;
    }
    std::string basePath = "/";
    if (pathStart != std::string::npos && baseUrl[pathStart] == '/') {
        const size_t q = baseUrl.find_first_of("?#", pathStart);
        basePath = baseUrl.substr(pathStart, q == std::string::npos ? std::string::npos : q - pathStart);
    }
    if (loc[0] == '?') {
        *outUrl = scheme + "://" + authority + basePath + loc;
        return true;
    }
    const size_t slash = basePath.rfind('/');
    const std::string dir = slash == std::string::npos ? "/" : basePath.substr(0, slash + 1);
    *outUrl = scheme + "://" + authority + dir + loc;
    return true;
}

bool ParseOptions(const std::string& text, Options* out, std::string* error) {
    Options result = *out;
    auto fail = [&](const std::string& message) {
        if (error) *error = message;
        return false;
    };
    size_t pos = 0;
    while (pos <= text.size()) {
        size_t end = text.find(';', pos);
        if (end == std::string::npos) end = text.size();
        const std::string item = text.substr(pos, end - pos);
        pos = end + 1;
        if (!Trim(item).empty()) {
            const size_t eq = item.find('=');
            if (eq == std::string::npos) return fail("option without '=': " + Trim(item));
            const std::string key = Trim(item.substr(0, eq));
            const std::string value = Trim(item.substr(eq + 1));
            if (key == "header") {
                if (!ValidHeader(value)) return fail("invalid header: " + value);
                result.headers.push_back(value);
            } else if (key == "content_type") {
                if (value.empty() || HasControlChars(value)) return fail("invalid content_type");
                result.contentType = value;
            } else if (key == "insecure") {
                if (!ParseBool(value, &result.insecure)) return fail("insecure must be 0 or 1");
            } else if (key == "redirects") {
                if (!ParseBool(value, &result.followRedirects)) return fail("redirects must be 0 or 1");
            } else if (key == "headers") {
                if (!ParseBool(value, &result.wantHeaders)) return fail("headers must be 0 or 1");
            } else if (key == "proxy") {
                if (value == "auto") result.proxy = Proxy::Auto;
                else if (value == "direct") result.proxy = Proxy::Direct;
                else if (value == "system") result.proxy = Proxy::System;
                else return fail("proxy must be auto, direct or system");
            } else if (key == "timeout") {
                char* endp = nullptr;
                const double seconds = strtod(value.c_str(), &endp);
                if (value.empty() || *endp || !(seconds >= 1 && seconds <= 120))
                    return fail("timeout must be 1..120 seconds");
                result.timeoutMs = (uint32_t)(seconds * 1000);
            } else if (key == "max_bytes") {
                char* endp = nullptr;
                const unsigned long long n = strtoull(value.c_str(), &endp, 10);
                if (value.empty() || *endp || n == 0 || n > (1ull << 30)) return fail("max_bytes must be a positive number");
                result.maxResponseBytes = (size_t)n;
            } else {
                return fail("unknown option: " + key);
            }
        }
        if (end == text.size()) break;
    }
    *out = result;
    return true;
}

struct Client::Job {
    uint64_t id = 0;
    uint64_t tag = 0;
    Request request;
    std::string method;   // upper case
    bool secure = false;
    std::wstring host, path;
    uint16_t port = 0;
    JobState state = JobState::Queued;
    Clock::time_point deadline;
    HINTERNET handle = nullptr; // current request handle, guarded by Client::mutex_
    int abort = kNotAborted;    // guarded by Client::mutex_
    std::atomic<bool> peerBlocked{false};
    Result result;
};

int Client::LiveThreads() { return g_liveThreads.load(); }

std::unique_ptr<Client> Client::Create(const Config& config) {
    std::unique_ptr<Client> c(new Client());
    c->config_ = config;
    c->config_.threads = std::max(1, std::min(config.threads, 32));
    for (int i = 0; i < c->config_.threads; ++i) c->threads_.emplace_back(&Client::Worker, c.get());
    c->threads_.emplace_back(&Client::Monitor, c.get());
    return c;
}

Client::~Client() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stop_ = true;
        for (auto& kv : jobs_) Abort(*kv.second, kShutdown);
        workCv_.notify_all();
        monitorCv_.notify_all();
    }
    for (std::thread& t : threads_)
        if (t.joinable()) t.join();
    for (void*& s : sessions_)
        if (s) { WinHttpCloseHandle(s); s = nullptr; }
}

void Client::Abort(Job& job, int reason) {
    if (job.abort == kNotAborted) job.abort = reason;
    if (job.handle) {
        WinHttpCloseHandle(job.handle); // unblocks the worker's current WinHTTP call
        job.handle = nullptr;
    }
}

uint64_t Client::Submit(const Request& request, uint64_t tag, std::string* error) {
    auto fail = [&](const std::string& text) -> uint64_t {
        if (error) *error = text;
        return 0;
    };
    const std::string method = Upper(request.method);
    if (std::find_if(std::begin(kMethods), std::end(kMethods), [&](const char* m) { return method == m; }) ==
        std::end(kMethods))
        return fail("method must be GET, POST, PUT, PATCH, DELETE or HEAD");
    const std::string& url = request.url;
    if (url.size() > 8192 || HasControlChars(url)) return fail("invalid url");
    bool secure;
    if (StartsWithNoCase(url, "http://")) secure = false;
    else if (StartsWithNoCase(url, "https://")) secure = true;
    else return fail("url must start with http:// or https://");
    for (const std::string& h : request.options.headers)
        if (!ValidHeader(h)) return fail("invalid header: " + h);
    if (HasControlChars(request.options.contentType)) return fail("invalid content_type");
    if (request.body.size() > config_.maxBodyBytes)
        return fail("body exceeds " + std::to_string(config_.maxBodyBytes) + " bytes");
    if (method == "HEAD" && !request.body.empty()) return fail("HEAD cannot have a body");

    std::wstring host, path;
    uint16_t port = 0;
    if (!CrackHttpUrl(url, &secure, &host, &port, &path)) return fail("invalid url");

    auto job = std::make_shared<Job>();
    job->tag = tag;
    job->request = request;
    job->method = method;
    job->secure = secure;
    job->host = std::move(host);
    job->port = port;
    job->path = std::move(path);
    size_t& limit = job->request.options.maxResponseBytes;
    if (limit == 0 || limit > config_.maxResponseBytes) limit = config_.maxResponseBytes;

    std::lock_guard<std::mutex> lock(mutex_);
    if (stop_) return fail("client stopped");
    if (jobs_.size() >= config_.maxJobs) return fail("too many requests");
    job->id = nextId_++;
    jobs_[job->id] = job;
    queue_.push_back(job->id);
    workCv_.notify_one();
    return job->id;
}

bool Client::Cancel(uint64_t id) {
    std::shared_ptr<Job> queued;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = jobs_.find(id);
        if (it == jobs_.end() || it->second->state == JobState::Done) return false;
        Job& job = *it->second;
        if (job.state == JobState::Running) {
            Abort(job, kCancelled);
            return true;
        }
        queue_.erase(std::remove(queue_.begin(), queue_.end(), id), queue_.end());
        job.abort = kCancelled;
        queued = it->second;
    }
    Result r;
    r.error = "cancelled";
    r.code = ERROR_WINHTTP_OPERATION_CANCELLED;
    Finish(queued, std::move(r));
    return true;
}

void Client::DiscardTag(uint64_t tag) {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto it = jobs_.begin(); it != jobs_.end();) {
        Job& job = *it->second;
        if (job.tag != tag) { ++it; continue; }
        if (job.state == JobState::Queued)
            queue_.erase(std::remove(queue_.begin(), queue_.end(), job.id), queue_.end());
        Abort(job, kCancelled); // a running worker still holds the shared_ptr
        it = jobs_.erase(it);
    }
}

bool Client::Take(uint64_t id, Result* out) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = jobs_.find(id);
    if (it == jobs_.end() || it->second->state != JobState::Done) return false;
    *out = std::move(it->second->result);
    jobs_.erase(it);
    return true;
}

bool Client::TakeAny(uint64_t tag, uint64_t* id, Result* out) {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto it = jobs_.begin(); it != jobs_.end(); ++it) {
        if (it->second->tag != tag || it->second->state != JobState::Done) continue;
        *id = it->first;
        *out = std::move(it->second->result);
        jobs_.erase(it);
        return true;
    }
    return false;
}

JobState Client::State(uint64_t id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = jobs_.find(id);
    return it == jobs_.end() ? JobState::Unknown : it->second->state;
}

bool Client::Owns(uint64_t id, uint64_t tag) const {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = jobs_.find(id);
    return it != jobs_.end() && it->second->tag == tag;
}

size_t Client::Count(uint64_t tag) const {
    std::lock_guard<std::mutex> lock(mutex_);
    size_t n = 0;
    for (const auto& kv : jobs_)
        if (kv.second->tag == tag) ++n;
    return n;
}

size_t Client::Count() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return jobs_.size();
}

void Client::Finish(const std::shared_ptr<Job>& job, Result result) {
    std::lock_guard<std::mutex> lock(mutex_);
    job->result = std::move(result);
    job->state = JobState::Done;
}

void Client::Worker() {
    ThreadCounter counter;
    for (;;) {
        std::shared_ptr<Job> job;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            workCv_.wait(lock, [&] { return stop_ || !queue_.empty(); });
            if (stop_) return;
            const uint64_t id = queue_.front();
            queue_.pop_front();
            auto it = jobs_.find(id);
            if (it == jobs_.end()) continue;
            job = it->second;
            job->state = JobState::Running;
            job->deadline = Clock::now() + std::chrono::milliseconds(job->request.options.timeoutMs);
            monitorCv_.notify_all();
        }
        Execute(*job);
    }
}

void Client::Monitor() {
    ThreadCounter counter;
    std::unique_lock<std::mutex> lock(mutex_);
    while (!stop_) {
        const Clock::time_point now = Clock::now();
        Clock::time_point next = now + std::chrono::seconds(1);
        for (auto& kv : jobs_) {
            Job& job = *kv.second;
            if (job.state != JobState::Running || job.abort != kNotAborted) continue;
            if (job.deadline <= now) Abort(job, kTimedOut);
            else next = std::min(next, job.deadline);
        }
        monitorCv_.wait_until(lock, next);
    }
}

void* Client::Session(Proxy mode) {
    std::lock_guard<std::mutex> lock(sessionMutex_);
    void*& slot = sessions_[(int)mode];
    if (slot) return slot;
    const DWORD access = mode == Proxy::Direct   ? WINHTTP_ACCESS_TYPE_NO_PROXY
                         : mode == Proxy::System ? WINHTTP_ACCESS_TYPE_DEFAULT_PROXY
                                                 : WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY;
    const std::wstring agent = Widen(config_.userAgent);
    HINTERNET session = WinHttpOpen(agent.c_str(), access, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session) return nullptr;
    DWORD decompression = WINHTTP_DECOMPRESSION_FLAG_ALL;
    WinHttpSetOption(session, WINHTTP_OPTION_DECOMPRESSION, &decompression, sizeof(decompression)); // Win 8.1+
    DWORD http2 = WINHTTP_PROTOCOL_FLAG_HTTP2;
    WinHttpSetOption(session, WINHTTP_OPTION_ENABLE_HTTP_PROTOCOL, &http2, sizeof(http2)); // Win 10 1607+
    slot = session;
    return slot;
}

// Stores the request handle so Cancel/Monitor can close it. When the job was aborted in
// the meantime, the handle is closed at once and the next WinHTTP call fails.
void Client::SetHandle(Job& job, void* handle) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (job.abort != kNotAborted) {
        if (handle) WinHttpCloseHandle(handle);
        job.handle = nullptr;
        return;
    }
    job.handle = handle;
}

// One attempt with one session. Returns true when a complete response (or a limit error)
// is in *result; false with *failure/*stage set for a WinHTTP failure.
bool Client::Attempt(Job& job, void* session, Result* result, unsigned long* failure, const char** stage) {
    const Options& o = job.request.options;
    auto handle = [&]() -> HINTERNET {
        std::lock_guard<std::mutex> lock(mutex_);
        return job.handle;
    };
    auto failed = [&](const char* what) -> bool {
        *failure = GetLastError();
        if (!*failure) *failure = ERROR_INTERNAL_ERROR;
        *stage = what;
        return false;
    };
    auto limitError = [&](const std::string& msg) -> bool {
        *result = Result();
        result->ok = false;
        result->code = 0;
        result->error = msg;
        return true;
    };

    std::string curUrl = job.request.url;
    std::string curMethod = job.method;
    bool curSecure = job.secure;
    std::wstring curHost = job.host;
    uint16_t curPort = job.port;
    std::wstring curPath = job.path;
    std::string curBody = job.request.body;
    std::string curContentType = o.contentType;
    std::vector<std::string> curHeaders = o.headers;

    for (int hop = 0; ; ++hop) {
        job.peerBlocked.store(false, std::memory_order_release);
        std::wstring connectHost = curHost;
        std::string explicitHostHeader;

        if (!o.allowLocal) {
            if (curSecure && o.insecure)
                return limitError("insecure TLS is not allowed when local_network forbids local access");
            std::string pinnedIp;
            bool pinnedIsIpv6 = false;
            std::string dnsError;
            if (!ResolveAndValidateHost(Narrow(curHost.data(), curHost.size()), curPort, &pinnedIp,
                                        &pinnedIsIpv6, &dnsError)) {
                return limitError(dnsError);
            }
            if (!curSecure) {
                // Pin plain HTTP directly to the validated IP to block DNS rebinding before TCP SYN.
                connectHost = Widen(pinnedIsIpv6 ? ("[" + pinnedIp + "]") : pinnedIp);
                explicitHostHeader = HostHeaderValue(curHost, curSecure, curPort);
            }
        }

        HINTERNET connect = nullptr;
        struct Cleanup {
            Client* self; Job* job; HINTERNET* connect;
            ~Cleanup() {
                {
                    std::lock_guard<std::mutex> lock(self->mutex_);
                    if (job->handle) { WinHttpCloseHandle(job->handle); job->handle = nullptr; }
                }
                if (*connect) { WinHttpCloseHandle(*connect); *connect = nullptr; }
            }
        } cleanup{this, &job, &connect};

        connect = WinHttpConnect(session, connectHost.c_str(), curPort, 0);
        if (!connect) return failed("connect");
        const std::wstring method = Widen(curMethod);
        HINTERNET request = WinHttpOpenRequest(connect, method.c_str(), curPath.c_str(), nullptr, WINHTTP_NO_REFERER,
                                               WINHTTP_DEFAULT_ACCEPT_TYPES, curSecure ? WINHTTP_FLAG_SECURE : 0);
        if (!request) return failed("open request");
        SetHandle(job, request);
        if (!(request = handle())) { SetLastError(ERROR_WINHTTP_OPERATION_CANCELLED); return failed("cancelled"); }

        const int t = (int)o.timeoutMs;
        WinHttpSetTimeouts(request, t, t, t, t);
        if (curSecure && o.insecure && o.allowLocal) {
            DWORD flags = SECURITY_FLAG_IGNORE_UNKNOWN_CA | SECURITY_FLAG_IGNORE_CERT_DATE_INVALID |
                          SECURITY_FLAG_IGNORE_CERT_CN_INVALID | SECURITY_FLAG_IGNORE_CERT_WRONG_USAGE;
            WinHttpSetOption(request, WINHTTP_OPTION_SECURITY_FLAGS, &flags, sizeof(flags));
        }
        // Always disable automatic WinHTTP redirects; redirects are handled and revalidated manually below.
        DWORD disableRedirect = WINHTTP_DISABLE_REDIRECTS;
        WinHttpSetOption(request, WINHTTP_OPTION_DISABLE_FEATURE, &disableRedirect, sizeof(disableRedirect));

        DWORD_PTR ctx = 0;
        if (!o.allowLocal && curSecure) {
            ctx = reinterpret_cast<DWORD_PTR>(&job.peerBlocked);
            WinHttpSetOption(request, WINHTTP_OPTION_CONTEXT_VALUE, &ctx, sizeof(ctx));
            WinHttpSetStatusCallback(request, &PeerStatusCallback, WINHTTP_CALLBACK_FLAG_CONNECT_TO_SERVER, 0);
        }

        std::string headers;
        if (!explicitHostHeader.empty()) headers += "Host: " + explicitHostHeader + "\r\n";
        bool hasContentType = false;
        for (const std::string& h : curHeaders) {
            if (!explicitHostHeader.empty() && HeaderNamed(h, "host")) continue;
            headers += h + "\r\n";
            if (HeaderNamed(h, "content-type")) hasContentType = true;
        }
        if (!hasContentType && (!curBody.empty() || !curContentType.empty())) {
            std::string type = curContentType;
            if (type.empty()) {
                const std::string start = Trim(curBody.substr(0, 64));
                type = (!start.empty() && (start[0] == '{' || start[0] == '[')) ? "application/json"
                                                                                 : "text/plain; charset=utf-8";
            }
            headers += "Content-Type: " + type + "\r\n";
        }
        if (!headers.empty()) {
            const std::wstring w = Widen(headers);
            if (w.empty()) { SetLastError(ERROR_INVALID_PARAMETER); return failed("request headers"); }
            if (!WinHttpAddRequestHeaders(request, w.c_str(), (DWORD)w.size(),
                                          WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE))
                return failed("request headers");
        }
        if (!WinHttpSendRequest(request, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                                curBody.empty() ? WINHTTP_NO_REQUEST_DATA : (LPVOID)curBody.data(),
                                (DWORD)curBody.size(), (DWORD)curBody.size(), ctx)) {
            if (job.peerBlocked.load(std::memory_order_acquire))
                return limitError("connected peer resolved to a blocked local network address");
            return failed("send request");
        }
        if (!o.allowLocal && job.peerBlocked.load(std::memory_order_acquire))
            return limitError("connected peer resolved to a blocked local network address");
        if (!WinHttpReceiveResponse(request, nullptr)) {
            if (job.peerBlocked.load(std::memory_order_acquire))
                return limitError("connected peer resolved to a blocked local network address");
            return failed("receive response");
        }
        if (!o.allowLocal) {
            std::string peerErr;
            if (!CheckPeerConnectionInfo(request, &peerErr)) return limitError(peerErr);
        }

        DWORD status = 0, size = sizeof(status);
        if (!WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                 WINHTTP_HEADER_NAME_BY_INDEX, &status, &size, WINHTTP_NO_HEADER_INDEX))
            return failed("query status");

        const bool isRedirect = status == 301 || status == 302 || status == 303 || status == 307 || status == 308;
        if (o.followRedirects && isRedirect) {
            DWORD locBytes = 0;
            WinHttpQueryHeaders(request, WINHTTP_QUERY_LOCATION, WINHTTP_HEADER_NAME_BY_INDEX,
                                WINHTTP_NO_OUTPUT_BUFFER, &locBytes, WINHTTP_NO_HEADER_INDEX);
            if (GetLastError() == ERROR_INSUFFICIENT_BUFFER && locBytes > 0) {
                if (hop >= kMaxRedirects)
                    return limitError("too many redirects (max " + std::to_string(kMaxRedirects) + ")");
                std::wstring locW(locBytes / sizeof(wchar_t) + 1, L'\0');
                if (!WinHttpQueryHeaders(request, WINHTTP_QUERY_LOCATION, WINHTTP_HEADER_NAME_BY_INDEX, &locW[0],
                                         &locBytes, WINHTTP_NO_HEADER_INDEX))
                    return failed("query location");
                size_t locChars = locBytes / sizeof(wchar_t);
                while (locChars > 0 && locW[locChars - 1] == L'\0') --locChars;
                const std::string location = Narrow(locW.c_str(), locChars);
                std::string nextUrl;
                if (!ResolveRedirectUrl(curUrl, location, &nextUrl))
                    return limitError("invalid redirect location");
                bool nextSecure = false;
                std::wstring nextHost, nextPath;
                uint16_t nextPort = 0;
                if (!CrackHttpUrl(nextUrl, &nextSecure, &nextHost, &nextPort, &nextPath))
                    return limitError("invalid redirect URL or unsupported scheme");
                if (curSecure && !nextSecure)
                    return limitError("redirect from https to http blocked");
                if (o.validateUrl) {
                    std::string valErr;
                    if (!o.validateUrl(nextUrl, &valErr)) return limitError(valErr);
                }
                if (!o.allowLocal && IsBlockedHostLiteral(Narrow(nextHost.data(), nextHost.size())))
                    return limitError("redirect to local network address blocked by local_network setting");

                const bool crossOrigin = curSecure != nextSecure || curPort != nextPort ||
                                         _wcsicmp(curHost.c_str(), nextHost.c_str()) != 0;
                const bool dropBody = status == 303 || ((status == 301 || status == 302) && curMethod == "POST");
                if (dropBody) {
                    curMethod = "GET";
                    curBody.clear();
                    curContentType.clear();
                }
                if (crossOrigin || dropBody) {
                    std::vector<std::string> filtered;
                    filtered.reserve(curHeaders.size());
                    for (const std::string& h : curHeaders) {
                        if (crossOrigin && (HeaderNamed(h, "authorization") ||
                                            HeaderNamed(h, "proxy-authorization") ||
                                            HeaderNamed(h, "cookie") || HeaderNamed(h, "host")))
                            continue;
                        if (dropBody && (HeaderNamed(h, "content-type") || HeaderNamed(h, "content-length")))
                            continue;
                        filtered.push_back(h);
                    }
                    curHeaders.swap(filtered);
                }
                curUrl = std::move(nextUrl);
                curSecure = nextSecure;
                curHost = std::move(nextHost);
                curPort = nextPort;
                curPath = std::move(nextPath);
                continue;
            }
        }

        Result r;
        r.status = (int)status;
        if (o.wantHeaders) {
            DWORD bytes = 0;
            WinHttpQueryHeaders(request, WINHTTP_QUERY_RAW_HEADERS_CRLF, WINHTTP_HEADER_NAME_BY_INDEX,
                                WINHTTP_NO_OUTPUT_BUFFER, &bytes, WINHTTP_NO_HEADER_INDEX);
            if (GetLastError() == ERROR_INSUFFICIENT_BUFFER && bytes) {
                std::wstring raw(bytes / sizeof(wchar_t) + 1, L'\0');
                if (WinHttpQueryHeaders(request, WINHTTP_QUERY_RAW_HEADERS_CRLF, WINHTTP_HEADER_NAME_BY_INDEX, &raw[0],
                                        &bytes, WINHTTP_NO_HEADER_INDEX))
                    ParseHeaders(Narrow(raw.c_str(), bytes / sizeof(wchar_t)), &r.headers);
            }
        }

        if (curMethod != "HEAD") {
            std::vector<char> chunk(64 * 1024);
            for (;;) {
                DWORD read = 0;
                if (!WinHttpReadData(request, chunk.data(), (DWORD)chunk.size(), &read)) return failed("read body");
                if (!read) break;
                if (r.body.size() + read > o.maxResponseBytes)
                    return limitError("response too large (limit " + std::to_string(o.maxResponseBytes) + " bytes)");
                r.body.append(chunk.data(), read);
            }
            // WinHTTP ends the read without an error when the server closes the connection
            // before the announced length. Content-Length is the encoded size, so the check is
            // only possible without Content-Encoding.
            DWORD length = 0, lengthSize = sizeof(length), encodingSize = 0;
            const bool hasLength = WinHttpQueryHeaders(request, WINHTTP_QUERY_CONTENT_LENGTH | WINHTTP_QUERY_FLAG_NUMBER,
                                                       WINHTTP_HEADER_NAME_BY_INDEX, &length, &lengthSize,
                                                       WINHTTP_NO_HEADER_INDEX) != FALSE;
            WinHttpQueryHeaders(request, WINHTTP_QUERY_CONTENT_ENCODING, WINHTTP_HEADER_NAME_BY_INDEX,
                                WINHTTP_NO_OUTPUT_BUFFER, &encodingSize, WINHTTP_NO_HEADER_INDEX);
            const bool encoded = GetLastError() == ERROR_INSUFFICIENT_BUFFER && encodingSize > 0;
            if (hasLength && !encoded && r.body.size() < length) {
                result->ok = false;
                result->code = ERROR_WINHTTP_CONNECTION_ERROR;
                result->error = "connection closed after " + std::to_string(r.body.size()) + " of " +
                                std::to_string(length) + " bytes";
                return true;
            }
        }
        r.ok = true;
        *result = std::move(r);
        return true;
    }
}

void Client::Execute(Job& job) {
    std::vector<Proxy> modes;
    if (!job.request.options.allowLocal) {
        // Force direct connections when local addresses are forbidden so a system/auto
        // proxy cannot resolve hostnames internally or route to localhost/LAN.
        modes = {Proxy::Direct};
    } else {
        switch (job.request.options.proxy) {
        case Proxy::Direct: modes = {Proxy::Direct}; break;
        case Proxy::System: modes = {Proxy::System}; break;
        default: modes = {Proxy::Auto, Proxy::Direct}; break;
        }
    }
    static const char* const kModeNames[] = {"auto proxy", "direct", "system proxy"};

    Result result;
    bool done = false;
    unsigned long failure = 0;
    const char* stage = "";
    std::string history;
    for (size_t i = 0; i < modes.size() && !done; ++i) {
        void* session = Session(modes[i]);
        if (!session) {
            failure = GetLastError();
            stage = "WinHttpOpen";
        } else {
            done = Attempt(job, session, &result, &failure, &stage);
        }
        if (done) break;
        int abort;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            abort = job.abort;
        }
        const std::string line = std::string(kModeNames[(int)modes[i]]) + " " + stage + ": " + ErrorText(failure);
        history += (history.empty() ? "" : "; ") + line;
        if (abort != kNotAborted || Definitive(failure)) break;
        if (config_.log && i + 1 < modes.size()) config_.log("attempt failed, retrying: " + line);
    }

    int abort;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        abort = job.abort;
    }
    const std::string timeoutText = "timeout after " + std::to_string(job.request.options.timeoutMs / 1000) + "." +
                                    std::to_string(job.request.options.timeoutMs % 1000 / 100) + " s";
    if (abort == kTimedOut || (!done && failure == ERROR_WINHTTP_TIMEOUT)) {
        result = Result();
        result.error = timeoutText;
        result.code = ERROR_WINHTTP_TIMEOUT;
    } else if (abort != kNotAborted) {
        result = Result();
        result.error = "cancelled";
        result.code = ERROR_WINHTTP_OPERATION_CANCELLED;
    } else if (!done) {
        result = Result();
        result.code = (int)failure;
        result.error = history;
    }
    // A job discarded with DiscardTag is no longer in jobs_; finishing it is harmless.
    std::shared_ptr<Job> self;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = jobs_.find(job.id);
        if (it != jobs_.end()) self = it->second;
    }
    if (self) Finish(self, std::move(result));
}

} // namespace httpc
