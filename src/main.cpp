// SWML mod: HTTP/HTTPS client (WinHTTP) and JSON for addon and microcontroller Lua scripts.
// Exposes global table `http` via the shared `lua_bridge` SDK service.
// Zero game addresses or hooks in this DLL.
#include "http_json.h"
#include "http_registry.h"
#include "lua_bridge_api.h"

#include "game.h"
#include "log.h"
#include "sdk_v2.hpp"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <sstream>
#include <string>
#include <vector>

#define HTTP_MOD_VERSION "0.1.0"

namespace {

using httpc::json::Value;

const LuaBridgeService* g_lua = nullptr;
httpc::Registry* g_registry = nullptr;
std::atomic<uint64_t> g_next_owner{1};
std::atomic<int> g_addon_vms{0};
bool g_has_get_global = false;
bool g_has_call = false;
bool g_has_push_value = false;
swml_handle g_sweep_handle = 0;
swml_handle g_ready_handle = 0;
swml_handle g_vm_sub_handle = 0;

const char kOwnerField[] = "__owner";
const char kTableName[] = "http";
int kMicrocontrollerTag = 0;

constexpr size_t kMaxUrlBytes = 8192;
constexpr size_t kMaxOptionsBytes = 16384;
constexpr size_t kMaxJsonBytes = 1048576;
constexpr size_t kMaxJsonElements = 100000;
constexpr uint32_t kMaxArraySlots = 1024;

void LogMsg(const std::string& message) {
    swlog("http: %s", message.c_str());
}

std::string NarrowUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), n, nullptr, nullptr);
    return out;
}

bool IsMc(void* user_data) { return user_data == &kMicrocontrollerTag; }

LuaBridgeType TypeAt(void* L, int index) { return g_lua->get_type(L, index); }
bool IsType(void* L, int index, LuaBridgeType type) { return TypeAt(L, index) == type; }
bool IsNumber(void* L, int index) {
    LuaBridgeType t = TypeAt(L, index);
    return t == LUA_BRIDGE_TYPE_NUMBER || t == LUA_BRIDGE_TYPE_INTEGER;
}
bool IsAbsent(void* L, int index) { return index > g_lua->get_top(L) || IsType(L, index, LUA_BRIDGE_TYPE_NIL); }

bool ArgBytes(void* L, int index, std::string* out, size_t max_bytes) {
    if (!IsType(L, index, LUA_BRIDGE_TYPE_STRING)) return false;
    char probe[1];
    size_t length = 0;
    bool ok = g_lua->copy_string(L, index, probe, sizeof(probe), &length);
    if ((!ok && length == 0) || length > max_bytes) return false;
    out->assign(length + 1, '\0');
    if (!g_lua->copy_string(L, index, out->data(), out->size(), &length)) return false;
    out->resize(length);
    return true;
}

uint64_t ArgId(void* L, int index) {
    if (!IsNumber(L, index)) return 0;
    double v = g_lua->arg_number(L, index, 0.0);
    if (!(v >= 1.0 && v <= 9007199254740992.0) || v != static_cast<double>(static_cast<uint64_t>(v))) return 0;
    return static_cast<uint64_t>(v);
}

bool PushString(void* L, const std::string& s) { return g_lua->push_string(L, s.data(), s.size()); }
bool PushInt(void* L, int64_t v) { return g_lua->push_integer(L, v); }

void PopTo(void* L, int top) {
    int extra = g_lua->get_top(L) - top;
    if (extra > 0) g_lua->pop(L, extra);
}

int PushFailure(void* L, const std::string& message) {
    if (!g_lua->check_stack(L, 2) || !g_lua->push_nil(L)) return 0;
    return PushString(L, message) ? 2 : 1;
}

