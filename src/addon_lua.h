#pragma once
#include "game.h"
#include "hooks.h"
#include "log.h"
#include "resolve.h"

#include <windows.h>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace addon_lua {

struct TV { // TValue
    uint64_t v;
    uint32_t tt, pad;
};
static_assert(sizeof(TV) == 16, "TValue");
constexpr uint32_t kNil = 0, kBool = 1, kFloat = 3, kInt = 0x13, kTable = 0x45, kLightFn = 0x16;
constexpr size_t kTop = 0x10, kG = 0x18, kCi = 0x20, kStackLast = 0x30, kGcDebt = 0x18, kRegistry = 0x40;

using Fn = int(__cdecl*)(uintptr_t L);
struct Entry {
    const char* name;
    Fn fn;
};

namespace detail {
using StrNew_t = uintptr_t(__fastcall*)(uintptr_t L, const char* s);
using TableNew_t = uintptr_t(__fastcall*)(uintptr_t L);
using GcStep_t = void(__fastcall*)(uintptr_t L);
using GetStr_t = const TV*(__fastcall*)(uintptr_t table, uintptr_t key);
using SetStr_t = void(__fastcall*)(uintptr_t L, const TV* table, const char* key);
using Setup_t = void(__fastcall*)(uintptr_t script);

inline StrNew_t g_str_new = nullptr;
inline TableNew_t g_table_new = nullptr;
inline GcStep_t g_gc_step = nullptr;
inline GetStr_t g_get_str = nullptr;
inline SetStr_t g_set_str = nullptr;
inline Setup_t g_setup = nullptr;
inline const char* g_mod = nullptr;
inline const Entry* g_entries = nullptr;
inline size_t g_count = 0;
inline volatile long g_tables = 0, g_refused = 0;

template <class T> T& at(uintptr_t p, size_t off) { return *reinterpret_cast<T*>(p + off); }
inline TV*& top(uintptr_t L) { return at<TV*>(L, kTop); }
inline void check_gc(uintptr_t L)
{
    if (at<int64_t>(at<uintptr_t>(L, kG), kGcDebt) > 0) g_gc_step(L);
}
inline const TV* globals(uintptr_t L)
{
    const TV& reg = at<TV>(at<uintptr_t>(L, kG), kRegistry);
    if (reg.tt != kTable || at<uint32_t>(reg.v, 0xc) < 2) return nullptr;
    const TV* g = at<TV*>(reg.v, 0x10) + 1; // LUA_RIDX_GLOBALS = 2
    return g->tt == kTable ? g : nullptr;
}
inline void push_table(uintptr_t L)
{
    const uintptr_t t = g_table_new(L);
    TV* p = top(L);
    p->v = t;
    p->tt = kTable;
    top(L) = p + 1;
    check_gc(L);
}

// After the game's own setup: swml = swml or {}; swml.<mod> = {functions}.
inline bool add_tables(uintptr_t script)
{
    const uintptr_t L = at<uintptr_t>(script, 8);
    if (!L || *reinterpret_cast<const uintptr_t*>(L - 8) != script) return false; // the game keeps the script object in the VM's extra space
    if (reinterpret_cast<uintptr_t>(top(L) + 4) > at<uintptr_t>(L, kStackLast)) return false;
    const TV* g = globals(L);
    if (!g) return false;
    const TV* s = g_get_str(g->v, g_str_new(L, "swml"));
    if (s->tt != kTable) {
        push_table(L);
        g_set_str(L, g, "swml"); // pops it
        s = g_get_str(g->v, g_str_new(L, "swml"));
        if (s->tt != kTable) return false;
    }
    TV* parent = top(L); // swml stays on the stack while its member is filled
    *parent = *s;
    top(L) = parent + 1;
    push_table(L);
    TV* mine = top(L) - 1;
    for (size_t i = 0; i < g_count; ++i) {
        TV* f = top(L);
        f->v = reinterpret_cast<uint64_t>(g_entries[i].fn);
        f->tt = kLightFn;
        top(L) = f + 1;
        g_set_str(L, mine, g_entries[i].name);
    }
    g_set_str(L, parent, g_mod); // pops the module table
    top(L) = parent;             // and swml
    return true;
}

inline bool add_tables_guarded(uintptr_t script)
{
    __try {
        return add_tables(script);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

inline void __fastcall setup_detour(uintptr_t script)
{
    g_setup(script);
    if (add_tables_guarded(script)) {
        if (InterlockedIncrement(&g_tables) <= 3) swlog("addon Lua: swml.%s added to an addon script", g_mod);
    } else if (InterlockedIncrement(&g_refused) <= 3) {
        swlog("addon Lua: an addon script's Lua state isn't laid out as expected; swml.%s not added to it", g_mod);
    }
}

inline uintptr_t vtable_slot(const char* rtti_class, int slot)
{
    const uintptr_t vt = native_find_vtable(rtti_class);
    if (!vt) return 0;
    uintptr_t f = 0;
    __try {
        f = *reinterpret_cast<const uintptr_t*>(vt + 8 * static_cast<size_t>(slot));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
    MEMORY_BASIC_INFORMATION mi{};
    if (!f || !VirtualQuery(reinterpret_cast<const void*>(f), &mi, sizeof mi) || mi.State != MEM_COMMIT) return 0;
    return (mi.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) ? f : 0;
}
} // namespace detail

// Hooks the addon script setup; `mod` names the table (swml.<mod>). Call once from the mod's install(). The entries
// must live as long as the mod.
inline bool install(const char* mod, const Entry* entries, size_t count)
{
    using namespace detail;
    g_str_new = reinterpret_cast<StrNew_t>(game_live(0x1400b5650));   // luaS_new
    g_table_new = reinterpret_cast<TableNew_t>(game_live(0x1400ba830)); // luaH_new
    g_gc_step = reinterpret_cast<GcStep_t>(game_live(0x1400a61d0));    // luaC_step
    g_get_str = reinterpret_cast<GetStr_t>(game_live(0x1400bab20));    // luaH_getshortstr
    g_set_str = reinterpret_cast<SetStr_t>(game_live(0x1400983d0));    // auxsetstr (lua_setfield's core)
    const uintptr_t setup = vtable_slot("c_playlist_lua_script", 3);
    if (!g_str_new || !g_table_new || !g_gc_step || !g_get_str || !g_set_str || !setup) {
        swlog("addon Lua: the game's Lua functions or addon script setup aren't known on this build; swml.%s off", mod);
        return false;
    }
    g_mod = mod;
    g_entries = entries;
    g_count = count;
    const bool ok = hook_address(setup, reinterpret_cast<void*>(&setup_detour), reinterpret_cast<void**>(&g_setup));
    swlog("addon Lua: swml.%s %s (%zu functions for addon scripts)", mod, ok ? "on" : "FAILED", count);
    return ok;
}

// --- for the functions themselves (called by Lua on the script's thread) ---

inline int arg_count(uintptr_t L)
{
    const TV* func = *reinterpret_cast<TV* const*>(detail::at<uintptr_t>(L, kCi));
    return static_cast<int>(detail::top(L) - (func + 1));
}
// Argument i (1-based); nullptr when absent.
inline const TV* arg(uintptr_t L, int i)
{
    const TV* func = *reinterpret_cast<TV* const*>(detail::at<uintptr_t>(L, kCi));
    return i >= 1 && i <= arg_count(L) ? func + i : nullptr;
}
inline bool is_nil(const TV* v) { return !v || (v->tt & 0xf) == 0; }
inline bool is_table(const TV* v) { return v && v->tt == kTable; }
inline bool to_number(const TV* v, double& out)
{
    if (!v) return false;
    if (v->tt == kFloat) {
        double d;
        std::memcpy(&d, &v->v, sizeof d);
        out = d;
        return true;
    }
    if (v->tt == kInt) {
        out = static_cast<double>(static_cast<int64_t>(v->v));
        return true;
    }
    return false;
}
inline bool to_bool(const TV* v, bool& out)
{
    if (!v || v->tt != kBool) return false;
    out = static_cast<uint32_t>(v->v) != 0;
    return true;
}
// String bytes (not copied; valid while the value is reachable) or nullptr.
inline const char* to_string(const TV* v, size_t* len = nullptr)
{
    if (!v || (v->tt & 0xf) != 4) return nullptr;
    const uintptr_t ts = v->v;
    if (len) *len = v->tt == 0x44 ? detail::at<uint8_t>(ts, 0xb) : detail::at<size_t>(ts, 0x10);
    return reinterpret_cast<const char*>(ts + 0x18);
}
// table[key] (a nil value when missing); nullptr when `table` isn't a table.
inline const TV* field(uintptr_t L, const TV* table, const char* key)
{
    if (!is_table(table)) return nullptr;
    return detail::g_get_str(table->v, detail::g_str_new(L, key));
}

inline void push_nil(uintptr_t L)
{
    TV* p = detail::top(L);
    p->v = 0;
    p->tt = kNil;
    detail::top(L) = p + 1;
}
inline void push_bool(uintptr_t L, bool b)
{
    TV* p = detail::top(L);
    p->v = b ? 1 : 0;
    p->tt = kBool;
    detail::top(L) = p + 1;
}
inline void push_number(uintptr_t L, double d)
{
    TV* p = detail::top(L);
    std::memcpy(&p->v, &d, sizeof d);
    p->tt = kFloat;
    detail::top(L) = p + 1;
}
inline void push_integer(uintptr_t L, int64_t i)
{
    TV* p = detail::top(L);
    p->v = static_cast<uint64_t>(i);
    p->tt = kInt;
    detail::top(L) = p + 1;
}
inline void push_string(uintptr_t L, const char* s)
{
    const uintptr_t ts = detail::g_str_new(L, s);
    TV* p = detail::top(L);
    p->v = ts;
    p->tt = detail::at<uint8_t>(ts, 8) | 0x40u;
    detail::top(L) = p + 1;
    detail::check_gc(L);
}
inline void push_table(uintptr_t L) { detail::push_table(L); }
// Pops the value on top into the table on top just under it: t[key] = value.
inline void set_field(uintptr_t L, const char* key) { detail::g_set_str(L, detail::top(L) - 2, key); }

// The usual failure: nil, reason.
inline int fail(uintptr_t L, const char* reason)
{
    push_nil(L);
    push_string(L, reason);
    return 2;
}

// One log line per call, so every action of an addon script shows in the mod's log: "addon Lua: swml.<mod>.<fn>: text".
// A function a script calls every tick logs its first 10 calls of each 10 s (the next line says how many were left out).
inline void log_call(const char* fn, const char* fmt, ...)
{
    struct Slot {
        const char* fn;
        ULONGLONG window;
        unsigned lines, skipped;
    };
    static Slot slots[16] = {};
    static SRWLOCK lock = SRWLOCK_INIT;
    const ULONGLONG now = GetTickCount64();
    unsigned skipped = 0;
    AcquireSRWLockExclusive(&lock);
    for (Slot& x : slots) {
        if (x.fn && x.fn != fn) continue;
        if (!x.fn || now - x.window >= 10000) {
            x.fn = fn;
            x.window = now;
            x.lines = 0;
        }
        if (x.lines >= 10) {
            x.skipped++;
            ReleaseSRWLockExclusive(&lock);
            return;
        }
        x.lines++;
        skipped = x.skipped;
        x.skipped = 0;
        break;
    }
    ReleaseSRWLockExclusive(&lock);
    char text[256];
    va_list a;
    va_start(a, fmt);
    vsnprintf(text, sizeof text, fmt, a);
    va_end(a);
    if (skipped) swlog("addon Lua: swml.%s.%s: %s (%u earlier calls not logged)", detail::g_mod, fn, text, skipped);
    else swlog("addon Lua: swml.%s.%s: %s", detail::g_mod, fn, text);
}
// fail() with its log line.
inline int fail_logged(uintptr_t L, const char* fn, const char* reason)
{
    log_call(fn, "refused: %s", reason);
    return fail(L, reason);
}

} // namespace addon_lua
