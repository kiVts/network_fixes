#include "addon_controls.h"
#include "addon_lua.h"
#include "hooks.h"
#include "log.h"
#include "net_shared.h"

#include <windows.h>
#include <algorithm>
#include <cmath>
#include <limits>
#include <type_traits>
#include <cstdio>
#include <vector>

namespace {
using namespace addon_controls;
using addon_lua::TV;

SRWLOCK g_lock = SRWLOCK_INIT;
Registry g_reg;
// Bases, as host_watch.cpp / pacing.cpp read the settings at install.
bool g_kick_available = false;
KickPolicy g_kick_base;
bool g_pacing_on = false;
Pacing g_pacing_base;
// mp_watch.cpp's last host window.
bool g_tick_rate_available = false;
AddonTickRate g_tick_rate;
// The last sample's players (peer ids), for deferSlowPlayerKick.
std::vector<int> g_players;
struct Decision {
    bool any = false;
    char outcome[24] = {};
    int peer_id = -1;
    double world_tps = 0, behind = 0;
    ULONGLONG at = 0;
} g_decision;
AddonPendingKick g_pending;

const char* kind_name(Kind k) { return k == Kind::kick_policy ? "kick policy" : k == Kind::kick_hold ? "kick hold" : "host pacing"; }

// Under the lock.
void expire_locked()
{
    for (const Item& i : g_reg.expire(GetTickCount64()))
        swlog("addon: %s change %llu ended (time up)", kind_name(i.kind), static_cast<unsigned long long>(i.handle));
}

struct Exclusive {
    Exclusive() { AcquireSRWLockExclusive(&g_lock); expire_locked(); }
    ~Exclusive() { ReleaseSRWLockExclusive(&g_lock); }
};

// --- argument helpers ---
// seconds: nil = 60; else a number (clamped to 1..600). false: not a number.
bool seconds_arg(uintptr_t L, int i, double& out)
{
    const TV* v = addon_lua::arg(L, i);
    if (addon_lua::is_nil(v)) {
        out = 60;
        return true;
    }
    return addon_lua::to_number(v, out) && std::isfinite(out);
}
// Optional number field: absent leaves `out` empty; false: present but not a number.
template <class T> bool opt_number(uintptr_t L, const TV* t, const char* key, std::optional<T>& out)
{
    const TV* v = addon_lua::field(L, t, key);
    if (addon_lua::is_nil(v)) return true;
    double d;
    if (!addon_lua::to_number(v, d) || !std::isfinite(d)) return false;
    // into the type's range first: 1e10 as an int was INT_MIN, which the limits then raised to the minimum
    if constexpr (std::is_integral_v<T>) d = std::clamp(d, double(std::numeric_limits<T>::min()), double(std::numeric_limits<T>::max()));
    out = static_cast<T>(d);
    return true;
}
bool opt_bool(uintptr_t L, const TV* t, const char* key, std::optional<bool>& out)
{
    const TV* v = addon_lua::field(L, t, key);
    if (addon_lua::is_nil(v)) return true;
    bool b;
    if (!addon_lua::to_bool(v, b)) return false;
    out = b;
    return true;
}

// --- the functions ---

int __cdecl get_kick_policy(uintptr_t L)
{
    KickPolicy p;
    Decision d;
    bool available;
    {
        Exclusive x;
        available = g_kick_available;
        p = g_reg.kick_policy(g_kick_base);
        d = g_decision;
    }
    if (!available) return addon_lua::fail_logged(L, "getSlowPlayerKickPolicy", "unavailable");
    if (d.any)
        addon_lua::log_call("getSlowPlayerKickPolicy", "mode %s, under %.1f ticks/s for %d s; last decision: %s, player %d, %.0f s ago",
                            mode_name(p.mode), p.minimum_world_tps, p.observation_seconds, d.outcome, d.peer_id,
                            (GetTickCount64() - d.at) / 1000.0);
    else
        addon_lua::log_call("getSlowPlayerKickPolicy", "mode %s, under %.1f ticks/s for %d s; no decision yet",
                            mode_name(p.mode), p.minimum_world_tps, p.observation_seconds);
    addon_lua::push_table(L);
    addon_lua::push_string(L, mode_name(p.mode));
    addon_lua::set_field(L, "mode");
    addon_lua::push_number(L, p.minimum_world_tps);
    addon_lua::set_field(L, "minimum_world_tps");
    addon_lua::push_integer(L, p.observation_seconds);
    addon_lua::set_field(L, "observation_seconds");
    if (d.any) {
        addon_lua::push_table(L);
        addon_lua::push_string(L, d.outcome);
        addon_lua::set_field(L, "outcome");
        addon_lua::push_integer(L, d.peer_id);
        addon_lua::set_field(L, "peer_id");
        addon_lua::push_number(L, d.world_tps);
        addon_lua::set_field(L, "world_tps");
        addon_lua::push_number(L, d.behind);
        addon_lua::set_field(L, "ticks_behind");
        addon_lua::push_number(L, (GetTickCount64() - d.at) / 1000.0);
        addon_lua::set_field(L, "seconds_ago");
        addon_lua::set_field(L, "last_decision");
    }
    return 1;
}

int __cdecl override_kick_policy(uintptr_t L)
{
    const TV* t = addon_lua::arg(L, 1);
    double seconds;
    if (!addon_lua::is_table(t) || !seconds_arg(L, 2, seconds)) return addon_lua::fail_logged(L, "overrideSlowPlayerKickPolicy", "bad_argument");
    KickPatch p;
    const TV* m = addon_lua::field(L, t, "mode");
    if (!addon_lua::is_nil(m)) {
        size_t n = 0;
        const char* s = addon_lua::to_string(m, &n);
        p.mode = s ? parse_mode(s, n) : std::nullopt;
        if (!p.mode) return addon_lua::fail_logged(L, "overrideSlowPlayerKickPolicy", "bad_mode");
    }
    if (!opt_number(L, t, "minimum_world_tps", p.minimum_world_tps) || !opt_number(L, t, "observation_seconds", p.observation_seconds))
        return addon_lua::fail_logged(L, "overrideSlowPlayerKickPolicy", "bad_argument");
    uint64_t h;
    KickPolicy now;
    {
        Exclusive x;
        if (!g_kick_available) h = 0;
        else {
            h = g_reg.add_kick_policy(p, seconds, GetTickCount64());
            now = g_reg.kick_policy(g_kick_base);
        }
    }
    if (!h) return addon_lua::fail_logged(L, "overrideSlowPlayerKickPolicy", "unavailable");
    addon_lua::log_call("overrideSlowPlayerKickPolicy", "change %llu for %d s: now mode %s, under %.1f ticks/s for %d s (a fresh observation window)",
          static_cast<unsigned long long>(h), clamp_seconds(seconds), mode_name(now.mode), now.minimum_world_tps, now.observation_seconds);
    addon_lua::push_integer(L, static_cast<int64_t>(h));
    return 1;
}

int __cdecl get_pending_kicks(uintptr_t L)
{
    AddonPendingKick pending;
    {
        Exclusive x;
        if (g_pending.revision == g_reg.kick_revision() && !g_reg.kick_held(g_pending.peer_id))
            pending = g_pending;
    }

    addon_lua::log_call("getPendingSlowPlayerKicks", "%u pending", pending.steam_id ? 1u : 0u);
    addon_lua::push_table(L);
    if (!pending.steam_id) return 1;

    const auto now = GetTickCount64();
    const double seconds_left = pending.kick_at_ms > now ? (pending.kick_at_ms - now) / 1000.0 : 0.0;
    char steam_id[21];
    snprintf(steam_id, sizeof steam_id, "%llu", static_cast<unsigned long long>(pending.steam_id));

    addon_lua::push_table(L);
    addon_lua::push_integer(L, pending.peer_id);
    addon_lua::set_field(L, "peer_id");
    addon_lua::push_number(L, seconds_left);
    addon_lua::set_field(L, "seconds_left");
    addon_lua::push_number(L, pending.world_tps);
    addon_lua::set_field(L, "world_tps");
    addon_lua::push_number(L, pending.minimum_world_tps);
    addon_lua::set_field(L, "minimum_world_tps");
    addon_lua::push_number(L, pending.ticks_behind);
    addon_lua::set_field(L, "ticks_behind");
    addon_lua::push_integer(L, pending.observation_seconds);
    addon_lua::set_field(L, "observation_seconds");
    addon_lua::set_field(L, steam_id);
    return 1;
}

int __cdecl defer_kick(uintptr_t L)
{
    double peer, seconds;
    if (!addon_lua::to_number(addon_lua::arg(L, 1), peer) || !seconds_arg(L, 2, seconds)) return addon_lua::fail_logged(L, "deferSlowPlayerKick", "bad_argument");
    const int id = int(peer);
    uint64_t h = 0;
    const char* err = nullptr;
    {
        Exclusive x;
        if (!g_kick_available) err = "unavailable";
        else if (std::find(g_players.begin(), g_players.end(), id) == g_players.end()) err = "player_not_found";
        else h = g_reg.add_kick_hold(id, seconds, GetTickCount64());
    }
    if (err) return addon_lua::fail_logged(L, "deferSlowPlayerKick", err);
    addon_lua::log_call("deferSlowPlayerKick", "change %llu: player %d isn't judged for %d s (still counts for host pacing)",
          static_cast<unsigned long long>(h), id, clamp_seconds(seconds));
    addon_lua::push_integer(L, static_cast<int64_t>(h));
    return 1;
}

int __cdecl kick_deferred(uintptr_t L)
{
    double peer;
    if (!addon_lua::to_number(addon_lua::arg(L, 1), peer)) return addon_lua::fail_logged(L, "isSlowPlayerKickDeferred", "bad_argument");
    bool held;
    {
        Exclusive x;
        held = g_reg.kick_held(int(peer));
    }
    addon_lua::log_call("isSlowPlayerKickDeferred", "player %d: %s", int(peer), held ? "held" : "not held");
    addon_lua::push_bool(L, held);
    return 1;
}

int __cdecl get_pacing(uintptr_t L)
{
    Pacing p;
    bool on;
    {
        Exclusive x;
        on = g_pacing_on;
        p = g_reg.pacing(g_pacing_base);
    }
    double period = 16.0;
    int target = 0;
    const bool running = host_pacing_state(period, target);
    addon_lua::log_call("getHostPacing", "%s, players without this mod %s, at most %d ms a tick (%d catching up), now %.2f ms",
                        on && running ? "on" : "off", p.include_vanilla_players ? "count" : "don't count", p.max_tick_ms,
                        p.max_catchup_tick_ms, period);
    addon_lua::push_table(L);
    addon_lua::push_bool(L, on && running);
    addon_lua::set_field(L, "enabled");
    addon_lua::push_bool(L, p.include_vanilla_players);
    addon_lua::set_field(L, "include_vanilla_players");
    addon_lua::push_integer(L, p.max_tick_ms);
    addon_lua::set_field(L, "max_tick_ms");
    addon_lua::push_integer(L, p.max_catchup_tick_ms);
    addon_lua::set_field(L, "max_catchup_tick_ms");
    addon_lua::push_number(L, period);
    addon_lua::set_field(L, "tick_ms");
    addon_lua::push_number(L, period > 0 ? 1000.0 / period : 0);
    addon_lua::set_field(L, "ticks_per_second");
    return 1;
}

// What the world really ran, not host pacing's target: getHostPacing's ticks_per_second stays at 62.5 while the host's
// own CPU, a join or a stall holds the world back.
int __cdecl get_tick_rate(uintptr_t L)
{
    bool available;
    AddonTickRate r;
    {
        Exclusive x;
        available = g_tick_rate_available;
        r = g_tick_rate;
    }
    if (!available) return addon_lua::fail_logged(L, "getWorldTickRate", "unavailable");
    if (!r.at_ms) return addon_lua::fail_logged(L, "getWorldTickRate", "no_sample_yet");
    const double ago = (GetTickCount64() - r.at_ms) / 1000.0;
    addon_lua::log_call("getWorldTickRate", "%.1f ticks/s over %.1f s to host tick %d, tick avg/p95/max %.2f/%.2f/%.1f ms, %.1f s ago",
                        r.ticks_per_second, r.window_seconds, r.host_tick, r.tick_ms_avg, r.tick_ms_p95, r.tick_ms_max, ago);
    addon_lua::push_table(L);
    addon_lua::push_number(L, r.ticks_per_second);
    addon_lua::set_field(L, "ticks_per_second");
    addon_lua::push_number(L, r.tick_ms_avg);
    addon_lua::set_field(L, "tick_ms_avg");
    addon_lua::push_number(L, r.tick_ms_p95);
    addon_lua::set_field(L, "tick_ms_p95");
    addon_lua::push_number(L, r.tick_ms_max);
    addon_lua::set_field(L, "tick_ms_max");
    addon_lua::push_number(L, r.window_seconds);
    addon_lua::set_field(L, "window_seconds");
    addon_lua::push_number(L, ago);
    addon_lua::set_field(L, "seconds_ago");
    addon_lua::push_integer(L, r.host_tick);
    addon_lua::set_field(L, "host_tick");
    return 1;
}

int __cdecl override_pacing(uintptr_t L)
{
    const TV* t = addon_lua::arg(L, 1);
    double seconds;
    if (!addon_lua::is_table(t) || !seconds_arg(L, 2, seconds)) return addon_lua::fail_logged(L, "overrideHostPacing", "bad_argument");
    PacingPatch p;
    if (!opt_bool(L, t, "include_vanilla_players", p.include_vanilla_players) || !opt_number(L, t, "max_tick_ms", p.max_tick_ms) ||
        !opt_number(L, t, "max_catchup_tick_ms", p.max_catchup_tick_ms))
        return addon_lua::fail_logged(L, "overrideHostPacing", "bad_argument");
    uint64_t h = 0;
    Pacing now;
    {
        Exclusive x;
        if (g_pacing_on) {
            h = g_reg.add_pacing(p, seconds, GetTickCount64());
            now = g_reg.pacing(g_pacing_base);
        }
    }
    if (!h) return addon_lua::fail_logged(L, "overrideHostPacing", "unavailable");
    addon_lua::log_call("overrideHostPacing", "change %llu for %d s: now players without this mod %s, at most %d ms a tick (%d while catching up)",
          static_cast<unsigned long long>(h), clamp_seconds(seconds), now.include_vanilla_players ? "count" : "don't count",
          now.max_tick_ms, now.max_catchup_tick_ms);
    addon_lua::push_integer(L, static_cast<int64_t>(h));
    return 1;
}

int __cdecl release(uintptr_t L)
{
    double d;
    if (!addon_lua::to_number(addon_lua::arg(L, 1), d) || d < 1) return addon_lua::fail_logged(L, "releaseOverride", "unknown_handle");
    const uint64_t h = static_cast<uint64_t>(d);
    bool ok;
    {
        Exclusive x;
        ok = g_reg.release(h);
    }
    if (!ok) return addon_lua::fail_logged(L, "releaseOverride", "unknown_handle");
    addon_lua::log_call("releaseOverride", "change %llu released", static_cast<unsigned long long>(h));
    addon_lua::push_bool(L, true);
    return 1;
}

const addon_lua::Entry kFunctions[] = {
    {"getSlowPlayerKickPolicy", &get_kick_policy},
    {"getPendingSlowPlayerKicks", &get_pending_kicks},
    {"overrideSlowPlayerKickPolicy", &override_kick_policy},
    {"deferSlowPlayerKick", &defer_kick},
    {"isSlowPlayerKickDeferred", &kick_deferred},
    {"getHostPacing", &get_pacing},
    {"overrideHostPacing", &override_pacing},
    {"releaseOverride", &release},
    {"getWorldTickRate", &get_tick_rate},
};

bool install()
{
    return addon_lua::install("network_fixes", kFunctions, sizeof kFunctions / sizeof kFunctions[0]);
}

HookRegistrar reg{{"addon Lua", false, &install}};
} // namespace