uint64_t Owner(void* L) {
    // Prefer exact VM id from lua_bridge; fall back to __owner token in global table.
    uint64_t vid = g_lua->vm_id(L);
    if (vid) return vid;
    if (!g_has_get_global || !g_lua->check_stack(L, 3)) return 0;
    int top = g_lua->get_top(L);
    uint64_t owner = 0;
    if (g_lua->get_global(L, kTableName) && IsType(L, -1, LUA_BRIDGE_TYPE_TABLE)) {
        if (g_lua->get_field(L, -1, kOwnerField) && IsNumber(L, -1)) {
            double v = g_lua->arg_number(L, g_lua->get_top(L), 0.0);
            if (v >= 1.0) owner = static_cast<uint64_t>(v);
        }
        PopTo(L, top + 1);
        if (!owner) {
            uint64_t fresh = g_next_owner.fetch_add(1, std::memory_order_relaxed);
            if (g_lua->push_integer(L, static_cast<int64_t>(fresh)) && g_lua->set_field(L, -2, kOwnerField))
                owner = fresh;
        }
    }
    PopTo(L, top);
    return owner;
}

// ---- Requests ---------------------------------------------------------------------------

int Submit(void* L, void* user_data, const std::string& method, int url_idx, int body_idx, int opt_idx) {
    std::string url, body, options, error;
    size_t max_body = g_registry->GetLimits().maxBodyBytes;
    if (!ArgBytes(L, url_idx, &url, kMaxUrlBytes)) return PushFailure(L, "url must be a string");
    if (body_idx && !IsAbsent(L, body_idx) && !ArgBytes(L, body_idx, &body, max_body))
        return PushFailure(L, "body must be a string of at most " + std::to_string(max_body) + " bytes");
    if (opt_idx && !IsAbsent(L, opt_idx) && !ArgBytes(L, opt_idx, &options, kMaxOptionsBytes))
        return PushFailure(L, "options must be a string");
    uint64_t id = g_registry->Submit(Owner(L), IsMc(user_data), method, url, body, options, &error);
    if (!id) return PushFailure(L, error);
    if (!g_lua->check_stack(L, 1)) return 0;
    return PushInt(L, static_cast<int64_t>(id)) ? 1 : 0;
}

int LuaRequest(void* L, void* user_data) {
    std::string method;
    if (!ArgBytes(L, 1, &method, 16)) return PushFailure(L, "method must be a string");
    return Submit(L, user_data, method, 2, 3, 4);
}
int LuaGet(void* L, void* user_data) { return Submit(L, user_data, "GET", 1, 0, 2); }
int LuaPost(void* L, void* user_data) { return Submit(L, user_data, "POST", 1, 2, 3); }

bool PushHeaders(void* L, const httpc::Result& r) {
    if (!g_lua->create_table(L, 0)) return false;
    for (const auto& h : r.headers) {
        if (h.first.empty() || h.first.size() > 255) continue;
        if (!g_lua->check_stack(L, 1) || !PushString(L, h.second)) return false;
        if (!g_lua->set_field(L, -2, h.first.c_str())) {
            g_lua->pop(L, 1);
            return false;
        }
    }
    return true;
}

int LuaPoll(void* L, void*) {
    uint64_t id = 0;
    if (!IsAbsent(L, 1)) {
        id = ArgId(L, 1);
        if (!id) return 0;
    }
    uint64_t from = 0;
    httpc::Result r;
    if (!g_registry->Poll(Owner(L), id, &from, &r)) return 0;
    int top = g_lua->get_top(L);
    if (!g_lua->check_stack(L, 6) || !PushInt(L, static_cast<int64_t>(from))) return 0;
    if (r.ok) {
        if (!PushString(L, "response")) return 1;
        if (!PushInt(L, r.status)) return 2;
        if (!PushString(L, r.body)) return 3;
        if (r.headers.empty()) return 4;
        if (!PushHeaders(L, r)) {
            PopTo(L, top + 4);
            return 4;
        }
        return 5;
    }
    if (!PushString(L, "error")) return 1;
    if (!PushString(L, r.error)) return 2;
    return PushInt(L, r.code) ? 4 : 3;
}

const char* StateName(httpc::JobState s) {
    switch (s) {
    case httpc::JobState::Queued: return "queued";
    case httpc::JobState::Running: return "running";
    case httpc::JobState::Done: return "done";
    default: return "unknown";
    }
}

