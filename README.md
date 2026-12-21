# HTTP Client (`http`)

Real HTTP/HTTPS requests (via WinHTTP) and JSON helpers for Stormworks **addon/mission** and **microcontroller** Lua scripts (`http.*`).

Requires `lua_bridge`.

## Configuration

All limits are editable directly in the SWML launcher (**Settings** tab) via `settings.schema.json`:
- `allow_hosts` (default `""` — empty blocks all requests until you explicitly add hosts or `*.domain`)
- `max_inflight` (default `16`), `max_per_vm` (default `8`), `rate_per_minute` (default `60`)
- `max_response_bytes` / `max_body_bytes` (default `1048576`)
- `threads` (default `4`), `idle_timeout` (default `30` s)
- `local_network` (`none` / `addons` / `all`, default `none`)
- `log_requests` (default `true` — logs method, scheme, host, and port only; never paths, headers, or bodies)
- `microcontrollers` (default `false` — opt-in so workshop vehicles cannot access the network unless enabled)

## Technical notes (review transparency)

- **No game addresses or native hooks** in this DLL (all Lua VM integration goes through `lua_bridge`).
- **Network**: outbound HTTP/HTTPS via Windows `winhttp.lib` (`#pragma comment(lib, "winhttp.lib")`) and DNS validation via `ws2_32.lib` (`#pragma comment(lib, "ws2_32.lib")`) on a bounded worker pool. Disabled by default (`default_enabled = 0`), deny-by-default (`allow_hosts = ""`, `local_network = "none"`, `microcontrollers = false`).
- **SSRF / DNS rebinding / redirect guards**:
  - Automatic WinHTTP redirects are always disabled (`WINHTTP_DISABLE_REDIRECTS`); redirects are handled manually (max 5 hops, no `https -> http` downgrade, cross-origin sensitive headers stripped, full `allow_hosts` + local IP + DNS revalidation on every hop).
  - When `local_network` forbids local access, hostnames are resolved with `getaddrinfo` before connecting and rejected if any returned address is loopback, private, link-local, CGNAT, unspecified, multicast, reserved, documentation, NAT64, or IPv4-mapped/embedded IPv6. System/auto proxies and `insecure=1` TLS are refused. Plain HTTP connects directly to the validated IP with an explicit `Host:` header; HTTPS validates both `WINHTTP_CALLBACK_STATUS_CONNECTED_TO_SERVER` and `WINHTTP_OPTION_CONNECTION_INFO` while keeping full TLS certificate verification.
- **Win32 APIs used**: WinHTTP, Winsock (`WSAStartup`, `getaddrinfo`, `freeaddrinfo`, `inet_pton`, `inet_ntop`), `GetModuleHandleExW`, `GetModuleHandleW`, `GetModuleFileNameW`, `GetSystemDirectoryW`, `GetFileAttributesW` (system DLL shadowing guard), `WideCharToMultiByte`, `MultiByteToWideChar`.
- **No registry writes, no subprocesses, no file writes, no input capture.**
