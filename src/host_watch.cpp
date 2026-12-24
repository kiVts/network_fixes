
//
// Slow-player kick ([net] kick_slow_players_tps, 0 = off): with host pacing on, the world runs at the pace of the
// slowest modded client. A server host can set a floor: when the world has run slower than kick_slow_players_tps
// ticks/s for kick_slow_players_seconds because of one player, that player is kicked (the game's own kick, as ?kick;
// the game never kicks an admin). Only the player pacing waits for counts: the one whose own reports keep it behind
// (average backlog at least pacing_target_ticks over the whole window). Everyone else only follows the slowed world
// and reports nothing behind, so they are never kicked for it. One kick at a time: after one, the window starts over
// and pacing eases back first; a player that is then the new bottleneck below the floor is judged on its own window.
// With host_pacing_for_vanilla=1 the players without the mod that pacing counts are judged too, their backlog scaled
// as pacing scales it (add_vanilla_reports).

#include "game.h"
#include "hooks.h"
#include "log.h"
#include "net_shared.h"
#include "sdk.h"
#include "slow_kick.h"

#include <windows.h>
#include <algorithm>
#include <atomic>
#include <climits>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <map>
#include <string>
#include <vector>

void host_guard_message(uintptr_t game, uintptr_t session, uintptr_t message); // host_guard.cpp