int LuaState(void* L, void*) {
    uint64_t id = ArgId(L, 1);
    httpc::JobState s = id ? g_registry->State(Owner(L), id) : httpc::JobState::Unknown;
    return (g_lua->check_stack(L, 1) && PushString(L, StateName(s))) ? 1 : 0;
}

int LuaCancel(void* L, void*) {
    uint64_t id = ArgId(L, 1);
    bool ok = id && g_registry->Cancel(Owner(L), id);
    return (g_lua->check_stack(L, 1) && g_lua->push_bool(L, ok)) ? 1 : 0;
}

int LuaPending(void* L, void*) {
    size_t n = g_registry->Pending(Owner(L));
    return (g_lua->check_stack(L, 1) && PushInt(L, static_cast<int64_t>(n))) ? 1 : 0;
}

int LuaVersion(void* L, void*) {
    return (g_lua->check_stack(L, 1) && PushString(L, HTTP_MOD_VERSION)) ? 1 : 0;
}

int LuaUrlEncode(void* L, void*) {
    std::string text;
    if (!ArgBytes(L, 1, &text, kMaxUrlBytes)) return PushFailure(L, "urlencode: text must be a string");
    return (g_lua->check_stack(L, 1) && PushString(L, httpc::json::UrlEncode(text))) ? 1 : 0;
}

// ---- JSON -------------------------------------------------------------------------------

bool WriteJson(const Value& v, std::string* out) {
    switch (v.type) {
    case Value::Type::Null: *out += "null"; return true;
    case Value::Type::Bool: *out += v.boolean ? "true" : "false"; return true;
    case Value::Type::Number: {
        std::string n;
        if (!httpc::json::FormatNumber(v.number, &n)) return false;
        *out += n;
        return true;
    }
    case Value::Type::String: *out += httpc::json::Quote(v.string); return true;
    case Value::Type::Array:
        out->push_back('[');
        for (size_t i = 0; i < v.items.size(); ++i) {
            if (i) out->push_back(',');
            if (!WriteJson(v.items[i], out)) return false;
        }
        out->push_back(']');
        return true;
    default:
        out->push_back('{');
        for (size_t i = 0; i < v.fields.size(); ++i) {
            if (i) out->push_back(',');
            *out += httpc::json::Quote(v.fields[i].first);
            out->push_back(':');
            if (!WriteJson(v.fields[i].second, out)) return false;
        }
        out->push_back('}');
        return true;
    }
}

size_t CountElements(const Value& v) {
    size_t n = 1;
    for (const Value& item : v.items) n += CountElements(item);
    for (const auto& f : v.fields) n += CountElements(f.second);
    return n;
}

bool PushJson(void* L, const Value& v, std::string* error);

bool HasGlobalFunction(void* L, const char* name) {
    if (!g_has_get_global || !g_lua->check_stack(L, 1)) return false;
    int top = g_lua->get_top(L);
    bool found = g_lua->get_global(L, name) && IsType(L, -1, LUA_BRIDGE_TYPE_FUNCTION);
    PopTo(L, top);
    return found;
}

bool RawSet(void* L, int table, bool int_key, int64_t index, const std::string& key,
            const Value& value, std::string* error) {
    if (!g_has_call || !g_has_push_value) {
        *error = "JSON arrays/special keys require lua_bridge pcall + push_value support";
        return false;
    }
    int top = g_lua->get_top(L);
    if (!g_lua->check_stack(L, 4) || !g_lua->get_global(L, "rawset") || !IsType(L, -1, LUA_BRIDGE_TYPE_FUNCTION)) {
        PopTo(L, top);
        *error = "rawset is not available in this Lua VM";
        return false;
    }
    if (!g_lua->push_value(L, table) || !(int_key ? PushInt(L, index) : PushString(L, key)) ||
        !PushJson(L, value, error)) {
        PopTo(L, top);
        if (error->empty()) *error = "out of Lua stack";
        return false;
    }
    char msg[256] = {};
    swml_result s = g_lua->pcall(L, 3, 0, msg, sizeof(msg));
    if (s != SWML_OK) {
        PopTo(L, top);
        *error = (s == SWML_UNAVAILABLE) ? "lua_bridge pcall unavailable" : std::string("rawset failed: ") + msg;
        if (s == SWML_UNAVAILABLE) g_has_call = false;
        return false;
    }
    return true;
}

