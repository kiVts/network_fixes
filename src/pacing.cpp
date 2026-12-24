
#include "game.h"
#include "hooks.h"
#include "log.h"
#include "net_shared.h"
#include "sdk.h"

#include <windows.h>
#include <algorithm>
#include <atomic>
#include <climits>
#include <map>
#include <string>
#include <vector>

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

namespace {

constexpr double kGameTickMs = 16.0;
constexpr DWORD kReportMaxAgeMs = 2000;
constexpr DWORD kStepMs = 250;
constexpr double kProvenMs = 3.0;     // eased this far with every client keeping up: room to spare
constexpr double kQuietMaxStep = 0.5;
constexpr double kFloorMarginMs = 0.5; // the fast ease-back stops this far above where a client last fell behind
constexpr DWORD kFloorKeepMs = 120000; // ... remembered this long
constexpr double kVanillaFrameRoom = 1.05;
// A logic loop at this rate or more waits for its own 16 ms clock (it tops out at 62.5): time to spare, no limit.
constexpr int kVanillaIdleLoops = 60;
// The rule ends once the player has shown loops to spare (kVanillaFreeRoom over the tick rate, or idle) this long, or
// when it leaves.
constexpr double kVanillaFreeRoom = 1.15;
constexpr DWORD kVanillaFloorKeepMs = 120000;
constexpr int kSaturatedTicks = 8;       // that far behind (beyond its buffer) a client plays as fast as it can
constexpr DWORD kCapMinWindowMs = 1000;  // between two reports at least this long
constexpr double kCapMinRate = 10.0;     // ticks/s: under this it's a stall on that PC (map, editor, alt-tab), not its limit
constexpr DWORD kCapKeepMs = 60000;
constexpr double kCapDrainDeep = 1.15, kCapDrainNear = 1.05; // period / limit while behind (deep: > 60 ticks)

constexpr uintptr_t kIsHost = 0x140ceb6ff; // byte: 1 host / single player, 0 client
constexpr uintptr_t kZoneAdd = 0x1401acbf0, kZoneName = 0x1401acd20, kZoneBegin = 0x1401ad030, kZoneEnd = 0x1401ad0d0,
                    kFrameEnd = 0x1401acf90;
constexpr uint32_t kProfChannels = 0x18, kProfChannelCount = 0x20, kChanZoneCount = 0x8, kChanName = 0x10,
                   kChanNameLen = 0x18;
struct GameString {
    const char* text;
    uint32_t len, cap;
};
using ZoneAdd_t = void(__fastcall*)(void* profiler, unsigned channel, unsigned zone, const GameString* name);
using Zone_t = void(__fastcall*)(void* profiler, unsigned channel, unsigned zone);
using FrameEnd_t = void(__fastcall*)(void* profiler, unsigned channel);
ZoneAdd_t g_zone_add = nullptr, g_zone_name = nullptr;
Zone_t g_zone_begin = nullptr, g_zone_end = nullptr;
FrameEnd_t g_orig_frame_end = nullptr;
unsigned g_wait_zone = 0;  // 0: not added (yet)
bool g_zone_tried = false; // added, or found not addable
DWORD g_update_tid = 0;
int64_t g_loop_start = 0;
bool g_waited = false; // this iteration's wait already ran inside the frame

bool g_on = false;
const volatile uint8_t* g_is_host = nullptr;
int g_target = 2;
double g_max_ms = 33;
double g_catchup_max_ms = 40;
int g_queue_limit_ms = 250; // pacing_queue_ms
bool g_vanilla = false;      // host_pacing_for_vanilla
int g_vanilla_target = 5;
LARGE_INTEGER g_freq{};

// Update thread only.
HANDLE g_timer = nullptr;
double g_period = kGameTickMs;
DWORD g_last_step = 0, g_last_log = 0, g_quiet_since = 0;
double g_quiet_period = kGameTickMs; // the period when every client last got back within the target
double g_floor_period = kGameTickMs; // the period when a client last started falling behind
DWORD g_floor_at = 0;                // when (0: none, or older than kFloorKeepMs)
bool g_floor_vanilla = false;        // that was a player without the mod (kVanillaFrameRoom)
bool g_frames_held = false;          // the last ease-back stopped at that player's logic loop rate
std::atomic<uint64_t> g_holding{0};  // SteamID64 of the player the world was held for at the last step (0: nobody)
bool g_was_behind = false;
int g_last_backlog = -1, g_worst_backlog = 0;
int g_last_queue = -1, g_worst_queue = 0;
double g_period_sum = 0;
int g_period_n = 0;
double g_wait_ms = 0;
uint64_t g_wait_ticks = 0, g_ticks = 0;
double g_wait_total_ms = 0; // the same, never reset (the slow-player kick's samples, host_pacing_waited_ms)
uint64_t g_ticks_total = 0; // update loop passes (host ticks) since start, never reset
double g_cap_period = 0;
uint64_t g_cap_id = 0; // the player g_cap_period was learnt from (the one the world is held for at it)
DWORD g_cap_at = 0, g_cap_logged = 0;
double g_cap_pending = 0;
constexpr DWORD kCapJoinMs = 30000;
bool g_cap_joining = false; // g_cap_period is such a limit
// What a player manages while it catches up, from where its backlog was largest until it is gone: at least that is its
// pace (the same client drained 68 ticks within a second). Its reports may be this late, so that much is added to the
// time. Faster than the known limit: the limit goes there, and the world eases to it on the quick steps, with nothing
// left to prove on the way.
constexpr DWORD kDrainSlackMs = 500;
DWORD g_drain_at = 0;
int g_drain_raw = 0;
uint64_t g_drain_ticks = 0, g_drain_id = 0;
bool g_drain_full = false;
bool g_drained = false; // the ease-back runs on the quick steps down to g_drained_to, a pace that was shown
double g_drained_to = kGameTickMs;
bool g_learn_joins = false;
DWORD g_cap_quiet = 0;
constexpr DWORD kCapProbeMs = 10000;
constexpr DWORD kFrozenReportMs = 2000;
constexpr int kNetQueuedMs = 100; // a player in the game this far over its minimum ping: its updates wait in a network queue
constexpr int kMaxPlayers = 64;
// Per modded player (by Steam ID): its last report and since when it has stood still (the frozen rule, per player:
// 1.14.0 judged only the largest report, so one frozen joiner hid a slow player with a smaller backlog).
struct ReportSeen {
    int last = -2;
    DWORD changed = 0, seen = 0, first = 0;
};
std::map<uint64_t, ReportSeen> g_report_seen;
// What the period followed at the last step, player by player (the "pacing 5s" line).
struct Considered {
    uint64_t steam_id;
    int16_t peer;     // -1: not known (a modded player whose record wasn't in the last scan)
    bool modded;
    int raw;          // ticks behind as reported (modded) or counted (without the mod)
    int counts;       // what it counted as on the modded target's scale (-1: nothing)
    const char* held; // why it was held (neither slower nor faster), or nullptr
};
std::vector<Considered> g_considered;
DWORD g_anchor_at = 0;
int g_anchor_raw = 0;
uint64_t g_anchor_ticks = 0;

// Learns the slowest client's limit from `raw` (ticks behind as it reported them, -1 none). While it is at least
// kSaturatedTicks behind it simulates flat out, so between two different reports the host's ticks minus the backlog's
// growth are what it managed in that time. Vanilla reports come every 60 frames of the client (1-15 s): `raw` changes
// only with a new one, which is when a window ends.
bool g_map_mode = false; // host_map_pacing_period_ms: the host simulates on its main loop, on_idle doesn't count ticks

// The backlog of the player whose drain is followed is gone: the world goes back quickly to the pace it showed, and a
// slower limit learnt from it is replaced (one learnt while it loaded in is forgotten).
void learn_drained(DWORD now, int raw)
{
    if (!g_drain_at) return;
    const double took = double(now - g_drain_at + kDrainSlackMs);
    const double played = double(g_ticks_total - g_drain_ticks) + double(g_drain_raw - raw);
    const bool shown_full = g_drain_full;
    g_drain_at = 0;
    g_drain_full = false;
    if (g_learn_joins || played <= 0) return;
    double sample = std::max(kGameTickMs, took / played);
    if (shown_full || sample <= kGameTickMs + kFloorMarginMs) sample = kGameTickMs;
    if (g_cap_period > 0 && g_cap_id == g_drain_id) {
        if (g_cap_joining) sample = kGameTickMs; // it has loaded in: nothing known against its pace
        if (sample >= g_cap_period) return;
        const bool full = sample <= kGameTickMs;
        g_cap_joining = false;
        g_cap_period = full ? 0 : sample;
        g_cap_at = full ? 0 : now ? now : 1;
        g_floor_period = sample;
        g_floor_at = g_cap_at;
    } else if (g_cap_period > 0) {
        return; // another player's limit holds the world
    }
    if (sample >= g_period) return;
    g_drained = true;
    g_drained_to = sample;
    swlog("host pacing: the player %d ticks behind has caught up; back from %.1f to %.1f ticks/s", g_drain_raw,
          1000.0 / g_period, 1000.0 / sample);
}

void learn_capacity(DWORD now, int raw, uint64_t raw_id)
{
    if (g_cap_at && now - g_cap_at > kCapKeepMs) g_cap_period = 0, g_cap_at = 0;
    if (g_map_mode) {
        g_anchor_at = 0;
        g_drain_at = 0;
        return;
    }
    if (raw < kSaturatedTicks) {
        g_anchor_at = 0;
        g_cap_pending = 0;
        if (raw >= 0) learn_drained(now, raw);
        g_drain_at = 0;
        if (raw < 0) g_cap_period = 0, g_cap_at = 0;
        return;
    }
    if (!g_drain_at || raw >= g_drain_raw || raw_id != g_drain_id)
        g_drain_at = now ? now : 1, g_drain_raw = raw, g_drain_ticks = g_ticks_total, g_drain_id = raw_id, g_drain_full = false;
    if (!g_anchor_at) {
        g_anchor_at = now ? now : 1, g_anchor_raw = raw, g_anchor_ticks = g_ticks_total;
        return;
    }
    if (raw == g_anchor_raw || now - g_anchor_at < kCapMinWindowMs) return;
    const bool long_window = now - g_anchor_at >= 3000; // a hitch doesn't keep it behind for that long
    const double played = double(g_ticks_total - g_anchor_ticks) - double(raw - g_anchor_raw);
    const double rate = played * 1000.0 / double(now - g_anchor_at);
    g_anchor_at = now ? now : 1, g_anchor_raw = raw, g_anchor_ticks = g_ticks_total;
    if (rate < kCapMinRate) return;
    const double sample = std::clamp(1000.0 / rate, kGameTickMs, g_catchup_max_ms);
    if (sample <= kGameTickMs + kFloorMarginMs) {
        // It plays the game's own pace and more (a stall on its PC is over): nothing to hold the world for.
        g_drain_full = raw_id == g_drain_id;
        g_cap_period = 0, g_cap_at = 0;
        g_floor_period = sample;
        g_floor_at = now ? now : 1;
        return;
    }
    if (g_cap_period <= 0 && g_cap_pending <= 0 && !long_window) {
        g_cap_pending = sample; // see g_cap_pending: confirmed by the next window or dropped
        return;
    }
    g_cap_pending = 0;
    g_cap_period = g_cap_period > 0 && sample > g_cap_period ? 0.5 * (g_cap_period + sample) : sample;
    g_cap_at = now ? now : 1;
    g_cap_id = raw_id;
    const auto seen = g_report_seen.find(raw_id);
    g_cap_joining = !g_learn_joins && seen != g_report_seen.end() && now - seen->second.first < kCapJoinMs;
    // where the fast ease-back stops (below, the slow 0.05 ms steps; above, step() holds it while this is known)
    g_floor_period = g_cap_period;
    g_floor_at = g_cap_at;
    if (!g_cap_logged || now - g_cap_logged > 10000) {
        g_cap_logged = now ? now : 1;
        swlog("host pacing: the slowest client keeps up with about %.1f ticks/s (%.1f ms per tick, measured while it was "
              "%d ticks behind); the world is held there", 1000.0 / g_cap_period, g_cap_period, raw);
    }
}

const char* g_driver = "the update loop"; // what runs step(): the game's update loop events, or the host's own ticks
bool g_tick_driven = false;
std::atomic<DWORD> g_last_step_any{0}; // the last step (GetTickCount, 0 = never), for host_watch's check that pacing runs
std::string player_name(const Considered& c)
{
    return c.peer >= 0 ? "player " + std::to_string(c.peer) : std::string("a player");
}
void log_pacing_5s(int behind, bool hold, const PlayerView* views, int n_views)
{
    bool over = g_period > kGameTickMs + 0.05 || behind > g_target;
    for (const auto& c : g_considered) over |= c.raw > (c.modded ? g_target : g_vanilla_target);
    for (int i = 0; i < n_views; ++i)
        over |= views[i].state != PlayerView::modded && views[i].behind > g_vanilla_target;
    if (!over) return;
    std::string why;
    const bool someone_counted_over = std::any_of(g_considered.begin(), g_considered.end(),
                                                  [](const Considered& c) { return !c.held && c.counts > g_target; });
    if (behind > g_target && g_period >= (behind > 60 ? g_catchup_max_ms : g_max_ms) - 0.01)
        why = "slowing: at its most (max_tick_ms)";
    else if (behind > g_target)
        why = g_period > kGameTickMs + 0.05 ? "slowing" : "slowing: starting";
    else if (g_period > kGameTickMs + 0.05)
        why = g_cap_period > 0 && g_period <= g_cap_period + 0.05 ? "held at the slowest player's limit"
              : g_frames_held ? "held: a player without the mod has no logic loops to spare for a faster world"
              : behind > g_target / 2 ? "holding: the slowest player is at its target (eases back under half of it)"
                                      : "easing back";
    else if (hold)
        why = "not slowing: every player behind is held";
    else if (!someone_counted_over) {
        bool uncounted = false;
        for (int i = 0; i < n_views; ++i)
            uncounted |= views[i].state != PlayerView::modded && views[i].state != PlayerView::counted &&
                         views[i].behind > g_vanilla_target;
        why = uncounted ? "not slowing: the players behind aren't counted (see each)"
                        : "not slowing: nobody counted is over its target";
    }
    char b[256];
    snprintf(b, sizeof b, "pacing 5s: tick period %.1f ms (%.1f ticks/s), run by %s; %s (targets: %d ticks with the mod, %d "
             "without%s)", g_period, 1000.0 / g_period, g_driver, why.c_str(), g_target, g_vanilla_target,
             g_vanilla ? "" : ", players without the mod not counted: host_pacing_for_vanilla=0");
    std::string line = b;
    std::vector<uint64_t> listed;
    for (const auto& c : g_considered) {
        listed.push_back(c.steam_id);
        if (c.modded)
            snprintf(b, sizeof b, " | %s (mod): %d behind%s%s", player_name(c).c_str(), c.raw,
                     c.held ? ", held: " : "", c.held ? (std::string(c.held) == "frozen" ? "its report stood still for 2 s "
                                                         "and its game sent no moving net stats" : "its ping is over 100 ms "
                                                         "above its minimum (network queue)") : "");
        else
            snprintf(b, sizeof b, " | %s (no mod): %d behind, counted as %d%s", player_name(c).c_str(), c.raw, c.counts,
                     c.held ? ", held: its ping is over 100 ms above its minimum (network queue)" : "");
        line += b;
        // its own loop rate and report age, when the game's net stats are known
        for (int i = 0; i < n_views; ++i)
            if (views[i].steam_id == c.steam_id && views[i].quiet_ms >= 0) {
                snprintf(b, sizeof b, ", loop %d/s, report %.1f s old (fresh %.0f s)", views[i].rate,
                         views[i].quiet_ms / 1000.0, views[i].window_ms / 1000.0);
                line += b;
            }
    }
    for (int i = 0; i < n_views; ++i) {
        const PlayerView& v = views[i];
        if (std::find(listed.begin(), listed.end(), v.steam_id) != listed.end()) continue;
        if (v.state == PlayerView::modded && v.behind <= g_vanilla_target) continue; // its own reports aren't in: quiet
        if (v.state != PlayerView::modded && v.behind <= g_vanilla_target) continue; // within its target
        const char* state = "";
        std::string extra;
        switch (v.state) {
        case PlayerView::counted: state = "counted"; break;
        case PlayerView::joining:
            state = "not counted yet: joining";
            extra = ", " + std::to_string((v.grace_left_ms + 999) / 1000) + " s of its 15 s grace left";
            break;
        case PlayerView::stale: state = "not counted: its report is too old"; break;
        case PlayerView::no_report: state = "not counted: no net stats from this connection yet"; break;
        case PlayerView::not_counted: state = "not counted (host_pacing_for_vanilla=0)"; break;
        case PlayerView::modded: state = "has the mod, no recent report of its own"; break;
        }
        snprintf(b, sizeof b, " | player %d (%s): %d behind in its game's net stats, %s%s", v.peer,
                 v.state == PlayerView::modded ? "mod" : "no mod", v.behind, state, extra.c_str());
        line += b;
        if (v.quiet_ms >= 0) {
            snprintf(b, sizeof b, ", loop %d/s, report %.1f s old (fresh %.0f s)", v.rate, v.quiet_ms / 1000.0,
                     v.window_ms / 1000.0);
            line += b;
        }
    }
    swlog("%s", line.c_str());
}

double ms_since(int64_t t0)
{
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    return double(now.QuadPart - t0) * 1000.0 / double(g_freq.QuadPart);
}

void step(DWORD now)
{
    g_last_step_any.store(now ? now : 1, std::memory_order_relaxed);
    if (g_is_host && *g_is_host == 0) {
        g_period = kGameTickMs;
        return;
    }
    // Addon scripts may change these for a while (addon_api.cpp, overrideHostPacing); the settings are the base.
    const AddonPacing ap = addon_pacing();
    g_vanilla = ap.include_vanilla_players;
    g_max_ms = ap.max_tick_ms;
    g_catchup_max_ms = ap.max_catchup_tick_ms;
    // Player by player (1.14.1): the modded players' own reports, and the players without the mod that host_watch counts.
    // A player that can't play now is held: it counts as just at the target (neither slower nor faster), and only
    // the others decide. `raw` (its limit is learned from it) is the largest report of a player not held.
    int peers = 0, behind = -1, raw = -1;
    bool held_any = false;
    int vanilla_counted = 0;   // players without the mod that count now
    bool vanilla_over = false; // one of them over its target (not held)
    bool vanilla_sinking_deep = false; // a counted one losing ground past the deep catch-up threshold: straight to max_tick_ms
    int vanilla_frames = 0;    // the lowest logic loop rate a counted one reported lately under kVanillaIdleLoops, 0 = none
    uint64_t frames_id = 0, raw_id = 0; // whose those are (the player the world is held for, g_holding)
    bool cap_held = false;              // this step's ease-back stopped at the learnt limit
    g_frames_held = false;              // ... or at a vanilla player's logic loop
    g_considered.clear();
    PlayerView views[kMaxPlayers];
    const int n_views = host_player_views(kReportMaxAgeMs, views, kMaxPlayers);
    auto view_of = [&](uint64_t id) -> const PlayerView* {
        for (int i = 0; i < n_views; ++i)
            if (views[i].steam_id == id) return &views[i];
        return nullptr;
    };
    auto net_queued = [&](uint64_t id) { return net_player_over_ms(id) > kNetQueuedMs; };
    PeerBacklog reports[kMaxPlayers];
    const int n_reports = dup_peer_backlogs(kReportMaxAgeMs, reports, kMaxPlayers);
    for (int i = 0; i < n_reports; ++i) {
        const uint64_t id = reports[i].steam_id;
        const int b = reports[i].backlog;
        peers++;
        ReportSeen& s = g_report_seen[id];
        if (!s.first) s.first = now ? now : 1;
        if (s.last != b || !s.changed) s.last = b, s.changed = now ? now : 1;
        s.seen = now ? now : 1;
        const PlayerView* v = view_of(id);
        const bool frozen = b > g_target && now - s.changed > kFrozenReportMs && !(v && v->game_running);
        const bool queued = b > g_target && net_queued(id);
        const char* held = frozen ? "frozen" : queued ? "network queue" : nullptr;
        if (held) {
            held_any = true;
            behind = std::max(behind, g_target);
        } else {
            behind = std::max(behind, b);
            if (b > raw) raw = b, raw_id = id;
        }
        g_considered.push_back({id, int16_t(v ? v->peer : -1), true, b, held ? g_target : b, held});
    }
    for (auto it = g_report_seen.begin(); it != g_report_seen.end();)
        it = now - it->second.seen > 10000 ? g_report_seen.erase(it) : std::next(it);
    int queue = net_send_queue_playing_ms(); // ms, -1 nobody playing
    if (queue > g_queue_limit_ms && peers > 0) behind = std::max(behind, int(queue / g_period));
    if (g_vanilla) {
        // Players without the mod (host_pacing_for_vanilla): the game's own net stats, about once a second and
        // without a playout buffer, so a coarser, later signal. Scaled onto the modded target: at
        // pacing_vanilla_target_ticks a vanilla player counts as just at pacing_target_ticks, so the period grows
        // only slowly with it and eases back on the usual rules.
        for (int i = 0; i < n_views; ++i) {
            const PlayerView& v = views[i];
            if (v.state != PlayerView::counted || v.behind < 0) continue;
            peers++;
            vanilla_counted++;
            // Capped under the deep catch-up threshold (60): a vanilla player never pushes past max_tick_ms.
            const int scaled = std::min(60, vanilla_scaled(v.behind, g_target, g_vanilla_target, true));
            const char* held = scaled > g_target && net_queued(v.steam_id) ? "network queue" : nullptr;
            if (held) {
                held_any = true;
                behind = std::max(behind, g_target);
            } else {
                behind = std::max(behind, scaled);
                vanilla_over |= scaled > g_target;
                if (v.sinking && v.reported > 60) vanilla_sinking_deep = true; // not when held for its network queue
                if (v.rate > 0 && v.rate < kVanillaIdleLoops && v.quiet_ms >= 0 && v.quiet_ms <= v.window_ms &&
                    (!vanilla_frames || v.rate < vanilla_frames))
                    vanilla_frames = v.rate, frames_id = v.steam_id;
                if (v.reported > raw) raw = v.reported, raw_id = v.steam_id;
            }
            g_considered.push_back({v.steam_id, v.peer, false, v.behind, held ? g_target : scaled, held});
        }
    }
    // Only held players behind: the period holds and nothing is learnt; a limit learnt before (a slow client's) is
    // kept, not forgotten.
    const bool hold = held_any && behind <= g_target;
    if (hold) {
        g_anchor_at = 0;
        g_cap_pending = 0;
    } else {
        learn_capacity(now, peers > 0 ? raw : -1, raw_id);
    }
    g_last_backlog = behind;
    g_last_queue = queue;
    g_worst_queue = std::max(g_worst_queue, queue);
    // Caught up: since when the slowest client has been within the target (0 = not now).
    if (peers == 0 || behind < 0 || behind > g_target) g_quiet_since = 0;
    else if (!g_quiet_since) {
        g_quiet_since = now ? now : 1;
        g_quiet_period = g_period;
    }
    // The upload shows a too-short period only once its queue builds up: while anything sits in it, nothing counts
    // as room to spare.
    if (queue > g_queue_limit_ms / 4) g_quiet_period = g_period;
    // Where a client last started falling behind: the fast ease-back stops above it, so a slow client's limit is
    // approached at the old 0.05 ms a step (a short stall starts at 16 ms, so it never stands in the way there).
    const bool behind_now = peers > 0 && behind > g_target;
    if (behind_now || g_period <= kGameTickMs + 0.05) g_drained = false;
    if (behind_now && !g_was_behind) {
        g_floor_period = g_period;
        g_floor_at = now ? now : 1;
        g_floor_vanilla = vanilla_over;
    }
    g_was_behind = behind_now;
    if (!vanilla_counted) g_floor_vanilla = false; // the player it was for has gone
    // Still near its limit (logic loops not well over the tick rate): the bound below stays for kVanillaFloorKeepMs more.
    if (g_floor_vanilla && g_floor_at && vanilla_frames > 0 && vanilla_frames < kVanillaFreeRoom * 1000.0 / g_period)
        g_floor_at = now ? now : 1;
    if (g_cap_period > 0 && peers > 0 && behind >= 0 && behind <= 1) {
        if (!g_cap_quiet) {
            g_cap_quiet = now ? now : 1;
        } else if (now - g_cap_quiet >= kCapProbeMs) {
            g_cap_quiet = now ? now : 1;
            g_cap_period *= 0.97;
            g_floor_period = std::min(g_floor_period, g_cap_period);
            if (g_cap_period <= kGameTickMs + kFloorMarginMs) g_cap_period = 0, g_cap_at = 0;
        }
    } else {
        g_cap_quiet = 0;
    }
    if (g_floor_at && now - g_floor_at > (g_floor_vanilla ? kVanillaFloorKeepMs : kFloorKeepMs))
        g_floor_at = 0, g_floor_vanilla = false;
    if (peers == 0 || behind < 0) {
        g_period = std::max(kGameTickMs, g_period - 0.1); // nobody reporting: back to the game's pace
    } else if (behind > g_target) {
        double ceiling = (behind > 60) ? g_catchup_max_ms : g_max_ms;
        if (g_period > ceiling) {
            g_period = std::max(ceiling, g_period - 0.1);
        } else {
            g_period = std::min(ceiling, g_period + std::min(0.5, 0.04 + 0.002 * (behind - g_target)));
            if (vanilla_sinking_deep) g_period = std::max(g_period, std::min(ceiling, g_max_ms));
            // Its limit is known: there at once, with room to drain, instead of growing 0.16 ms a step from wherever.
            if (g_cap_period > 0)
                g_period = std::max(g_period, std::min(ceiling, g_cap_period * (raw > 60 ? kCapDrainDeep : kCapDrainNear)));
        }
    } else if (behind <= g_target / 2) {
        double step = 0.05;
        const double proven = g_quiet_since ? g_quiet_period - g_period : 0;
        if (proven > kProvenMs) step = std::min(kQuietMaxStep, 0.05 * (1.0 + (proven - kProvenMs) * 4.0));
        if (g_drained && g_period > g_drained_to) step = kQuietMaxStep; // learn_drained
        if (g_floor_at && step > 0.05) step = std::max(0.05, std::min(step, g_period - (g_floor_period + kFloorMarginMs)));
        double eased = std::max(kGameTickMs, g_period - step);
        if (g_cap_period > 0 && eased < g_cap_period) eased = std::min(g_period, g_cap_period), cap_held = true;
        // A player without the mod fell behind: no faster than its logic loop allows (kVanillaFrameRoom).
        if (g_floor_at && g_floor_vanilla && vanilla_frames > 0) {
            const double frames_allow = 1000.0 * kVanillaFrameRoom / vanilla_frames;
            if (eased < frames_allow) eased = std::min(g_period, frames_allow), g_frames_held = true;
        }
        g_period = eased;
    }
    // The player the world is held for now (the slow-player kick blames this one, slow_kick.h): slowing or holding,
    // the one counted furthest behind (not the upload's queue: nobody); easing, the one whose logic loop or learnt
    // limit stopped it; else nobody.
    uint64_t holder = 0;
    if (peers > 0 && behind > g_target / 2) {
        int most = -1;
        for (const auto& c : g_considered)
            if (!c.held && c.counts > most) most = c.counts, holder = c.steam_id;
        if (most <= g_target / 2) holder = 0;
    } else if (g_frames_held) {
        holder = frames_id;
    } else if (cap_held) {
        for (const auto& c : g_considered)
            if (c.steam_id == g_cap_id) holder = g_cap_id;
    }
    g_holding.store(holder, std::memory_order_relaxed);
    g_worst_backlog = std::max(g_worst_backlog, behind);
    // Per second while pacing is (or was just) active: the period and the backlog it reacts to.
    static DWORD s_last_second = 0;
    static double s_prev_period = kGameTickMs;
    if (now - s_last_second >= 1000 && (g_period > kGameTickMs + 0.05 || s_prev_period > kGameTickMs + 0.05)) {
        swlog("host pacing 1s: tick period %.2f ms (%.1f ticks/s), slowest client %d ticks behind, %d reporting; send queue %d ms",
              g_period, 1000.0 / g_period, behind, peers, queue);
        s_last_second = now;
        s_prev_period = g_period;
    }
    g_period_sum += g_period;
    g_period_n++;
    if (now - g_last_log >= 5000) {
        log_pacing_5s(behind, hold, views, n_views);
        double avg = g_period_sum / g_period_n;
        if (avg > kGameTickMs + 0.05)
            swlog("host pacing 5s: tick period %.1f ms avg (%.0f ticks/s, game's own 16.0 = 62.5/s), now %.1f; slowest "
                  "client %d ticks behind (worst %d), %d client(s) reporting; send queue %d ms (worst %d); its limit %s",
                  avg, 1000.0 / avg, g_period, g_last_backlog, g_worst_backlog, peers, g_last_queue, g_worst_queue,
                  g_cap_period > 0 ? (std::to_string(int(1000.0 / g_cap_period + 0.5)) + " ticks/s").c_str() : "not measured");
        if (g_wait_ticks && g_ticks && g_last_log && now > g_last_log)
            swlog("host pacing 5s: average time spent waiting for clients per tick %.2f ms (%llu of %llu ticks waited, "
                  "%.0f%% of real time)",
                  g_wait_ms / double(g_ticks), static_cast<unsigned long long>(g_wait_ticks),
                  static_cast<unsigned long long>(g_ticks), 100.0 * g_wait_ms / double(now - g_last_log));
        g_wait_ms = 0;
        g_wait_ticks = g_ticks = 0;
        g_last_log = now;
        g_period_sum = 0;
        g_period_n = 0;
        g_worst_backlog = 0;
        g_worst_queue = 0;
    }
}

// Waits until the tick period has passed since `start`. False if there was nothing to wait for.
bool wait_period(int64_t start)
{
    if (g_period <= kGameTickMs + 0.05) return false; // the game's own 16 ms wait
    if (!g_timer) {
        g_timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        if (!g_timer) g_timer = CreateWaitableTimerW(nullptr, FALSE, nullptr);
        if (!g_timer) return false;
    }
    double left = g_period - ms_since(start);
    if (left <= 0.2) return false; // the tick itself took that long already
    LARGE_INTEGER due, t0;
    due.QuadPart = -static_cast<LONGLONG>(left * 10000.0); // relative, 100 ns units
    QueryPerformanceCounter(&t0);
    if (SetWaitableTimerEx(g_timer, &due, 0, nullptr, nullptr, nullptr, 0)) WaitForSingleObject(g_timer, 100);
    const double waited = ms_since(t0.QuadPart);
    g_wait_ms += waited;
    g_wait_total_ms += waited;
    g_wait_ticks++;
    return true;
}

void on_begin(void*)
{
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    g_loop_start = now.QuadPart;
    g_update_tid = GetCurrentThreadId();
    g_waited = false;
}

// The wait's zone, once: the channel's idle slot (its last zone) becomes "Waiting for client" and one more zone, the new
// last, is the idle time again ("Idle", from the set-up call). The channel keeps its own name. Update thread, at a
// frame end (the old idle zone isn't being timed then). False: the channel isn't laid out as expected.
bool add_wait_zone(void* profiler)
{
    const auto* p = static_cast<const uint8_t*>(profiler);
    const auto* channels = *reinterpret_cast<const uint8_t* const*>(p + kProfChannels);
    if (!channels || *reinterpret_cast<const uint32_t*>(p + kProfChannelCount) == 0) return false;
    const int zones = *reinterpret_cast<const int*>(channels + kChanZoneCount);
    const char* text = *reinterpret_cast<const char* const*>(channels + kChanName);
    const uint32_t len = *reinterpret_cast<const uint32_t*>(channels + kChanNameLen);
    if (zones < 2 || zones > 1024 || !text || len == 0 || len > 64) return false;
    char channel_name[65];
    memcpy(channel_name, text, len); // copied first: the set-up call rewrites that very string
    channel_name[len] = 0;
    const unsigned idle = unsigned(zones - 1);
    const GameString keep{channel_name, len, len + 1};
    g_zone_add(profiler, 0, idle + 1, &keep);
    static const char kWait[] = "Waiting for client";
    const GameString wait{kWait, uint32_t(sizeof kWait - 1), uint32_t(sizeof kWait)};
    g_zone_name(profiler, 0, idle, &wait);
    g_wait_zone = idle;
    swlog("host pacing: profiler zone %u \"Waiting for client\" added to channel \"%s\" (idle is zone %u now)", idle,
          channel_name, idle + 1);
    return true;
}

void __fastcall frame_end_detour(void* profiler, unsigned channel)
{
    // only while this PC is actually slowed for a client: a client never is, so it never gets the zone
    if (channel == 0 && GetCurrentThreadId() == g_update_tid && g_period > kGameTickMs + 0.05) {
        if (!g_zone_tried) {
            g_zone_tried = true;
            bool ok = false;
            __try {
                ok = add_wait_zone(profiler);
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                ok = false;
            }
            if (!ok) swlog("host pacing: the profiler's update channel isn't laid out as expected; the wait shows as idle");
        }
        if (g_wait_zone) {
            g_zone_begin(profiler, 0, g_wait_zone);
            g_waited = wait_period(g_loop_start);
            g_zone_end(profiler, 0, g_wait_zone);
        }
    }
    g_orig_frame_end(profiler, channel);
}

// One host tick: counted, a step every 250 ms, and the wait until the period has passed since `start`.
void pace_tick(int64_t start)
{
    DWORD now = GetTickCount();
    g_ticks++;
    g_ticks_total++;
    if (now - g_last_step >= kStepMs) {
        g_last_step = now;
        step(now);
    }
    if (!g_waited) wait_period(start); // no profiler frame this iteration (or no hook): wait here as before
    g_waited = false;
}

constexpr uintptr_t kHostTick = 0x140865be0; // host: one tick (joins, players' requests, simulate, sends); 4 args
constexpr DWORD kDriverSwitchMs = 2000;
using U = uint64_t;
using HostTick_t = void(__fastcall*)(U, U, U, U, U, U, U, U);
HostTick_t g_orig_host_tick = nullptr;
std::atomic<DWORD> g_idle_at{0}, g_map_at{0}; // last on_idle / host_map_pacing_period_ms (GetTickCount; 0 = never)
// Host ticks since the last on_idle / host_map_pacing_period_ms. The host's ticks take over only after this many as
// well as kDriverSwitchMs: one host tick over 2 s long (a big spawn, a save) left the update loop's last event 2 s old
// although it runs on, and the log claimed the main loop ran the world for one tick.
constexpr uint32_t kDriverSwitchTicks = 30;
std::atomic<uint32_t> g_ticks_without_idle{0};
DWORD g_host_ticks_since = 0;
bool recent(DWORD at, DWORD now) { return at && int32_t(now - at) < int32_t(kDriverSwitchMs); }

void on_idle(int64_t start, void*)
{
    const DWORD now = GetTickCount();
    g_idle_at.store(now ? now : 1, std::memory_order_relaxed);
    g_ticks_without_idle.store(0, std::memory_order_relaxed);
    pace_tick(start);
}

void __fastcall host_tick_detour(U a1, U a2, U a3, U a4, U a5, U a6, U a7, U a8)
{
    LARGE_INTEGER t0;
    QueryPerformanceCounter(&t0);
    g_orig_host_tick(a1, a2, a3, a4, a5, a6, a7, a8);
    const DWORD now = GetTickCount();
    if (!g_host_ticks_since) g_host_ticks_since = now ? now : 1;
    const uint32_t quiet_ticks = g_ticks_without_idle.fetch_add(1, std::memory_order_relaxed) + 1;
    const bool others = recent(g_idle_at.load(std::memory_order_relaxed), now) ||
                        recent(g_map_at.load(std::memory_order_relaxed), now);
    if (others || recent(g_host_ticks_since, now) || (!g_tick_driven && quiet_ticks < kDriverSwitchTicks)) {
        if (g_tick_driven && others) {
            g_tick_driven = false;
            g_driver = "the update loop";
            swlog("host pacing: the game's update loop runs the world again; pacing follows it");
        }
        return;
    }
    if (!g_tick_driven) {
        g_tick_driven = true;
        g_driver = "the host's own ticks";
        swlog("host pacing: the world runs on the game's main loop (its update loop sends no events): pacing follows the "
              "host's own ticks");
    }
    pace_tick(t0.QuadPart);
}

bool install()
{
    const wchar_t* ini = settings_ini();
    g_on = GetPrivateProfileIntW(L"net", L"host_pacing", 1, ini) != 0; // on by default (header)
    g_target = std::clamp(int(GetPrivateProfileIntW(L"net", L"pacing_target_ticks", 2, ini)), 2, 200);
    g_max_ms = std::clamp(int(GetPrivateProfileIntW(L"net", L"max_tick_ms", 33, ini)), 17, 50);
    g_catchup_max_ms = std::clamp(int(GetPrivateProfileIntW(L"net", L"catchup_max_tick_ms", 40, ini)), int(g_max_ms), 50);
    g_queue_limit_ms = std::max(50, int(GetPrivateProfileIntW(L"net", L"pacing_queue_ms", 250, ini)));
    g_vanilla = GetPrivateProfileIntW(L"net", L"host_pacing_for_vanilla", 0, ini) != 0; // off by default
    g_learn_joins = GetPrivateProfileIntW(L"net", L"pacing_learn_old", 0, ini) != 0;
    g_vanilla_target = std::clamp(int(GetPrivateProfileIntW(L"net", L"pacing_vanilla_target_ticks", 5, ini)), 5, 200);
    // the base for addon scripts' changes (addon_api.cpp); off = they get "unavailable"
    addon_set_pacing_base(g_on, g_vanilla, int(g_max_ms), int(g_catchup_max_ms));
    if (!g_on) {
        swlog("host pacing: off in settings.ini");
        return true;
    }
    QueryPerformanceFrequency(&g_freq);
    if (game_build_matches()) g_is_host = game_ptr<const volatile uint8_t*>(kIsHost);
    const bool loop = swml()->on_loop(swml_self(), &on_begin, nullptr, &on_idle, nullptr);
    // The host's own tick: pacing's driver while the game's main loop runs the world (host_tick_detour).
    const bool host_tick = hook_game_wrap(kHostTick, reinterpret_cast<void*>(&host_tick_detour),
                                          reinterpret_cast<void**>(&g_orig_host_tick));
    if (!loop && !host_tick) {
        swlog("host pacing: unavailable (the core didn't recognise the game loop, and the host's tick isn't known)");
        addon_set_pacing_base(false, g_vanilla, int(g_max_ms), int(g_catchup_max_ms));
        return false;
    }
    if (!loop) swlog("host pacing: the core didn't recognise the game's update loop; pacing follows the host's own ticks");
    if (!host_tick)
        swlog("host pacing: the host's tick isn't known on this build: if the game's main loop runs the world (no update "
              "loop events), pacing can't act");
    // The profiler zone is optional (a dedicated server has no counterpart of these): all four, or none.
    g_zone_add = reinterpret_cast<ZoneAdd_t>(game_live_if_mapped(kZoneAdd));
    g_zone_name = reinterpret_cast<ZoneAdd_t>(game_live_if_mapped(kZoneName));
    g_zone_begin = reinterpret_cast<Zone_t>(game_live_if_mapped(kZoneBegin));
    g_zone_end = reinterpret_cast<Zone_t>(game_live_if_mapped(kZoneEnd));
    if (!game_build_matches())
        swlog("host pacing: unknown game build; the wait shows as idle in the F1 profiler");
    else if (!g_zone_add || !g_zone_name || !g_zone_begin || !g_zone_end || !game_live_if_mapped(kFrameEnd))
        swlog("host pacing: the game's profiler isn't mapped on this build; the wait shows as idle in the F1 profiler");
    else if (!hook_game(kFrameEnd, reinterpret_cast<void*>(&frame_end_detour), reinterpret_cast<void**>(&g_orig_frame_end)))
        swlog("host pacing: profiler frame hook failed; the wait shows as idle in the F1 profiler");
    swlog("host pacing: on (when hosting, slows to the slowest modded client: keep it within %d ticks, or a playing "
          "player's send queue under %d ms; at most %d ms per tick = %.0f ticks/s, catchup ceiling %d ms = %.0f ticks/s)",
          g_target, g_queue_limit_ms, int(g_max_ms), 1000.0 / g_max_ms, int(g_catchup_max_ms), 1000.0 / g_catchup_max_ms);
    if (g_vanilla)
        swlog("host pacing: players without this mod count too (host_pacing_for_vanilla=1: from the game's own net "
              "stats: up to %d ticks behind the world may speed up, at %d it holds, from %d it slows)", g_vanilla_target,
              g_vanilla_target + 1, g_vanilla_target + 2);
    return true;
}

HookRegistrar reg{{"host pacing", false, &install}};

} // namespace

bool host_pacing_state(double& period_ms, int& target_ticks)
{
    if (!g_on) return false;
    period_ms = g_period;
    target_ticks = g_target;
    return true;
}

double host_pacing_waited_ms() { return g_wait_total_ms; }

uint64_t host_pacing_holding_player() { return g_on ? g_holding.load(std::memory_order_relaxed) : 0; }

int host_pacing_quiet_ms()
{
    if (!g_on) return -1;
    const DWORD at = g_last_step_any.load(std::memory_order_relaxed);
    return at ? std::max(0, int(GetTickCount() - at)) : INT_MAX;
}

// Called only while the native main loop owns simulation and the update worker
// is stopped. Refresh backlog feedback there too; on_idle is not running then.
double host_map_pacing_period_ms()
{
    if (!g_on) return kGameTickMs;
    DWORD now = GetTickCount();
    g_map_at.store(now ? now : 1, std::memory_order_relaxed); // the host tick hook leaves pacing to this meanwhile
    g_ticks_without_idle.store(0, std::memory_order_relaxed);
    g_map_mode = true;
    if (now - g_last_step >= kStepMs) { g_last_step = now; step(now); }
    g_map_mode = false;
    return g_period;
}