// --- host_watch.cpp / pacing.cpp ---

void addon_set_kick_base(bool available, int mode, double minimum_world_tps, int observation_seconds)
{
    AcquireSRWLockExclusive(&g_lock);
    g_kick_available = available;
    g_kick_base = {KickMode(mode), minimum_world_tps, observation_seconds};
    ReleaseSRWLockExclusive(&g_lock);
}

AddonKick addon_kick_policy()
{
    Exclusive x;
    const KickPolicy p = g_reg.kick_policy(g_kick_base);
    return {int(p.mode), p.minimum_world_tps, p.observation_seconds, g_reg.kick_revision()};
}

bool addon_kick_held(int peer_id)
{
    Exclusive x;
    return g_reg.kick_held(peer_id);
}

void addon_kick_players(const int* peers, int n)
{
    AcquireSRWLockExclusive(&g_lock);
    g_players.assign(peers, peers + std::max(0, n));
    ReleaseSRWLockExclusive(&g_lock);
}

void addon_kick_decision(const char* outcome, int peer_id, double world_tps, double behind)
{
    AcquireSRWLockExclusive(&g_lock);
    g_decision.any = true;
    snprintf(g_decision.outcome, sizeof g_decision.outcome, "%s", outcome);
    g_decision.peer_id = peer_id;
    g_decision.world_tps = world_tps;
    g_decision.behind = behind;
    g_decision.at = GetTickCount64();
    ReleaseSRWLockExclusive(&g_lock);
}