bool FillArray(void* L, int table, const std::vector<Value>& items, std::string* error) {
    if (!g_has_call || !g_has_push_value) {
        *error = "JSON arrays require lua_bridge pcall + push_value support";
        return false;
    }
    constexpr size_t kChunk = 200;
    int top = g_lua->get_top(L);
    bool have_table_lib = false;
    if (g_lua->check_stack(L, 3) && g_lua->get_global(L, "table") && IsType(L, -1, LUA_BRIDGE_TYPE_TABLE)) {
        have_table_lib = g_lua->get_field(L, -1, "pack") && IsType(L, -1, LUA_BRIDGE_TYPE_FUNCTION);
        g_lua->pop(L, 1);
        have_table_lib = have_table_lib && g_lua->get_field(L, -1, "move") && IsType(L, -1, LUA_BRIDGE_TYPE_FUNCTION);
        g_lua->pop(L, 1);
    }
    if (!have_table_lib) {
        PopTo(L, top);
        for (size_t i = 0; i < items.size(); ++i) {
            if (items[i].type == Value::Type::Null) continue;
            if (!RawSet(L, table, true, static_cast<int64_t>(i) + 1, {}, items[i], error)) return false;
        }
        return true;
    }
    int lib = g_lua->get_top(L);
    for (size_t offset = 0; offset < items.size(); offset += kChunk) {
        size_t k = (std::min)(kChunk, items.size() - offset);
        if (!g_lua->check_stack(L, static_cast<int>(k) + 8) ||
            !g_lua->get_field(L, lib, "move") || !g_lua->get_field(L, lib, "pack")) {
            PopTo(L, top);
            *error = "out of Lua stack";
            return false;
        }
        for (size_t i = 0; i < k; ++i) {
            if (!PushJson(L, items[offset + i], error)) {
                PopTo(L, top);
                if (error->empty()) *error = "out of Lua stack";
                return false;
            }
        }
        char msg[256] = {};
        swml_result s = g_lua->pcall(L, static_cast<int>(k), 1, msg, sizeof(msg));
        if (s == SWML_OK) {
            if (!PushInt(L, 1) || !PushInt(L, static_cast<int64_t>(k)) ||
                !PushInt(L, static_cast<int64_t>(offset) + 1) || !g_lua->push_value(L, table)) {
                PopTo(L, top);
                *error = "out of Lua stack";
                return false;
            }
            s = g_lua->pcall(L, 5, 0, msg, sizeof(msg));
        }
        if (s != SWML_OK) {
            PopTo(L, top);
            if (s == SWML_UNAVAILABLE) g_has_call = false;
            *error = (s == SWML_UNAVAILABLE) ? "lua_bridge pcall unavailable" : std::string("table.move failed: ") + msg;
            return false;
        }
    }
    PopTo(L, top);
    return true;
}

bool PushJson(void* L, const Value& v, std::string* error) {
    if (!g_lua->check_stack(L, 2)) {
        *error = "out of Lua stack";
        return false;
    }
    switch (v.type) {
    case Value::Type::Null: return g_lua->push_nil(L);
    case Value::Type::Bool: return g_lua->push_bool(L, v.boolean);
    case Value::Type::Number:
        return v.integer ? PushInt(L, static_cast<int64_t>(v.number)) : g_lua->push_number(L, v.number);
    case Value::Type::String: return PushString(L, v.string);
    case Value::Type::Array: {
        uint32_t slots = static_cast<uint32_t>((std::min<size_t>)(v.items.size(), kMaxArraySlots));
        if (!g_lua->create_table(L, slots)) return false;
        return v.items.empty() || FillArray(L, g_lua->get_top(L), v.items, error);
    }
    default: {
        if (!g_lua->create_table(L, 0)) return false;
        int table = g_lua->get_top(L);
        for (const auto& f : v.fields) {
            if (f.second.type == Value::Type::Null) continue;
            const std::string& key = f.first;
            if (!key.empty() && key.size() <= 255 && key.find('\0') == std::string::npos) {
                if (!PushJson(L, f.second, error)) return false;
                if (!g_lua->set_field(L, table, key.c_str())) {
                    *error = "cannot set field " + key;
                    return false;
                }
            } else if (HasGlobalFunction(L, "rawset")) {
                if (!RawSet(L, table, false, 0, key, f.second, error)) return false;
            }
        }
        return true;
    }
    }
}

