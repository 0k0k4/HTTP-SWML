# HTTP Client (`http`)

Real HTTP/HTTPS requests (via WinHTTP) and JSON helpers for Stormworks **addon/mission** and **microcontroller** Lua scripts (`http.*`).

Requires `lua_bridge`.

## Configuration

All limits are editable directly in the SWML launcher (**Settings** tab) via `settings.schema.json`:
- `allow_hosts` (default `*`)
- `max_inflight` (default `16`), `max_per_vm` (default `8`), `rate_per_minute` (default `60`)
- `max_response_bytes` / `max_body_bytes` (default `1048576`)
- `threads` (default `4`), `idle_timeout` (default `30` s)
- `local_network` (`none` / `addons` / `all`, default `addons`)
- `log_requests` (default `true` — logs method, scheme, host, and port only; never paths, headers, or bodies)
- `microcontrollers` (default `true`)

## Technical notes (review transparency)

- **No game addresses or native hooks** in this DLL (all Lua VM integration goes through `lua_bridge`).
- **Network**: outbound HTTP/HTTPS via Windows `winhttp.lib` on a bounded worker pool, gated by `allow_hosts`, `local_network`, and per-VM rate limits. Disabled by default (`default_enabled = 0`).
- **Win32 APIs used**: WinHTTP, `GetModuleHandleExW`, `GetModuleFileNameW`, `GetSystemDirectoryW`, `GetFileAttributesW` (system DLL shadowing guard), `WideCharToMultiByte`.
- **No registry writes, no subprocesses, no file writes, no input capture.**