void addon_publish_pending_kick(const AddonPendingKick& pending)
{
    AcquireSRWLockExclusive(&g_lock);
    g_pending = pending;
    ReleaseSRWLockExclusive(&g_lock);
}

bool addon_take_pending_kick(const AddonPendingKick& pending)
{
    Exclusive x;
    const bool allowed = g_pending.steam_id == pending.steam_id &&
                         g_pending.kick_at_ms == pending.kick_at_ms &&
                         g_reg.kick_revision() == pending.revision && !g_reg.kick_held(pending.peer_id);
    g_pending = {};
    return allowed;
}

void addon_set_pacing_base(bool on, bool include_vanilla, int max_tick_ms, int max_catchup_tick_ms)
{
    AcquireSRWLockExclusive(&g_lock);
    g_pacing_on = on;
    g_pacing_base = {include_vanilla, max_tick_ms, max_catchup_tick_ms};
    ReleaseSRWLockExclusive(&g_lock);
}

AddonPacing addon_pacing()
{
    Exclusive x;
    const Pacing p = g_reg.pacing(g_pacing_base);
    return {p.include_vanilla_players, p.max_tick_ms, p.max_catchup_tick_ms};
}

// --- mp_watch.cpp ---

void addon_set_tick_rate_available(bool on)
{
    AcquireSRWLockExclusive(&g_lock);
    g_tick_rate_available = on;
    ReleaseSRWLockExclusive(&g_lock);
}

void addon_publish_tick_rate(const AddonTickRate& rate)
{
    AcquireSRWLockExclusive(&g_lock);
    g_tick_rate = rate;
    ReleaseSRWLockExclusive(&g_lock);
}