bool ParseJsonArg(void* L, int index, Value* out, std::string* error) {
    std::string text;
    if (!ArgBytes(L, index, &text, kMaxJsonBytes)) {
        *error = "text must be a string of at most 1 MiB";
        return false;
    }
    if (!httpc::json::Parse(text, out, error)) return false;
    if (CountElements(*out) > kMaxJsonElements) {
        *error = "JSON has more than " + std::to_string(kMaxJsonElements) + " values";
        return false;
    }
    return true;
}

int LuaJsonDecode(void* L, void*) {
    Value v;
    std::string error;
    if (!ParseJsonArg(L, 1, &v, &error)) return PushFailure(L, "json_decode: " + error);
    int top = g_lua->get_top(L);
    if (!PushJson(L, v, &error)) {
        PopTo(L, top);
        return PushFailure(L, "json_decode: " + (error.empty() ? std::string("out of Lua memory") : error));
    }
    return 1;
}

int LuaField(void* L, void*) {
    Value v;
    std::string error, path;
    if (!ParseJsonArg(L, 1, &v, &error)) return PushFailure(L, "field: " + error);
    if (!ArgBytes(L, 2, &path, 1024)) return PushFailure(L, "field: path must be a string");
    const Value* found = httpc::json::Find(v, path);
    if (!found || found->type == Value::Type::Null) return 0;
    if (found->type == Value::Type::Array || found->type == Value::Type::Object) {
        std::string text;
        if (!WriteJson(*found, &text) || !g_lua->check_stack(L, 1)) return 0;
        return PushString(L, text) ? 1 : 0;
    }
    int top = g_lua->get_top(L);
    if (!PushJson(L, *found, &error)) { PopTo(L, top); return 0; }
    return 1;
}

struct Encoder {
    void* L;
    std::string out;
    std::string error;
    size_t elements = 0;

    bool Fail(const std::string& e) { if (error.empty()) error = e; return false; }

    bool Number(int index) {
        bool integer = IsType(L, index, LUA_BRIDGE_TYPE_INTEGER);
        double v = g_lua->arg_number(L, index, 0.0);
        std::string n;
        if (integer && v >= -9.2e18 && v <= 9.2e18) {
            char buf[32];
            std::snprintf(buf, sizeof(buf), "%lld", static_cast<long long>(v));
            n = buf;
        } else if (!httpc::json::FormatNumber(v, &n)) {
            return Fail("NaN and infinity cannot be encoded");
        }
        out += n;
        return true;
    }

    bool EncodeVal(int index, int depth) {
        if (++elements > kMaxJsonElements) return Fail("more than " + std::to_string(kMaxJsonElements) + " values");
        if (out.size() > kMaxJsonBytes) return Fail("result exceeds 1 MiB");
        switch (TypeAt(L, index)) {
        case LUA_BRIDGE_TYPE_NIL: out += "null"; return true;
        case LUA_BRIDGE_TYPE_BOOLEAN: out += g_lua->arg_bool(L, index, false) ? "true" : "false"; return true;
        case LUA_BRIDGE_TYPE_NUMBER:
        case LUA_BRIDGE_TYPE_INTEGER: return Number(index);
        case LUA_BRIDGE_TYPE_STRING: {
            std::string s;
            if (!ArgBytes(L, index, &s, kMaxJsonBytes)) return Fail("string too long");
            out += httpc::json::Quote(s);
            return true;
        }
        case LUA_BRIDGE_TYPE_TABLE: return Table(index, depth);
        default: return Fail("cannot encode a function, userdata or thread");
        }
    }