namespace {

constexpr uintptr_t kRequests = 0x140851630; // host: one client message's requests (game, ?, session, message, ?)
constexpr uintptr_t kKick = 0x14023edd0;     // host: kick(session, peer id), what ?kick and server.kickPlayer call
constexpr uint32_t kSessionRing = 0x1c0, kSessionRingCap = 0x1c8, kSessionRingFirst = 0x1cc, kSessionRingCount = 0x1d0,
                   kSessionHostTick = 0x33c;
constexpr uint32_t kPlayerId = 0x80, kPlayerLoopRate = 0xa4, kPlayerBacklog = 0xa8, kPlayerReportAge = 0xb4,
                   kPlayerPing = 0xb8, kPlayerAdmin = 0xa2, kPlayerSteamId = 0x140;
uint32_t g_ring = kSessionRing, g_ring_cap = kSessionRingCap, g_ring_first = kSessionRingFirst, g_ring_count = kSessionRingCount,
         g_host_tick = kSessionHostTick;
uint32_t g_id = kPlayerId, g_loop_rate = kPlayerLoopRate, g_backlog = kPlayerBacklog, g_report_age = kPlayerReportAge,
         g_ping = kPlayerPing, g_admin = kPlayerAdmin, g_steam_id = kPlayerSteamId;

// The running build's offsets of all of them; false (part off) when one isn't known.
bool resolve_fields()
{
    g_ring = uint32_t(game_field("session", kSessionRing));
    g_ring_cap = uint32_t(game_field("session", kSessionRingCap));
    g_ring_first = uint32_t(game_field("session", kSessionRingFirst));
    g_ring_count = uint32_t(game_field("session", kSessionRingCount));
    g_host_tick = uint32_t(game_field("session", kSessionHostTick));
    g_id = uint32_t(game_field("player", kPlayerId));
    g_loop_rate = uint32_t(game_field("player", kPlayerLoopRate));
    g_backlog = uint32_t(game_field("player", kPlayerBacklog));
    g_report_age = uint32_t(game_field("player", kPlayerReportAge));
    g_ping = uint32_t(game_field("player", kPlayerPing));
    g_admin = uint32_t(game_field("player", kPlayerAdmin));
    g_steam_id = uint32_t(game_field("player", kPlayerSteamId));
    return g_ring && g_ring_cap && g_ring_first && g_ring_count && g_host_tick && g_id && g_loop_rate && g_backlog && g_report_age &&
           g_ping && g_admin && g_steam_id;
}
constexpr DWORD kEveryMs = 5000, kQuietEveryMs = 60000;
constexpr int kBehindTicks = 125; // 2 s
constexpr int kQuietTicks = 15;   // a modded client's playout buffer keeps up to ~9 queued on purpose

using U = uint64_t;
using Requests_t = void(__fastcall*)(U, U, U, U, U);
Requests_t g_orig = nullptr;

// Other players in the session (map_catchup.cpp's host batching): the player ring's count (the host's own record is one
// of them) as of the last client message this host handled; messages from players arrive every few ticks, so none for
// 3 s means nobody else is playing (single player, or everyone left).
std::atomic<int> g_players{0};
std::atomic<DWORD> g_players_at{0};
bool g_watching = false;

// Update thread only.
struct Seen {
    int backlog = 0, worst = 0;
    bool behind = false;
    DWORD first_behind = 0;
};
std::map<int, Seen> g_seen;
DWORD g_last_log = 0, g_last_quiet = 0, g_prev_at = 0;
int g_prev_tick = 0;

template <typename T> T at(const uint8_t* p, uint32_t off) { return *reinterpret_cast<const T*>(p + off); }

void watch(const uint8_t* session)
{
    DWORD now = GetTickCount();
    if (now - g_last_log < kEveryMs) return;
    uint32_t count = at<uint32_t>(session, g_ring_count), cap = at<uint32_t>(session, g_ring_cap);
    const uint8_t* const* ring = at<const uint8_t* const*>(session, g_ring);
    if (!ring || !cap || count > 64) return;
    // Over the real time since the last look: requests arrive only when a client sends, so it can be well over 5 s.
    int tick = at<int>(session, g_host_tick);
    double ticks_per_s = g_prev_tick && now > g_prev_at ? (tick - g_prev_tick) * 1000.0 / (now - g_prev_at) : 62.5;
    g_last_log = g_prev_at = now;
    g_prev_tick = tick;
    std::string line;
    bool anyone_behind = false;
    for (uint32_t i = 0; i < count; i++) {
        const uint8_t* p = ring[(at<uint32_t>(session, g_ring_first) + i) % cap];
        if (!p) continue;
        int id = at<int16_t>(p, g_id), backlog = at<int>(p, g_backlog), age = at<int>(p, g_report_age);
        int rate = at<int>(p, g_loop_rate), ping = at<int>(p, g_ping);
        if (age <= 0 && backlog == 0 && rate == 0) continue; // no report (the host's own record)
        Seen& s = g_seen[id];
        int growth = backlog - s.backlog;
        s.backlog = backlog;
        s.worst = std::max(s.worst, backlog);
        bool behind = backlog > kBehindTicks;
        if (behind && !s.behind) {
            s.first_behind = now;
            swlog("player %d fell behind: %d host ticks queued (%.1f s), its update loop %d/s, ping %d ms", id, backlog,
                  backlog / 62.5, rate, ping);
        } else if (!behind && s.behind) {
            swlog("player %d caught up after %.0f s (worst %d ticks)", id, (now - s.first_behind) / 1000.0, s.worst);
            s.worst = 0;
        }
        s.behind = behind;
        anyone_behind |= backlog > kQuietTicks;
        char b[200];
        snprintf(b, sizeof b, "  player %d: %d ticks behind (%.1f s, %+d in 5 s), loop %d/s, report %d ticks old, ping %d ms", id,
                 backlog, backlog / 62.5, growth, rate, age, ping);
        line += b;
    }
    if (line.empty()) return;
    static DWORD s_idle_logged = 0;
    const int quiet = host_pacing_quiet_ms();
    if (anyone_behind && quiet > 3000 && now - s_idle_logged >= 60000) {
        s_idle_logged = now;
        if (quiet == INT_MAX)
            swlog("host pacing: hasn't run once although players are behind (no update loop events and no host tick seen)");
        else
            swlog("host pacing: hasn't run for %.0f s although players are behind (no update loop events and no host tick "
                  "seen)", quiet / 1000.0);
    }
    if (!anyone_behind && now - g_last_quiet < kQuietEveryMs) return;
    g_last_quiet = now;
    swlog("players 5s: host %.1f ticks/s |%s", ticks_per_s, line.c_str());
}

// --- slow-player kick (update thread) ---
using Kick_t = void(__fastcall*)(U session, int peer_id);
Kick_t g_kick = nullptr;
double g_kick_tps = 0;      // 0: off (the settings; addon scripts can change it, addon_api.cpp)
DWORD g_kick_window_ms = 30000;
uint64_t g_kick_revision = 0; // addon_kick_policy(): a new policy starts a fresh window
constexpr DWORD kKickSampleMs = 1000, kKickReportAgeMs = 2000;
constexpr uint64_t kKickGraceMs = 5000;
constexpr int kMaxReports = 64;
std::deque<slow_kick::Sample> g_kick_samples;
DWORD g_kick_sampled = 0;
U g_kick_session = 0;
struct PendingKick {
    AddonPendingKick info;
    const uint8_t* player = nullptr;
    DWORD sampled_at = 0;
    int tick = 0;
    int not_holding = 0; // samples in a row in which pacing held the world for someone else (or nobody)
} g_pending_kick;
// A pending kick is canceled once the world has been held for someone else (or nobody) this many samples in a row: a
// single sample in between is one player's report flicking by a tick (1.14.1 canceled on any one sample under target).
constexpr int kKickCancelSamples = 2;
bool g_kick_warned_off = false;
DWORD g_kick_host_bound_logged = 0;
int g_kick_vanilla_target = 5; // pacing_vanilla_target_ticks, as pacing.cpp reads it
// Players without the mod that host pacing counts (host_pacing_for_vanilla), added to a kick sample. Their backlog is
// scaled as pacing scales it, so at pacing_vanilla_target_ticks one counts as just at pacing_target_ticks: a vanilla
// player is judged by the same rule as a modded one. Defined with the vanilla scan below.
void add_vanilla_reports(std::vector<slow_kick::Report>& reports, int target, DWORD max_age_ms);

const uint8_t* player_by_steam_id(const uint8_t* session, uint64_t steam_id)
{
    uint32_t count = at<uint32_t>(session, g_ring_count), cap = at<uint32_t>(session, g_ring_cap);
    const uint8_t* const* ring = at<const uint8_t* const*>(session, g_ring);
    if (!ring || !cap || count > 64) return nullptr;
    for (uint32_t i = 0; i < count; i++) {
        const uint8_t* p = ring[(at<uint32_t>(session, g_ring_first) + i) % cap];
        if (p && at<uint64_t>(p, g_steam_id) == steam_id) return p;
    }
    return nullptr;
}

// The players in the game now (peer ids), for addon scripts' deferSlowPlayerKick.
void publish_players(const uint8_t* session)
{
    int ids[64];
    int n = 0;
    uint32_t count = at<uint32_t>(session, g_ring_count), cap = at<uint32_t>(session, g_ring_cap);
    const uint8_t* const* ring = at<const uint8_t* const*>(session, g_ring);
    if (ring && cap && count <= 64)
        for (uint32_t i = 0; i < count; i++) {
            const uint8_t* p = ring[(at<uint32_t>(session, g_ring_first) + i) % cap];
            if (p) ids[n++] = at<int16_t>(p, g_id);
        }
    addon_kick_players(ids, n);
}

void cancel_pending_kick()
{
    if (!g_pending_kick.player) return;
    swlog("slow-player kick: canceled pending kick for player %d", g_pending_kick.info.peer_id);
    g_pending_kick = {};
    addon_publish_pending_kick({});
}

// Check the selected player using the sample the kick rule already collects.
bool process_pending_kick(U session, const slow_kick::Sample& sample, int target)
{
    if (!g_pending_kick.player) return false;
    const auto& info = g_pending_kick.info;
    (void)target;
    const auto* player = player_by_steam_id(reinterpret_cast<const uint8_t*>(session), info.steam_id);
    // Still the one pacing holds the world for (slow_kick.h), allowing one sample in between.
    g_pending_kick.not_holding = sample.holding == info.steam_id ? 0 : g_pending_kick.not_holding + 1;
    const bool still_holding = g_pending_kick.not_holding < kKickCancelSamples;
    const double world_tps = (double(sample.tick) - g_pending_kick.tick) * 1000.0 / (sample.at_ms - g_pending_kick.sampled_at);
    if (!player || player != g_pending_kick.player || at<int16_t>(player, g_id) != info.peer_id ||
        at<uint8_t>(player, g_admin) || !sample.paced || !still_holding || world_tps >= info.minimum_world_tps ||
        sample.tick < g_pending_kick.tick) {
        cancel_pending_kick();
        return false;
    }

    if (GetTickCount64() < info.kick_at_ms) {
        g_pending_kick.sampled_at = sample.at_ms;
        g_pending_kick.tick = sample.tick;
        return true;
    }

    const auto pending = info;
    g_pending_kick = {};
    if (!addon_take_pending_kick(pending)) return true;

    swlog("slow-player kick: player %d (Steam %llu) kept the world at %.1f ticks/s (under %.1f) for %.0f s, %.1f ticks "
          "behind on average: kicked", pending.peer_id, static_cast<unsigned long long>(pending.steam_id),
          pending.world_tps, pending.minimum_world_tps, double(pending.observation_seconds), pending.ticks_behind);
    addon_kick_decision("kicked", pending.peer_id, pending.world_tps, pending.ticks_behind);
    g_kick(session, pending.peer_id);
    return true;
}

void kick_slow(U session_address)
{
    const auto* session = reinterpret_cast<const uint8_t*>(session_address);
    DWORD now = GetTickCount();
    if (session_address != g_kick_session) {
        g_kick_session = session_address;
        cancel_pending_kick();
        g_kick_samples.clear();
    }
    if (now - g_kick_sampled < kKickSampleMs) return;
    g_kick_sampled = now;
    publish_players(session);
    const AddonKick policy = addon_kick_policy();
    if (policy.revision != g_kick_revision) {
        g_kick_revision = policy.revision;
        cancel_pending_kick();
        g_kick_samples.clear();
    }
    if (policy.mode == 0) {
        cancel_pending_kick();
        g_kick_samples.clear();
        return;
    }
    const double kick_tps = policy.minimum_world_tps;
    const DWORD window_ms = 1000u * DWORD(policy.observation_seconds);
    double period = 0;
    int target = 0;
    if (!host_pacing_state(period, target)) {
        if (!g_kick_warned_off) swlog("slow-player kick: host pacing is off, so no player slows the world; nothing to do");
        g_kick_warned_off = true;
        cancel_pending_kick();
        g_kick_samples.clear();
        return;
    }
    slow_kick::Sample s{now, at<int>(session, g_host_tick), period > 16.05, {}, host_pacing_waited_ms(),
                        host_pacing_holding_player()};
    PeerBacklog reports[kMaxReports];
    const int n = dup_peer_backlogs(kKickReportAgeMs, reports, kMaxReports);
    for (int i = 0; i < n; ++i) s.reports.push_back({reports[i].steam_id, reports[i].backlog});
    add_vanilla_reports(s.reports, target, kKickReportAgeMs);
    // A player an addon script holds (deferSlowPlayerKick) isn't judged: its reports stay out, so once the hold ends
    // it needs a whole window of its own again. It still counts for host pacing.
    for (auto it = s.reports.begin(); it != s.reports.end();) {
        const uint8_t* p = player_by_steam_id(session, it->steam_id);
        it = p && addon_kick_held(at<int16_t>(p, g_id)) ? s.reports.erase(it) : std::next(it);
    }
    if (process_pending_kick(session_address, s, target)) return;
    g_kick_samples.push_back(std::move(s));
    while (g_kick_samples.size() > 2 && now - g_kick_samples[1].at_ms >= window_ms) g_kick_samples.pop_front();
    // slow_kick.h: the player pacing waits for, if the world ran under the floor for the whole window because of it
    const slow_kick::Verdict v = slow_kick::decide(g_kick_samples, window_ms, kick_tps, target);
    if (v.host_bound && now - g_kick_host_bound_logged >= 60000) {
        g_kick_host_bound_logged = now;
        swlog("slow-player kick: the world ran at %.1f ticks/s (under %.1f), but %.1f ticks/s without waiting for players: "
              "the host itself is the limit, nobody kicked", v.world_tps, kick_tps, v.unpaced_tps);
    }
    if (!v.steam_id) return; // nobody to blame (or the window isn't full yet)
    const uint64_t worst = v.steam_id;
    const double tps = v.world_tps, worst_avg = v.average_behind;
    const uint8_t* player = player_by_steam_id(session, worst);
    const auto& sample = g_kick_samples.back();
    const auto sampled_at = sample.at_ms;
    const auto sampled_tick = sample.tick;
    g_kick_samples.clear();
    if (!player) return;
    const int id = at<int16_t>(player, g_id);
    if (at<uint8_t>(player, g_admin)) {
        swlog("slow-player kick: player %d (Steam %llu) kept the world at %.1f ticks/s for %.0f s, %.1f ticks behind on "
              "average, but is an admin: not kicked", id, static_cast<unsigned long long>(worst), tps, window_ms / 1000.0,
              worst_avg);
        addon_kick_decision("admin_not_kicked", id, tps, worst_avg);
        return;
    }
    if (policy.mode == 1) {
        swlog("slow-player kick (observe, set by an addon script): player %d (Steam %llu) kept the world at %.1f ticks/s "
              "(under %.1f) for %.0f s, %.1f ticks behind on average: would be kicked", id,
              static_cast<unsigned long long>(worst), tps, kick_tps, window_ms / 1000.0, worst_avg);
        addon_kick_decision("observed", id, tps, worst_avg);
        return;
    }
    g_pending_kick = {{worst, GetTickCount64() + kKickGraceMs, policy.revision, id, tps, kick_tps,
                       worst_avg, policy.observation_seconds}, player, sampled_at, sampled_tick};
    addon_publish_pending_kick(g_pending_kick.info);
    swlog("slow-player kick: player %d pending for %.0f s (%.1f ticks/s, host pacing held the world for it in %.0f%% of "
          "the last %.0f s, %.1f ticks behind on average)", id, kKickGraceMs / 1000.0, tps, 100.0 * v.holding_share,
          window_ms / 1000.0, worst_avg);
}

constexpr DWORD kVanillaScanMs = 250, kVanillaStaleMs = 3000, kVanillaStaleMaxMs = 40000, kVanillaGraceMs = 15000;
constexpr DWORD kVanillaGoneMs = 1500; // no acks from its connection this long: its game is gone (net_peer_silent_ms)
constexpr int kVanillaSinkTicks = 30;
DWORD vanilla_interval_ms(int rate) { return rate > 0 ? DWORD(60000 / std::min(rate, 1000)) : kVanillaStaleMs; }
DWORD vanilla_stale_ms(int rate)
{
    if (rate <= 0) return kVanillaStaleMaxMs;
    return std::clamp<DWORD>(2 * vanilla_interval_ms(rate) + 1000, kVanillaStaleMs, kVanillaStaleMaxMs);
}
int vanilla_backlog_now(int backlog, int rate, DWORD quiet_ms)
{
    const DWORD due = vanilla_interval_ms(rate) * 3 / 2 + 1000;
    if (quiet_ms <= due) return backlog;
    return backlog + int((quiet_ms - due) / 16);
}
bool g_vanilla_on = false;       // host_pacing_for_vanilla (the scan's own tests)
bool g_vanilla_possible = false; // host_pacing: an addon script can turn the vanilla scan on (overrideHostPacing)
bool vanilla_counted() { return g_vanilla_possible && addon_pacing().include_vanilla_players; }
struct Vanilla {
    bool silent_logged = false;      // "not counted while silent" logged for this record
    const uint8_t* record = nullptr; // the connection it was seen on (a rejoin is a new record)
    int16_t peer = -1;
    DWORD since = 0;       // this connection first seen: reports noted before it belong to someone else
    DWORD seen = 0, fresh_since = 0; // fresh_since: 0 = stale now
    bool counted = false;            // past the joining grace: late reports count as behind
    DWORD report_at = 0;             // when the last report of this connection arrived
    int report_backlog = -1;         // its backlog then
    bool sinking = false;            // a report showed more queued than the one before (by kVanillaSinkTicks)
};
std::map<uint64_t, Vanilla> g_vanilla;
bool g_vanilla_scanning = false; // vanilla_counted() at the last request
DWORD g_vanilla_scanned = 0;
int g_vanilla_worst = -1, g_vanilla_players = 0;
std::vector<std::pair<uint64_t, int>> g_vanilla_counted; // the last scan's counted players: Steam ID, ticks behind
// Every player's own net stats as its game sends them (modded players too): when the last two arrived with a different
// backlog, its game loop is playing (host pacing: a modded player whose own report stands still isn't frozen then).
struct GameReports {
    DWORD noted = 0;          // the net stats time this was last updated for
    int last = -1, prev = -1; // the record's backlog after the last two net stats
};
std::map<uint64_t, GameReports> g_game_reports;
std::vector<PlayerView> g_views; // the last scan, for host pacing's "pacing 5s" line and per-player holds

constexpr uint32_t kMsgSender = 0x10, kMsgRequests = 0x18, kMsgRequestCap = 0x20, kMsgRequestFirst = 0x24,
                   kMsgRequestCount = 0x28, kRequestType = 0x8, kNetStats = 0x34;
std::map<int16_t, DWORD> g_net_stats_at; // peer id -> when its last net stats arrived

// Before the game handles the message (it is alive and about to be walked by the same reads).
void note_net_stats(const uint8_t* message)
{
    const uint8_t* const* requests = at<const uint8_t* const*>(message, kMsgRequests);
    const uint32_t cap = at<uint32_t>(message, kMsgRequestCap), first = at<uint32_t>(message, kMsgRequestFirst),
                   count = at<uint32_t>(message, kMsgRequestCount);
    if (!requests || !cap || count > cap || count > 4096) return;
    for (uint32_t i = 0; i < count; i++) {
        const uint8_t* r = requests[uint32_t(first + i) % cap];
        if (!r || at<uint32_t>(r, kRequestType) != kNetStats) continue;
        const DWORD now = GetTickCount();
        g_net_stats_at[at<int16_t>(message, kMsgSender)] = now ? now : 1;
        return;
    }
}

void scan_vanilla(const uint8_t* session)
{
    DWORD now = GetTickCount();
    if (now - g_vanilla_scanned < kVanillaScanMs) return;
    g_vanilla_scanned = now;
    uint32_t count = at<uint32_t>(session, g_ring_count), cap = at<uint32_t>(session, g_ring_cap);
    const uint8_t* const* ring = at<const uint8_t* const*>(session, g_ring);
    if (!ring || !cap || count > 64) return;
    uint64_t modded[kMaxReports];
    const int n_modded = dup_modded_steam_ids(modded, kMaxReports);
    const bool counting = vanilla_counted();
    int worst = -1, players = 0;
    g_vanilla_counted.clear();
    g_views.clear();
    for (uint32_t i = 0; i < count; i++) {
        const uint8_t* p = ring[(at<uint32_t>(session, g_ring_first) + i) % cap];
        if (!p) continue;
        const int16_t id = at<int16_t>(p, g_id);
        const uint64_t steam_id = at<uint64_t>(p, g_steam_id);
        int backlog = at<int>(p, g_backlog), age = at<int>(p, g_report_age), rate = at<int>(p, g_loop_rate);
        if (id == 0 || !steam_id) continue; // the host's own record
        bool is_modded = false;
        for (int k = 0; k < n_modded && !is_modded; ++k) is_modded = modded[k] == steam_id;
        const bool has_values = !(age <= 0 && backlog == 0 && rate == 0);
        const auto r = g_net_stats_at.find(id);
        // Its game's own net stats (any player): did its backlog move between the last two? (the record holds the
        // values of the last one; a scan after a new one shifts them)
        GameReports& gr = g_game_reports[steam_id];
        if (r != g_net_stats_at.end() && r->second != gr.noted && has_values) {
            gr.noted = r->second;
            gr.prev = gr.last;
            gr.last = backlog;
        }
        PlayerView view{steam_id, id, PlayerView::modded, has_values ? backlog : -1, rate, -1,
                        int(vanilla_stale_ms(rate)), 0, false};
        view.reported = has_values ? backlog : -1;
        if (r != g_net_stats_at.end()) {
            view.quiet_ms = int(now - r->second);
            // due: one and a half of its own intervals plus a second (as vanilla_backlog_now): a game that stopped is
            // seen soon, at its own pace
            const int due = int(vanilla_interval_ms(rate) * 3 / 2 + 1000);
            view.game_running = has_values && rate >= 1 && view.quiet_ms <= due && gr.prev >= 0 && gr.prev != gr.last;
        }
        if (is_modded) {
            g_views.push_back(view);
            continue;
        }
        if (!counting) {
            view.state = PlayerView::not_counted;
            g_views.push_back(view);
            continue;
        }
        Vanilla& v = g_vanilla[steam_id];
        if (v.record != p || v.peer != id) {
            v = {}; // a new connection: joining rules
            v.record = p;
            v.peer = id;
            v.since = now ? now : 1;
        }
        v.seen = now ? now : 1;
        if (!has_values) {
            // no report on this record yet (joining): a record never goes back to this once it has reported
            v.counted = false;
            v.fresh_since = 0;
            view.state = PlayerView::no_report;
            g_views.push_back(view);
            continue;
        }
        if (backlog < 0 || backlog > 100000) continue;
        const bool reported = r != g_net_stats_at.end() && int32_t(r->second - v.since) >= 0;
        const DWORD quiet = reported ? now - r->second : kVanillaStaleMaxMs + 1;
        if (reported && r->second != v.report_at) { // a new report on this connection
            if (v.report_backlog >= 0 && backlog > v.report_backlog + kVanillaSinkTicks) v.sinking = true;
            else if (v.report_backlog >= 0 && backlog <= v.report_backlog) v.sinking = false;
            v.report_at = r->second;
            v.report_backlog = backlog;
        }
        view.sinking = v.sinking;
        if (!reported) view.quiet_ms = -1;
        if (v.counted) {
            if (const int silent = net_peer_silent_ms(steam_id); silent >= int(kVanillaGoneMs)) {
                if (!v.silent_logged) {
                    v.silent_logged = true;
                    swlog("pacing: player %d (no mod): its connection hasn't acked for %d ms (game closed?): not counted while silent",
                          int(id), silent);
                }
                view.state = PlayerView::stale;
                g_views.push_back(view);
                continue;
            }
            if (quiet > kVanillaStaleMaxMs) {
                // no report at all for 40 s: joining rules again
                v.counted = false;
                v.fresh_since = 0;
                view.state = PlayerView::stale;
                g_views.push_back(view);
                continue;
            }
            const int now_behind = std::min(100000, vanilla_backlog_now(backlog, rate, quiet));
            players++;
            worst = std::max(worst, now_behind);
            g_vanilla_counted.emplace_back(steam_id, now_behind);
            view.state = PlayerView::counted;
            view.behind = now_behind;
            g_views.push_back(view);
            continue;
        }
        const bool fresh = reported && quiet <= vanilla_stale_ms(rate);
        // Joining and its report is late: a client whose reports slow down is one whose catch-up calls got slower (they
        // come every 60 calls), so the grace runs on instead of starting over; only 40 s without any report ends it.
        const bool late_joiner = reported && v.fresh_since && quiet <= kVanillaStaleMaxMs;
        if (!fresh && !late_joiner) {
            v.fresh_since = 0;
            view.state = reported ? PlayerView::stale : PlayerView::no_report;
            g_views.push_back(view);
            continue;
        }
        if (!v.fresh_since) v.fresh_since = now ? now : 1;
        if (now - v.fresh_since < kVanillaGraceMs && !v.sinking) {
            view.state = PlayerView::joining;
            view.grace_left_ms = int(kVanillaGraceMs - (now - v.fresh_since));
            g_views.push_back(view);
            continue;
        }
        v.counted = true;
        players++;
        const int now_behind = std::min(100000, vanilla_backlog_now(backlog, rate, quiet));
        worst = std::max(worst, now_behind);
        g_vanilla_counted.emplace_back(steam_id, now_behind);
        view.behind = now_behind;
        view.state = PlayerView::counted;
        g_views.push_back(view);
    }
    for (auto it = g_vanilla.begin(); it != g_vanilla.end();)
        it = now - it->second.seen > 60000 ? g_vanilla.erase(it) : std::next(it);
    for (auto it = g_net_stats_at.begin(); it != g_net_stats_at.end();)
        it = now - it->second > 60000 ? g_net_stats_at.erase(it) : std::next(it);
    for (auto it = g_game_reports.begin(); it != g_game_reports.end();)
        it = it->second.noted && now - it->second.noted > 60000 ? g_game_reports.erase(it) : std::next(it);
    if (g_game_reports.size() > 256) g_game_reports.clear(); // players that never sent net stats, over a long session
    g_vanilla_worst = worst;
    g_vanilla_players = players;
}

void add_vanilla_reports(std::vector<slow_kick::Report>& reports, int target, DWORD max_age_ms)
{
    if (!vanilla_counted() || !g_vanilla_scanned || GetTickCount() - g_vanilla_scanned > max_age_ms) return;
    for (const auto& [steam_id, behind] : g_vanilla_counted) {
        // rounded down: at pacing_target_ticks only once it is at pacing_vanilla_target_ticks, as the rule reads
        const int scaled = vanilla_scaled(behind, std::max(1, target), g_kick_vanilla_target, false);
        reports.push_back({steam_id, std::min(scaled, 100000)});
    }
}

void __fastcall requests_detour(U game, U a2, U session, U message, U a5)
{
    const bool vanilla = vanilla_counted();
    if (vanilla != g_vanilla_scanning) {
        // switched on (or off) by a script: what was seen before is stale (its report times would read as overdue)
        g_vanilla_scanning = vanilla;
        g_vanilla.clear();
        g_net_stats_at.clear();
        g_vanilla_counted.clear();
        g_vanilla_scanned = 0;
    }
    // With host pacing on, every player's own net stats are followed (modded players too: whether their game loop is
    // still playing, and the "pacing 5s" line); players without the mod count only with vanilla on (scan_vanilla).
    const bool scanning = g_vanilla_possible;
    if (message && scanning) note_net_stats(reinterpret_cast<const uint8_t*>(message));
    host_guard_message(game, session, message); // refused requests become type 0 before the game walks them
    g_orig(game, a2, session, message, a5);
    if (!session) return;
    {
        const uint32_t count = at<uint32_t>(reinterpret_cast<const uint8_t*>(session), g_ring_count);
        g_players.store(count <= 64 ? int(count) : 0, std::memory_order_relaxed);
        g_players_at.store(GetTickCount() | 1, std::memory_order_relaxed);
    }
    if (scanning) scan_vanilla(reinterpret_cast<const uint8_t*>(session));
    watch(reinterpret_cast<const uint8_t*>(session));
    conn_rows_scan(reinterpret_cast<const void*>(session));
    if (g_kick) kick_slow(session);
}

bool install()
{
    if (!resolve_fields()) {
        swlog("host watch: off (the player records' layout isn't known on this build); host guard's request rules are off "
              "with it");
        return false;
    }
    bool ok = hook_game(kRequests, reinterpret_cast<void*>(&requests_detour), reinterpret_cast<void**>(&g_orig));
    g_watching = ok;
    swlog("host watch: %s (\"players 5s:\" lines: how far behind each player is, from the game's own net stats)",
          ok ? "on" : "FAILED");
    // host_guard.cpp's request rules run only from this detour
    if (!ok) swlog("host guard: request rules off (they run from host watch's request hook, which failed)");
    const wchar_t* ini = settings_ini();
    g_vanilla_on = GetPrivateProfileIntW(L"net", L"host_pacing", 1, ini) != 0 &&
                   GetPrivateProfileIntW(L"net", L"host_pacing_for_vanilla", 0, ini) != 0;
    g_kick_vanilla_target = std::clamp(int(GetPrivateProfileIntW(L"net", L"pacing_vanilla_target_ticks", 5, ini)), 5, 200);
    g_kick_tps = std::clamp(int(GetPrivateProfileIntW(L"net", L"kick_slow_players_tps", 0, ini)), 0, 62);
    g_kick_window_ms = 1000u * DWORD(std::clamp(int(GetPrivateProfileIntW(L"net", L"kick_slow_players_seconds", 30, ini)), 10, 600));
    g_vanilla_possible = GetPrivateProfileIntW(L"net", L"host_pacing", 1, ini) != 0;
    // Resolved even with the kick off: an addon script may turn it on (or to observe) for a while (addon_api.cpp).
    if (ok) g_kick = reinterpret_cast<Kick_t>(game_live(kKick));
    if (ok && g_kick_tps > 0) {
        if (!g_kick)
            swlog("slow-player kick: the game's kick isn't known on this build; off");
        else
            swlog("slow-player kick: on (a player that keeps the world under %.0f ticks/s for %.0f s is kicked; admins never)",
                  g_kick_tps, g_kick_window_ms / 1000.0);
    }
    addon_set_kick_base(g_kick && g_vanilla_possible, g_kick_tps > 0 ? 2 : 0, g_kick_tps > 0 ? g_kick_tps : 30.0,
                        int(g_kick_window_ms / 1000));
    return ok;
}

} // namespace

int host_other_players()
{
    if (!g_watching) return -1;
    const DWORD at = g_players_at.load(std::memory_order_relaxed);
    if (!at || GetTickCount() - at > 3000) return 0;
    return std::max(0, g_players.load(std::memory_order_relaxed) - 1);
}

int vanilla_max_backlog(DWORD max_age_ms, int& players)
{
    if (!g_vanilla_scanned || GetTickCount() - g_vanilla_scanned > max_age_ms) {
        players = 0;
        return -1;
    }
    players = g_vanilla_players;
    return g_vanilla_worst;
}

int host_player_views(DWORD max_age_ms, PlayerView* out, int max)
{
    if (!g_vanilla_scanned || GetTickCount() - g_vanilla_scanned > max_age_ms) return 0;
    int n = 0;
    for (const auto& v : g_views) {
        if (n >= max) break;
        out[n++] = v;
    }
    return n;
}

namespace {

HookRegistrar reg{{"host watch (player backlog)", /*needs_known_build=*/true, &install}};

} // namespace
