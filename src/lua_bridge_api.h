#pragma once
// Lua Bridge SDK service ("lua_bridge.lua", version 1) for SWML mods.
//
// Lets ANY SWML mod register global Lua libraries into Stormworks microcontroller
// and/or addon (mission) Lua VMs without scanning or hooking the game binary itself.
//
// Usage:
//   1. Copy this header into your mod's src/ folder.
//   2. Add `depends = lua_bridge` and `api = 3` to your mod.ini.
//   3. In `swml.mods.ready`, fetch the service:
//        const auto* lua = swml2::service<LuaBridgeService>(LUA_BRIDGE_SERVICE, LUA_BRIDGE_VERSION);
//   4. Register your functions:
//        static const LuaBridgeFunction kFns[] = { {"hello", &my_hello, nullptr} };
//        lua->register_library(swml_self(), LUA_BRIDGE_VM_MC | LUA_BRIDGE_VM_ADDON, "mymod", kFns, 1);
//
// Threading & lifetime:
//   - register_library / subscribe_vm_events may be called from any thread (typically mods.ready).
//   - LuaBridgeCallback runs synchronously on the game's Lua VM execution thread.
//   - VM lifecycle events run synchronously when a VM initializes or closes (keep callbacks short).
//   - `L` is valid only for the duration of the Lua callback; never store `L`.
//   - Libraries are applied to newly created VMs. Existing VMs created before registration are not mutated.
//
// All tables and function pointers remain valid for the process lifetime.
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "swml_v2.h"

#ifdef __cplusplus
extern "C" {
#endif

#define LUA_BRIDGE_SERVICE "lua_bridge.lua"
#define LUA_BRIDGE_VERSION 1u

enum {
    LUA_BRIDGE_VM_MC    = 1u << 0, // Microcontroller Lua VMs (c_microprocessor_lua_script)
    LUA_BRIDGE_VM_ADDON = 1u << 1, // Addon/mission Lua VMs (c_playlist_lua_script)
};

enum {
    LUA_BRIDGE_CAP_MC         = 1ull << 0, // Microcontroller VM hooks active
    LUA_BRIDGE_CAP_ADDON      = 1ull << 1, // Addon VM hooks active
    LUA_BRIDGE_CAP_PCALL      = 1ull << 2, // Protected Lua calls available
    LUA_BRIDGE_CAP_PUSH_VALUE = 1ull << 3, // push_value available
    LUA_BRIDGE_CAP_GET_GLOBAL = 1ull << 4, // get_global available
    LUA_BRIDGE_CAP_BINARY_STR = 1ull << 5, // Byte-exact push_string (embedded NUL preserved)
};

typedef enum LuaBridgeType {
    LUA_BRIDGE_TYPE_NONE          = -1,
    LUA_BRIDGE_TYPE_NIL           = 0,
    LUA_BRIDGE_TYPE_BOOLEAN       = 1,
    LUA_BRIDGE_TYPE_LIGHTUSERDATA = 2,
    LUA_BRIDGE_TYPE_NUMBER        = 3,
    LUA_BRIDGE_TYPE_STRING        = 4,
    LUA_BRIDGE_TYPE_TABLE         = 5,
    LUA_BRIDGE_TYPE_FUNCTION      = 6,
    LUA_BRIDGE_TYPE_USERDATA      = 7,
    LUA_BRIDGE_TYPE_THREAD        = 8,
    LUA_BRIDGE_TYPE_INTEGER       = 9,
} LuaBridgeType;

typedef enum LuaBridgeVmEventKind {
    LUA_BRIDGE_VM_CREATED   = 1,
    LUA_BRIDGE_VM_DESTROYED = 2,
} LuaBridgeVmEventKind;

typedef struct LuaBridgeVmEvent {
    uint32_t size;
    uint32_t kind;    // LuaBridgeVmEventKind
    uint32_t vm_kind; // LUA_BRIDGE_VM_MC or LUA_BRIDGE_VM_ADDON
    uint32_t reserved;
    uint64_t vm_id;   // Unique monotonic identifier for this VM instance
} LuaBridgeVmEvent;

// Callback invoked when Lua calls a registered function.
// Returns the number of values pushed onto the Lua stack.
typedef int (*LuaBridgeCallback)(void* L, void* user_data);

typedef struct LuaBridgeFunction {
    const char* name;
    LuaBridgeCallback callback;
    void* user_data;
} LuaBridgeFunction;

typedef void (*LuaBridgeVmCallback)(const LuaBridgeVmEvent* event, void* user_data);

#define LUA_BRIDGE_MAX_STRING_BYTES (16u * 1024u * 1024u)
#define LUA_BRIDGE_MAX_ARRAY_HINT   (1u << 20)

typedef struct LuaBridgeService {
    swml_service_header header; // {version = LUA_BRIDGE_VERSION, size = sizeof(LuaBridgeService)}

    uint64_t (*capabilities)(void);

    // Register a global library table into microcontroller and/or addon VMs.
    // vm_mask is a bitwise OR of LUA_BRIDGE_VM_MC / LUA_BRIDGE_VM_ADDON.
    // Multiple mods may register distinct function names under different tables (or the same table).
    swml_result (*register_library)(swml_mod* owner, uint32_t vm_mask,
                                    const char* table_name,
                                    const LuaBridgeFunction* funcs, size_t count);

    // Subscribe / unsubscribe to VM lifecycle events.
    swml_result (*subscribe_vm_events)(swml_mod* owner, LuaBridgeVmCallback callback,
                                       void* user_data, swml_handle* out_handle);
    swml_result (*unsubscribe_vm_events)(swml_mod* owner, swml_handle handle);

    // Unique monotonic identifier of the calling Lua VM (0 if unavailable).
    uint64_t (*vm_id)(void* L);

    // Stack & type inspection (1-based positive indices or -1-based negative indices).
    int  (*get_top)(void* L);
    void (*pop)(void* L, int count);
    bool (*check_stack)(void* L, int extra);
    LuaBridgeType (*get_type)(void* L, int idx);

    // Argument readers. copy_string copies byte-for-byte including embedded NULs,
    // writes a trailing NUL when cap > out_len, and returns false with *out_len set
    // to the required length if cap < length.
    bool   (*copy_string)(void* L, int idx, char* out, size_t cap, size_t* out_len);
    double (*arg_number)(void* L, int idx, double def_val);
    bool   (*arg_bool)(void* L, int idx, bool def_val);

    // Value pushers.
    bool (*push_nil)(void* L);
    bool (*push_bool)(void* L, bool val);
    bool (*push_integer)(void* L, int64_t val);
    bool (*push_number)(void* L, double val);
    bool (*push_string)(void* L, const char* data, size_t len);
    bool (*push_value)(void* L, int idx);

    // Table & global helpers.
    bool (*create_table)(void* L, uint32_t array_hint);
    bool (*get_global)(void* L, const char* name);
    bool (*get_field)(void* L, int idx, const char* key);
    bool (*set_field)(void* L, int idx, const char* key);

    // Protected call into Lua (function followed by nargs values on stack).
    // Pops function + args, pushes nresults (or 0 on error with err_buf filled).
    swml_result (*pcall)(void* L, int nargs, int nresults, char* err_buf, size_t err_cap);
} LuaBridgeService;

#ifdef __cplusplus
}
#endif