    struct Entry {
        bool int_key = false;
        double number = 0.0;
        std::string key;
        std::string json;
    };

    bool Table(int index, int depth) {
        if (depth >= httpc::json::kMaxDepth) return Fail("nesting deeper than 64 (or a cycle)");
        if (!g_has_call || !g_has_push_value) return Fail("tables require lua_bridge pcall + push_value support");
        int base = g_lua->get_top(L);
        std::vector<Entry> entries;
        bool ok = true;
        for (;;) {
            if (!g_lua->check_stack(L, 4)) { ok = Fail("out of Lua stack"); break; }
            if (!g_lua->get_global(L, "next") || !IsType(L, -1, LUA_BRIDGE_TYPE_FUNCTION)) {
                ok = Fail("next is not available in this Lua VM");
                break;
            }
            bool first = (g_lua->get_top(L) == base + 1);
            if (!g_lua->push_value(L, index) || !(first ? g_lua->push_nil(L) : g_lua->push_value(L, -3))) {
                ok = Fail("out of Lua stack");
                break;
            }
            char msg[256] = {};
            swml_result s = g_lua->pcall(L, 2, 2, msg, sizeof(msg));
            if (s != SWML_OK) {
                if (s == SWML_UNAVAILABLE) g_has_call = false;
                ok = Fail(s == SWML_UNAVAILABLE ? "lua_bridge pcall unavailable" : std::string("next failed: ") + msg);
                break;
            }
            int val_idx = g_lua->get_top(L);
            int key_idx = val_idx - 1;
            if (IsType(L, key_idx, LUA_BRIDGE_TYPE_NIL)) break;
            Entry e;
            LuaBridgeType kt = TypeAt(L, key_idx);
            if (kt == LUA_BRIDGE_TYPE_STRING) {
                if (!ArgBytes(L, key_idx, &e.key, kMaxJsonBytes)) { ok = Fail("key too long"); break; }
            } else if (kt == LUA_BRIDGE_TYPE_NUMBER || kt == LUA_BRIDGE_TYPE_INTEGER) {
                e.number = g_lua->arg_number(L, key_idx, 0.0);
                e.int_key = e.number >= 1.0 && e.number <= 9007199254740992.0 &&
                            e.number == static_cast<double>(static_cast<int64_t>(e.number));
                if (!httpc::json::FormatNumber(e.number, &e.key)) { ok = Fail("NaN key"); break; }
            } else {
                ok = Fail("table keys must be strings or numbers");
                break;
            }
            std::string saved;
            saved.swap(out);
            bool val_ok = EncodeVal(val_idx, depth + 1);
            e.json.swap(out);
            out.swap(saved);
            if (!val_ok) { ok = false; break; }
            entries.push_back(std::move(e));
            g_lua->pop(L, 1);
        }
        PopTo(L, base);
        if (!ok) return false;

        bool is_array = true;
        for (const Entry& e : entries) if (!e.int_key) { is_array = false; break; }
        if (is_array) {
            std::vector<const Entry*> by_idx(entries.size(), nullptr);
            for (const Entry& e : entries) {
                if (e.number > static_cast<double>(entries.size()) || by_idx[static_cast<size_t>(e.number) - 1]) {
                    is_array = false;
                    break;
                }
                by_idx[static_cast<size_t>(e.number) - 1] = &e;
            }
            if (is_array) {
                out.push_back('[');
                for (size_t i = 0; i < by_idx.size(); ++i) {
                    if (i) out.push_back(',');
                    out += by_idx[i]->json;
                }
                out.push_back(']');
                return true;
            }
        }
        out.push_back('{');
        for (size_t i = 0; i < entries.size(); ++i) {
            if (i) out.push_back(',');
            out += httpc::json::Quote(entries[i].key);
            out.push_back(':');
            out += entries[i].json;
        }
        out.push_back('}');
        return true;
    }
};

int LuaJsonEncode(void* L, void*) {
    if (g_lua->get_top(L) < 1) return PushFailure(L, "json_encode: value expected");
    Encoder e{L};
    int top = g_lua->get_top(L);
    bool ok = e.EncodeVal(1, 0);
    PopTo(L, top);
    if (!ok) return PushFailure(L, "json_encode: " + e.error);
    if (e.out.size() > kMaxJsonBytes) return PushFailure(L, "json_encode: result exceeds 1 MiB");
    return (g_lua->check_stack(L, 1) && PushString(L, e.out)) ? 1 : 0;
}

#define HTTP_FUNCTIONS(tag)                                                                    \
    {"request", &LuaRequest, tag}, {"get", &LuaGet, tag}, {"post", &LuaPost, tag},             \
    {"poll", &LuaPoll, tag}, {"state", &LuaState, tag}, {"cancel", &LuaCancel, tag},           \
    {"pending", &LuaPending, tag}, {"version", &LuaVersion, tag},                              \
    {"json_decode", &LuaJsonDecode, tag}, {"json_encode", &LuaJsonEncode, tag},                \
    {"field", &LuaField, tag}, {"urlencode", &LuaUrlEncode, tag}

const LuaBridgeFunction kAddonFunctions[] = {HTTP_FUNCTIONS(nullptr)};
const LuaBridgeFunction kMcFunctions[] = {HTTP_FUNCTIONS(&kMicrocontrollerTag)};
constexpr size_t kFunctionCount = sizeof(kAddonFunctions) / sizeof(kAddonFunctions[0]);

// ---- Settings & Lifecycle ---------------------------------------------------------------

httpc::Limits LoadLimits() {
    httpc::Limits limits;
    std::wstring hosts_w;
    if (swml2::setting(L"http", L"allow_hosts", hosts_w) == SWML_OK) {
        std::string hosts = NarrowUtf8(hosts_w);
        limits.allowHosts.clear();
        std::istringstream ss(hosts);
        std::string tok;
        while (std::getline(ss, tok, ',')) {
            size_t a = tok.find_first_not_of(" \t\r\n");
            size_t b = tok.find_last_not_of(" \t\r\n");
            if (a != std::string::npos && b != std::string::npos) {
                std::string h = tok.substr(a, b - a + 1);
                std::transform(h.begin(), h.end(), h.begin(),
                               [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                limits.allowHosts.push_back(std::move(h));
            }
        }
        if (limits.allowHosts.empty()) limits.allowHosts.push_back("*");
    }
    limits.maxInflight = static_cast<size_t>(swml2::integer(L"http", L"max_inflight", 16, 1, 256));
    limits.maxPerVm = static_cast<size_t>(swml2::integer(L"http", L"max_per_vm", 8, 1, 64));
    limits.ratePerMinute = static_cast<size_t>(swml2::integer(L"http", L"rate_per_minute", 60, 1, 6000));
    limits.maxResponseBytes = static_cast<size_t>(swml2::integer(L"http", L"max_response_bytes", 1048576, 1024, 16777216));
    limits.maxBodyBytes = static_cast<size_t>(swml2::integer(L"http", L"max_body_bytes", 1048576, 1024, 16777216));
    limits.threads = static_cast<int>(swml2::integer(L"http", L"threads", 4, 1, 16));
    limits.idleSeconds = static_cast<double>(swml2::integer(L"http", L"idle_timeout", 30, 5, 600));
    std::wstring local_w;
    if (swml2::setting(L"http", L"local_network", local_w) == SWML_OK) {
        if (local_w == L"none") limits.localNetwork = httpc::LocalNetwork::None;
        else if (local_w == L"all") limits.localNetwork = httpc::LocalNetwork::All;
        else limits.localNetwork = httpc::LocalNetwork::Addons;
    }
    limits.logRequests = swml2::boolean(L"http", L"log_requests", true);
    limits.microcontrollers = swml2::boolean(L"http", L"microcontrollers", true);
    return limits;
}

void OnSweep(const swml_event*, void*) {
    if (g_registry) g_registry->Sweep();
}

void OnVmEvent(const LuaBridgeVmEvent* ev, void*) {
    if (!ev || !g_registry) return;
    if (ev->vm_kind == LUA_BRIDGE_VM_ADDON) {
        if (ev->kind == LUA_BRIDGE_VM_CREATED) {
            g_addon_vms.fetch_add(1, std::memory_order_relaxed);
        } else if (ev->kind == LUA_BRIDGE_VM_DESTROYED) {
            int n = g_addon_vms.load(std::memory_order_relaxed);
            while (n > 0 && !g_addon_vms.compare_exchange_weak(n, n - 1)) {}
            if (n == 1 && g_registry->Count()) {
                LogMsg("last addon VM destroyed: dropping requests");
                g_registry->CloseAll();
            } else if (ev->vm_id) {
                g_registry->CloseOwner(ev->vm_id);
            }
        }
    } else if (ev->kind == LUA_BRIDGE_VM_DESTROYED && ev->vm_id) {
        g_registry->CloseOwner(ev->vm_id);
    }
}

std::string ShadowedSystemDll() {
    HMODULE self = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(&ShadowedSystemDll), &self))
        return {};
    wchar_t path[MAX_PATH] = {}, system[MAX_PATH] = {};
    DWORD n = GetModuleFileNameW(self, path, MAX_PATH);
    UINT s = GetSystemDirectoryW(system, MAX_PATH);
    if (!n || n >= MAX_PATH || !s || s >= MAX_PATH) return {};
    const wchar_t* name = wcsrchr(path, L'\\');
    name = name ? name + 1 : path;
    std::wstring candidate = std::wstring(system) + L"\\" + name;
    if (GetFileAttributesW(candidate.c_str()) == INVALID_FILE_ATTRIBUTES) return {};
    return NarrowUtf8(name);
}

void OnModsReady(const swml_event*, void*) {
    g_lua = swml2::service<LuaBridgeService>(LUA_BRIDGE_SERVICE, LUA_BRIDGE_VERSION);
    if (!g_lua) {
        LogMsg("lua_bridge service unavailable; disabled");
        return;
    }
    uint64_t caps = g_lua->capabilities();
    g_has_get_global = (caps & LUA_BRIDGE_CAP_GET_GLOBAL) != 0;
    g_has_call = (caps & LUA_BRIDGE_CAP_PCALL) != 0;
    g_has_push_value = (caps & LUA_BRIDGE_CAP_PUSH_VALUE) != 0;

    g_registry = new httpc::Registry(nullptr, &LogMsg);
    httpc::Limits limits = LoadLimits();
    g_registry->Configure(limits);

    bool addon = false;
    if (caps & LUA_BRIDGE_CAP_ADDON) {
        addon = g_lua->register_library(swml_self(), LUA_BRIDGE_VM_ADDON, kTableName, kAddonFunctions, kFunctionCount) == SWML_OK;
    }
    bool mc = false;
    if (limits.microcontrollers && (caps & LUA_BRIDGE_CAP_MC)) {
        mc = g_lua->register_library(swml_self(), LUA_BRIDGE_VM_MC, kTableName, kMcFunctions, kFunctionCount) == SWML_OK;
    }
    if (!addon && !mc) {
        LogMsg("no Lua library registered; disabled");
        delete g_registry;
        g_registry = nullptr;
        return;
    }
    g_lua->subscribe_vm_events(swml_self(), &OnVmEvent, nullptr, &g_vm_sub_handle);
    swml2::task(SWML_LANE_GAME, &OnSweep, nullptr, g_sweep_handle, 1000, 1000);
    swlog("http " HTTP_MOD_VERSION " ready (addon=%s mc=%s pcall=%s)",
          addon ? "yes" : "no", mc ? "yes" : "no", g_has_call ? "yes" : "no");
}

bool setup() {
    if (dedicated_server()) return true;
    std::string shadowed = ShadowedSystemDll();
    if (!shadowed.empty()) {
        swlog("http: %s shadows a Windows System32 DLL; refusing to start", shadowed.c_str());
        return false;
    }
    return swml2::on("swml.mods.ready", &OnModsReady, nullptr, g_ready_handle) == SWML_OK;
}

ModSetup registration{setup};

} // namespace
