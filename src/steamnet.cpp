
#include "hooks.h"
#include "pose_first.h"
#include "catchup_pace.h"
#include "log.h"
#include "net_shared.h"
#include "sdk.h"
#include "steam_host.h"

#include "libdeflate.h"

#include <windows.h>
#include <algorithm>
#include <chrono>
#include <climits>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <atomic>
#include <mutex>
#include <string>
#include <vector>

namespace {

// --- Steamworks bits we need (values from steamnetworkingtypes.h) -------------------------
constexpr int kResultOK = 1;
constexpr int kResultLimitExceeded = 25;
constexpr int kSendReliable = 8;
constexpr int kFastWorldChannel = 12; // fast_world.cpp
constexpr int kStateConnected = 3;

constexpr int kCfgSendBufferSize = 9;
constexpr int kCfgSendRateMin = 10;
constexpr int kCfgSendRateMax = 11;
constexpr int kCfgNagleTime = 12;
constexpr int kCfgMtuPacketSize = 32; // MTU_PacketSize: largest UDP payload Steam sends (default 1300)
constexpr int kCfgRecvBufferSize = 47;
constexpr int kCfgRecvBufferMessages = 48;
constexpr int kCfgRecvMaxMessageSize = 49;
constexpr int kScopeGlobal = 1;
// Direct connections (steamnetworkingtypes.h). ICE_Enable: -1 default, 0 off, 1 relay, 2 private, 4 public, all.
constexpr int kCfgIceEnable = 104;
constexpr int kCfgIcePenalty = 105;
constexpr int kCfgSdrPenalty = 106;
constexpr int32_t kIceEnableAll = 0x7fffffff;
// Steam's own P2P / ICE log (LogLevel_P2PRendezvous) through SetDebugOutputFunction: 5 = Msg, 6 = Verbose.
constexpr int kCfgLogP2P = 17;
constexpr int kCfgStunList = 103; // P2P_STUN_ServerList (string, comma-separated host:port)
constexpr int kDbgMsg = 5, kDbgWarning = 4;
constexpr size_t kInfoSize = 696, kInfoAddr = 148, kInfoPort = 164, kInfoPopRelay = 172, kInfoFlags = 440;
constexpr int kFlagRelayed = 16;

using SetGlobalInt32_t = bool(__cdecl*)(void* utils, int value_id, int32_t value);
using GetConfigValue_t = int(__cdecl*)(void* utils, int value_id, int scope, intptr_t scope_obj, int* out_type,
                                       void* result, size_t* result_size);

struct RealTimeStatus {
    int state, ping;
    float quality_local, quality_remote, out_packets, out_bytes, in_packets, in_bytes;
    int send_rate, pending_unreliable, pending_reliable, sent_unacked_reliable;
    long long queue_time_usec;
    uint32_t reserved[16];
};
using GetSessionInfo_t = int(__fastcall*)(void* self, const void* identity, void* info, RealTimeStatus* status);
constexpr size_t kMsgTimeReceived = 0xa0;

// --- settings (settings.ini, [net]) ---------------------------------------------------
int g_send_buffer_kb = 0;
int g_recv_buffer_kb = 0;
bool g_rate_control = true;
int g_fixed_rate_kb = 0; // only used with rate_control=0
double g_start_rate = 256 * 1024.0, g_min_rate = 32 * 1024.0, g_max_rate = 8192 * 1024.0;
int g_pace_ms = 40; // 0 = no tick priority
// A joiner's backlog of tick updates after its world: this many times the live rate (catchup_pace.h; 0 = as the game
// sends them, all at once), up to kCatchupBurst at once.
double g_catchup_multiple = 3;
constexpr double kCatchupBurst = 6;
double now_ms_precise()
{
    static const double f = [] {
        LARGE_INTEGER q;
        QueryPerformanceFrequency(&q);
        return double(q.QuadPart);
    }();
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return double(t.QuadPart) * 1000.0 / f;
}
int g_nagle_us = 0; // -1 = Steam default (5000)
int g_mtu = 1200;
bool g_direct = false;  // allow ICE (direct UDP) for every peer, not only Steam friends / the Steam client's default
int g_sdr_penalty = 10; // ms added to the relay's ping when Steam picks a route: direct wins unless it's > 10 ms worse
int g_ice_log = 1;      // Steam's rendezvous / ICE messages into network_fixes.log ("steam:" lines): 0 off, 1 normal, 2 verbose (route choice)
char g_stun[512] = ""; // [net] stun_servers; "" = keep Steam's own
bool g_redundancy = true;
bool g_fast_world = true; // [net] fast_world
bool g_mod_download_join = true; // [net] mod_download_join (mod_cache.cpp's net_mod_files_queued)
bool g_log_channels = true; // [mp] channels
constexpr int64_t kPaceMinBytes = 32 * 1024;
// The share of a full upload holds Steam's rate under the controller's (steamnet rate control, controller thread);
// hold_bulk (the game's network thread) then lets less bulk wait in Steam.
std::atomic<bool> g_share_binding{false};

void* g_msgs = nullptr;
void* g_utils = nullptr;
void* g_vtable[16];
Send_t g_orig_send = nullptr;
Receive_t g_orig_recv = nullptr;
GetSessionInfo_t g_get_info = nullptr;
SetGlobalInt32_t g_set_int = nullptr;

// --- peers ----------------------------------------------------------------------------
// SteamNetworkingIdentity is 136 bytes; compared on type + size + SteamID or IPv6/port (first 32 bytes), never logged.
constexpr size_t kIdentitySize = 136;
constexpr int kMaxPeers = 64;
constexpr int kTicksPerWindow = 5;
constexpr int kBwWindows = 6;      // max filter over the last 6 busy windows

struct Peer {
    uint8_t id[kIdentitySize];
    bool used = false;
    uint64_t added = 0;  // bytes Steam accepted since the last tick (guarded by g_mutex)
    uint32_t held = 0;   // bulk sends held back by pacing since the last tick (guarded by g_mutex)
    uint32_t held_window = 0; // controller thread: held sends since the last status line
    // controller-thread state
    bool live = false, have_last = false, ticked = false; // ticked: tick() has read its state at least once
    int64_t last_outstanding = 0;
    int64_t last_queued = 0, last_unacked = 0;
    double win_delivered = 0, win_dt = 0;
    double win_busy_delivered = 0, win_busy_dt = 0;
    int win_ticks = 0, win_busy_ticks = 0;
    bool warm = true; // the next busy window is this peer's first after an idle one
    double bw[kBwWindows] = {};
    int bw_next = 0;
    double d_last = 0;
    bool in_transfer = false;
    double xfer_bytes = 0, xfer_time = 0;
    bool win_stalled = false, last_tick_busy = false;
    uint32_t skipped_stalled = 0, skipped_drain = 0; // since the last status line
    RealTimeStatus st{};
    // The upload all peers share: this peer's Steam ping at the end of each window, over the last minute. Its minimum
    // is the path's own round trip; a ping well above it means the data waits in a queue on the way.
    int ping_hist[60] = {};
    // The minimum kept while the host's upload is busy: it only goes down then, and follows the last minute's only
    // while nobody downloads. A queue that stood for a minute (model: 2.4 s) otherwise became every player's "minimum",
    // nobody looked delayed and the cap never came down. 0 = none yet.
    int floor_hold = 0;
    int ping_n = 0, ping_next = 0;
    // This window: sends held back by tick priority, and the most Steam had queued at a tick. With neither, the peer
    // only had tick updates to send: what it got is what it had, not what its path carries.
    uint32_t win_held = 0;
    int64_t win_max_queued = 0;
    int under_share = 0; // windows in a row this peer got well under its share (once can be others' data draining)
    // Join slots (send_detour / tick): this peer's world download (a channel-0 blob of kWorldBlob or more) holds a
    // slot, from its first piece until all of it is sent and Steam's queue is nearly empty.
    bool world_active = false, world_waiting = false, world_sent_all = false;
    // Loading: from the first piece of its world until all of it is through. A loading player's ping says nothing
    // anyone feels (it isn't playing yet), so the cap protects only the players already in the game.
    bool world_loading = false;
    bool world_done = false;     // a world went through since it connected: it is in the game
    catchup_pace::Bucket catchup; // its tick updates after the world, at join_catchup_ticks x the live rate
    uint64_t catchup_paced = 0;   // sends held by that since its world
    double world_tokens = 0;     // join metering: bytes it may send now (negative: a big piece's debt)
    bool world_bucket = false;   // world_tokens set up (a full bucket on the first metered piece)
    int64_t world_refill_qpc = 0;
    ULONGLONG world_all_at = 0;   // tick(): when all of its world was first seen sent
    uint64_t world_added_after = 0; // tick(): bytes Steam took for it since then (they queue behind the world)
    ULONGLONG world_piece_at = 0; // send thread: its last world piece sent
    bool world_skip_logged = false;
    int64_t world_queued_since = 0; // world bytes handed to Steam since tick() last read Steam's queue (send thread)
    ULONGLONG live_since = 0;    // GetTickCount64 when it connected (tick)
    double world_sent = 0;
    ULONGLONG world_trickle_at = 0;
    // Fast world (fast_world.cpp): it said it takes its world on channel 12 since it connected (fast_cap), and its
    // world goes that way (fast_world, decided at piece 0). The piece the game keeps retrying, packed once.
    bool fast_cap = false, fast_world = false;
    // A joiner's own data after its world (the game's tick updates queued behind it, then vehicles and addon data) goes
    // through its join meter: the last time one was held (the world isn't through while its catch-up still waits).
    ULONGLONG catchup_held_at = 0;
    // Its Steam connection (HSteamNetConnection; 0 = not known): per-connection settings go to it. Steam blanks m_conn on
    // the messages it hands out, but the session's description reads "#<connection id> ...", and the id is the handle
    // (GameNetworkingSockets: m_hConnectionSelf = m_unConnectionIDLocal); each one is checked through
    // ISteamNetworkingSockets::GetConnectionInfo (the same identity) before it is used. A session's connection can be
    // replaced (a broken session restarts): a new id is found and checked again.
    uint32_t conn = 0;
    bool conn_failed_logged = false;
    double own_rate = 0;        // the send rate set on its own connection (0: it follows Steam's global rate)
    bool loading_now = false;   // tick(): loading (its world or the catch-up after it)
    bool share_busy = false;    // tick(): a player in the game with a download waiting (it takes a share of the upload)
    bool win_own = false;       // held to its own rate under the global one in this window: not a measure of its path
    bool win_own_changed = false; // its own rate changed in this window: Steam's out_bytes lags it (no wire factor from it)
    bool join_busy = false;     // tick(): loading, with its data waiting (in Steam's queue or held in the game's)
    ULONGLONG inbound_at = 0; // g_mutex
    // In its mod download (mod_cache.cpp saw the game queue it mod files; g_mutex): joining until its world starts, however
    // long the files take (with 20 MB of mods that was 36 s: past the 30 s "just connected" rule it counted as a player in
    // the game, and its windows as a stalled peer's).
    bool mod_phase = false;
    ULONGLONG mod_phase_at = 0;
    std::vector<uint8_t> fw_raw, fw_packed;
    uint64_t fw_raw_bytes = 0, fw_wire_bytes = 0;
    ULONGLONG fw_started = 0;
    // Client: when it first sent to this peer (its connection), and its last fast-world announcement; the first channel-15
    // message it sent there, logged once.
    ULONGLONG fw_announce_first = 0, fw_announce_last = 0;
    bool ch15_logged = false;
    // "net channels 5s" (guarded by g_mutex): accepted sends and received messages per channel, and the gaps between
    // channel-0 arrivals by Steam's receive time (host -> player: one per host tick).
    uint32_t out_n[16] = {}, in_n[16] = {};
    uint64_t out_b[16] = {}, in_b[16] = {};
    int64_t ch0_last = 0, ch0_gap = 0;
    uint32_t ch0_gaps100 = 0;
    // "net gap": channel 0 silent for > kGapMs (game updates from the host / inputs from a player)
    bool gap_logged = false;   // the current silence was already reported while it lasted
    int64_t gap_ended_ms = 0;  // a reported (or long) silence just ended: its length, for the controller to log
    ULONGLONG gap_last_log = 0;
    uint32_t gaps_suppressed = 0;
};
constexpr int64_t kGapMs = 500;
std::mutex g_mutex;
Peer g_peers[kMaxPeers];

Peer* find_peer_locked(const void* identity)
{
    Peer* slot = nullptr;
    for (Peer& p : g_peers) {
        if (p.used && memcmp(p.id, identity, 32) == 0) return &p;
        if (!p.used && !slot) slot = &p;
    }
    if (!slot) {
        for (Peer& p : g_peers) {
            if (p.ticked && !p.live) { // reuse a closed session's slot (not a new one the controller hasn't looked at yet)
                slot = &p;
                break;
            }
        }
    }
    if (!slot) return nullptr;
    *slot = Peer{};
    memcpy(slot->id, identity, kIdentitySize);
    slot->used = true;
    return slot;
}

// --- latency breakdown ("latency 5s") ----------------------------------------------------
// Where a round trip goes, besides the wire. Steam's ping is the wire RTT (plus Steam's own processing); on top of it
// a message waits in Steam's receive queue until the game's network thread polls (recv wait: Steam's receive time
// m_usecTimeReceived -> the game takes it, same clock via GetLocalTimestamp), and on the sending side it waits for
// the game's next send of that kind (ch0 send gap: time between the game's tick sends) and in Steam's send queue
// (queue_time_usec). Host and client on one PC: ping ~0, so whatever the in-game ping shows beyond that is these.
using GetTimestamp_t = int64_t(__cdecl*)(void* utils);
GetTimestamp_t g_now_usec = nullptr;
struct LatStat {
    uint64_t n = 0;
    double sum = 0, max = 0;
    uint32_t hist[64] = {}; // 0.5 ms buckets, last = 31.5+ ms
    void add(double ms)
    {
        n++;
        sum += ms;
        max = std::max(max, ms);
        hist[std::min(63, static_cast<int>(ms * 2.0))]++;
    }
    double pct(double q) const
    {
        uint64_t want = static_cast<uint64_t>(q * double(n)), seen = 0;
        for (int i = 0; i < 64; i++)
            if ((seen += hist[i]) > want) return (i + 1) * 0.5;
        return 32;
    }
};
std::mutex g_lat_mutex;
LatStat g_wait_ch0, g_wait_other, g_poll_gap, g_send_gap;
int64_t g_last_poll = 0, g_last_ch0_send = 0;

void lat_on_received(int channel, void** out, int n)
{
    if (!g_now_usec || n <= 0 || !out) return;
    int64_t now = g_now_usec(g_utils);
    std::lock_guard lock(g_lat_mutex);
    for (int i = 0; i < n; i++) {
        if (!out[i]) continue;
        int64_t got = *reinterpret_cast<const int64_t*>(static_cast<const uint8_t*>(out[i]) + kMsgTimeReceived);
        double ms = double(now - got) / 1000.0;
        if (ms < 0 || ms > 10000) continue;
        (channel == 0 ? g_wait_ch0 : g_wait_other).add(ms);
    }
}

void lat_on_poll(int channel)
{
    if (!g_now_usec || channel != 0) return;
    int64_t now = g_now_usec(g_utils);
    std::lock_guard lock(g_lat_mutex);
    if (g_last_poll) g_poll_gap.add(double(now - g_last_poll) / 1000.0);
    g_last_poll = now;
}

void lat_on_ch0_send()
{
    if (!g_now_usec) return;
    int64_t now = g_now_usec(g_utils);
    std::lock_guard lock(g_lat_mutex);
    if (g_last_ch0_send && now - g_last_ch0_send > 500) g_send_gap.add(double(now - g_last_ch0_send) / 1000.0); // one tick's sends to several peers count once
    if (now - g_last_ch0_send > 500) g_last_ch0_send = now;
}

std::string lat_line(const char* name, const LatStat& s)
{
    char b[160];
    if (!s.n) snprintf(b, sizeof b, "  %s -", name);
    else snprintf(b, sizeof b, "  %s avg %.1f p50 %.1f p95 %.1f max %.1f ms (%llu)", name, s.sum / s.n, s.pct(0.5), s.pct(0.95), s.max,
                  static_cast<unsigned long long>(s.n));
    return b;
}

// Which route each peer's connection takes: logged when it changes and in every "latency 5s" line.
// (controller thread)
int g_path_flags[kMaxPeers];
bool g_path_known[kMaxPeers];

std::string peer_path(int i, const RealTimeStatus& st)
{
    alignas(8) uint8_t info[1024] = {};
    RealTimeStatus dummy{};
    if (g_get_info(g_msgs, g_peers[i].id, info, &dummy) != kStateConnected) return "?";
    int flags = *reinterpret_cast<const int*>(info + kInfoFlags);
    uint32_t pop = *reinterpret_cast<const uint32_t*>(info + kInfoPopRelay);
    char popname[5] = {char(pop >> 24), char(pop >> 16), char(pop >> 8), char(pop), 0};
    for (char& c : popname)
        if (c && (c < 32 || c > 126)) c = '?';
    // Remote address: only whether it's local/LAN, never the address itself.
    const uint8_t* a = info + kInfoAddr;
    bool v4 = !memcmp(a, "\0\0\0\0\0\0\0\0\0\0\xff\xff", 12);
    const char* where = !v4 ? "remote" : a[12] == 127 ? "this PC" : (a[12] == 10 || (a[12] == 192 && a[13] == 168) || (a[12] == 172 && (a[13] & 0xf0) == 16)) ? "LAN" : "internet";
    char b[200];
    if (flags & kFlagRelayed)
        snprintf(b, sizeof b, "RELAYED via Steam (relay %s)", pop ? popname : "?");
    else
        snprintf(b, sizeof b, "DIRECT (%s)", where);
    if (!g_path_known[i] || ((g_path_flags[i] ^ flags) & kFlagRelayed)) {
        swlog("net path peer%d: %s, ping %d ms, flags 0x%x", i + 1, b, st.ping, flags); // no description: it names the Steam ID
        g_path_known[i] = true;
        g_path_flags[i] = flags;
    }
    return b;
}

void log_latency()
{
    std::string line;
    {
        std::lock_guard lock(g_lat_mutex);
        if (!g_wait_ch0.n && !g_wait_other.n && !g_send_gap.n) return;
        line = lat_line("recv wait ch0", g_wait_ch0) + lat_line("other", g_wait_other) + lat_line("| game poll gap", g_poll_gap) +
               lat_line("| ch0 send gap", g_send_gap);
        g_wait_ch0 = g_wait_other = g_poll_gap = g_send_gap = LatStat{};
    }
    for (int i = 0; i < kMaxPeers; i++) {
        Peer& p = g_peers[i];
        if (!p.used) continue;
        RealTimeStatus st{};
        if (g_get_info(g_msgs, p.id, nullptr, &st) != kStateConnected) continue;
        char b[160];
        snprintf(b, sizeof b, " | peer%d Steam ping %d ms (%s), send queue %.1f ms", i + 1, st.ping, peer_path(i, st).c_str(),
                 double(st.queue_time_usec) / 1000.0);
        line += b;
    }
    swlog("latency 5s:%s", line.c_str());
}

// Game network thread: Steam's receive time of each tick update, for the client playout buffer.
// Also the redundant tick copies: our channel is read when the game polls channel 15 (first in its loop),
// and channel 0 is handed to the game as the merged stream (redundancy.cpp).
std::atomic<uint64_t> g_bulk_in{0}; // bytes received reliably on channels 1..7 (world, vehicles, mod files), for mp_watch's join line
// SteamNetworkingMessage_t::m_nFlags: on a received message only its Reliable bit is set (the 1.15.28 pose stream on
// channel 2 is unreliable and isn't bulk).
constexpr size_t kMsgFlags = 0xc4;

void count_received(int channel, void** out, int n)
{
    if (n > 0 && out && channel >= 1 && channel <= 7) {
        uint64_t b = 0;
        for (int i = 0; i < n; i++)
            if (out[i] && (*reinterpret_cast<const int*>(static_cast<const uint8_t*>(out[i]) + kMsgFlags) & kSendReliable))
                b += uint32_t(*reinterpret_cast<const int*>(static_cast<const uint8_t*>(out[i]) + 0x8));
        g_bulk_in.fetch_add(b, std::memory_order_relaxed);
    }
    // Client: the first piece of a world ({u32 piece 0, u32 total of 256 KB or more}) means the join is past its mod
    // download (the game asks for the world after downloads_complete): the mod cache finishes its join here (mp_watch's
    // "reported loaded" may be off on a build it doesn't know yet).
    if (channel == 0 && n > 0 && out) {
        for (int i = 0; i < n; i++) {
            const uint8_t* m = static_cast<const uint8_t*>(out[i]);
            const uint8_t* d = m ? *reinterpret_cast<const uint8_t* const*>(m) : nullptr;
            if (!d || *reinterpret_cast<const int*>(m + 0x8) <= 8) continue;
            uint32_t piece = 0, total = 0;
            memcpy(&piece, d, 4), memcpy(&total, d + 4, 4);
            if (piece == 0 && total >= 256 * 1024) mod_cache_on_loaded();
            js_received_ch0(d, uint32_t(*reinterpret_cast<const int*>(m + 0x8))); // join status: world pieces
        }
    }
    // Channel 0 is always tracked: the rate controller needs to know which peers still answer (Peer::win_stalled).
    // Channel 15 too: a player's connect message ({0}) starts a join, also one seconds after it left, when this host
    // never saw its old session go down (its "world already through" stayed set: no queue bound, no metering, no slot).
    if (n <= 0 || !out || channel < 0 || channel > 15 || (!g_log_channels && channel != 0 && channel != 15)) return;
    std::lock_guard lock(g_mutex);
    for (int i = 0; i < n; i++) {
        const uint8_t* m = static_cast<const uint8_t*>(out[i]);
        if (!m) continue;
        Peer* p = find_peer_locked(m + 0x10); // SteamNetworkingMessage_t::m_identityPeer
        if (!p) continue;
        if (g_log_channels) {
            p->in_n[channel]++;
            p->in_b[channel] += uint32_t(*reinterpret_cast<const int*>(m + 0x8));
        }
        if (channel == 15) { // SteamNetworkingMessage_t: m_pData +0x0, m_cbSize +0x8
            const uint8_t* data = *reinterpret_cast<const uint8_t* const*>(m);
            if (data && *reinterpret_cast<const int*>(m + 0x8) == 1 && data[0] == 0) {
                p->world_done = p->world_loading = p->world_sent_all = false;
                p->world_active = p->world_waiting = p->world_bucket = false;
                p->world_sent = 0;
                p->world_all_at = p->world_piece_at = 0;
                p->live_since = GetTickCount64();
                p->fast_cap = p->fast_world = false;
                p->fw_raw.clear(), p->fw_packed.clear();
                p->mod_phase = false;
            }
            continue;
        }
        if (channel == 0) {
            int64_t t = *reinterpret_cast<const int64_t*>(m + kMsgTimeReceived);
            if (p->ch0_last && t > p->ch0_last) {
                int64_t gap = t - p->ch0_last;
                p->ch0_gap = std::max(p->ch0_gap, gap);
                if (gap > 100000) p->ch0_gaps100++;
                if (gap / 1000 > kGapMs || p->gap_logged) p->gap_ended_ms = gap / 1000;
            }
            p->ch0_last = t;
        }
    }
}

} // namespace

void net_on_fast_world_cap(const void* identity)
{
    std::lock_guard lock(g_mutex);
    Peer* p = find_peer_locked(identity);
    if (p && !p->fast_cap) {
        p->fast_cap = true;
        swlog("net: a joining player has this mod: its world goes packed on channel 12");
    }
}

void net_mod_files_queued(uint64_t steam_id)
{
    if (!steam_id || !g_mod_download_join) return;
    std::lock_guard lock(g_mutex);
    for (Peer& p : g_peers) {
        int32_t type = 0;
        uint64_t id = 0;
        memcpy(&type, p.id, 4);
        memcpy(&id, p.id + 8, 8);
        if (!p.used || type != 16 || id != steam_id || p.world_loading || p.world_done) continue;
        if (!p.mod_phase) swlog("net: a joining player gets the server's mods: joining until its world starts");
        p.mod_phase = true;
        p.mod_phase_at = GetTickCount64();
    }
}

namespace {

int __fastcall counted_send(void* self, const void* identity, const void* data, uint32_t size, int flags, int channel)
{
    int r = g_orig_send(self, identity, data, size, flags, channel);
    if (r == kResultOK && identity && channel >= 0 && channel < 16) {
        std::lock_guard lock(g_mutex);
        if (Peer* p = find_peer_locked(identity)) {
            p->added += size;
            p->out_n[channel]++, p->out_b[channel] += size;
        }
    }
    return r;
}

int __fastcall counted_recv(void* self, int channel, void** out, int max)
{
    int n = g_orig_recv(self, channel, out, max);
    count_received(channel, out, n);
    return n;
}

int __fastcall recv_detour(void* self, int channel, void** out, int max)
{
    if (channel == 15 && dup_enabled()) dup_poll(self, &counted_recv, &counted_send);
    lat_on_poll(channel);
    int n = channel == 0 && dup_enabled() ? dup_receive_ch0(self, out, max, &fw_recv) : fw_recv(self, channel, out, max);
    lat_on_received(channel, out, n);
    count_received(channel, out, n);
    if (channel == 15) fw_poll(self), mc_poll(self);
    if (channel == 15) n = jc_receive(out, n, max); // join cancel: the server's disconnect notice after Cancel
    if (channel == 0 && out) {
        for (int i = 0; i < n; i++) {
            if (out[i]) playout_on_arrival(*reinterpret_cast<const int64_t*>(static_cast<const uint8_t*>(out[i]) + kMsgTimeReceived));
        }
    }
    return n;
}

int g_join_slots = 0;
constexpr uint32_t kWorldBlob = 256 * 1024;

// Game network thread, g_mutex held. True: hold this world piece (another joiner has the slot).
bool hold_world_locked(Peer* p)
{
    if (!p || p->world_active) return false;
    int active = 0;
    for (const Peer& q : g_peers)
        if (q.used && q.world_active) active++;
    if (active < g_join_slots) {
        p->world_active = true;
        p->world_waiting = false;
        return false;
    }
    p->world_waiting = true;
    const ULONGLONG now = GetTickCount64();
    if (now - p->world_trickle_at >= 3000) {
        p->world_trickle_at = now; // a trickle piece: not a slot
        return false;
    }
    return true;
}

std::atomic<int64_t> g_join_rate_bps{0};
// The joiners' ease (below): the ease it last had to be cut at, and clean windows since. Under 90% of it the ease comes
// back 10% a window, above that 5%, and 10 clean windows forget it: back at 10% it crossed the upload again every few
// seconds (model: one player in the game while 4 joined, its updates up to 217 ms late at each crossing; 178 with this,
// as with one global rate). 2% a window or 30 windows kept the waves 10-25% slower.
double g_ease_cut_at = 1.0;
int g_ease_clean = 0;
double g_join_probe = 0; // no cap known yet: the joiners' room grows from 128 KB/s while the players in the game keep up
// The players in the game steer the joiners directly: the highest ping over its minimum among them (last window, -1
// none). Over 50 ms the joiners' room eases 30% a window, under 25 ms it comes back 10% a window. A new joiner's start
// and a join slot changing hands overshot the room by a second of queue before the cap's 100 ms "full" caught it.
int g_play_over_ms = -1;
std::atomic<int> g_play_over_pub{-1}; // the same, for host pacing (net_play_over_ms)
// Each player's own ping over its minimum (last window), by SteamID64, for host pacing (net_player_over_ms): only the
// player whose updates wait in a network queue is held, not everyone (1.14.0 held all pacing, and dropped the players
// without the mod, whenever any one player in the game was 100 ms over its minimum: on a 12-player server that was
// about a third of the time). Stats thread writes, update thread reads.
struct PlayerOver {
    uint64_t steam_id;
    int over_ms;
};
std::mutex g_player_over_mu;
std::vector<PlayerOver> g_player_over;
ULONGLONG g_player_over_at = 0;
double g_join_ease = 1.0;
double g_playing_wire = 0; // last window: what the players in the game took of the upload (stats thread)
double g_idle_play = 0;    // ... and its idle players (their tick updates): what a cut must always leave room for
int g_lbusy_hist[15] = {}, g_lbusy_next = 0; // loading players with world pieces waiting, per tick

int loading_busy_recent()
{
    int m = 0;
    for (int b : g_lbusy_hist) m = std::max(m, b);
    return m;
}

constexpr int64_t kWorldQueueMax = 256 * 1024;
std::atomic<double> g_applied_rate{256 * 1024.0}; // Steam's per-connection send rate in force (push_rate), for the send thread
bool g_world_queue_bound = true; // = upload_control (set at install): the bound below is part of it

// Game network thread, g_mutex held. True: send this world piece now.
bool meter_world_locked(Peer* p, uint32_t size)
{
    if (!p) return true;
    p->world_loading = true; // this piece is part of its world (piece 0 may still be on its way)
    const int64_t room = g_join_rate_bps.load(std::memory_order_relaxed);
    if (room <= 0) { // not metered: Steam's rate and the controller decide, as for any transfer
        p->world_bucket = false;
        return true;
    }
    // Joiners waiting for a join slot get only a trickle piece now and then: they don't take a share of the room.
    int joiners = 0;
    for (const Peer& q : g_peers)
        if (q.used && q.world_loading && !(q.world_waiting && !q.world_active)) joiners++;
    const int64_t rate = std::max<int64_t>(4 * 1024, room / std::max(1, joiners));
    // Half a second of its own rate, at least 64 KB. Steam's rate is no measure here: it stays high (the share is applied
    // per player in the send path), and half a second of it let each joiner queue ~340 KB on a 420 KB/s upload.
    const int64_t bound = std::max<int64_t>(64 * 1024, rate / 2);
    if (g_world_queue_bound && p->last_queued + p->world_queued_since >= bound) return false;
    // Steam's clock (microseconds), or the performance counter without it.
    int64_t now_us;
    if (g_now_usec) {
        now_us = g_now_usec(g_utils);
    } else {
        LARGE_INTEGER now, f;
        QueryPerformanceCounter(&now);
        QueryPerformanceFrequency(&f);
        now_us = int64_t(double(now.QuadPart) * 1e6 / double(f.QuadPart));
    }
    const double depth = std::max(32.0 * 1024, 0.1 * double(rate)); // ~100 ms of its rate, at least two pieces
    if (!p->world_bucket) {
        p->world_tokens = depth;
        p->world_bucket = true;
    } else {
        const double dt = double(now_us - p->world_refill_qpc) / 1e6;
        p->world_tokens = std::min(depth, p->world_tokens + double(rate) * std::max(0.0, dt));
    }
    p->world_refill_qpc = now_us;
    // A piece bigger than the bucket (the game's own 511 KB pieces while the piece-size patch is off, e.g. after a game
    // update) goes once the bucket is full and leaves a debt that the rate pays off; asking for its whole size would hold
    // it for good and the join would never finish.
    if (p->world_tokens < std::min(double(size), depth)) return false;
    p->world_tokens -= double(size);
    return true;
}

bool joiner_data_ok_locked(Peer* p, uint32_t size)
{
    if (!p || !p->world_loading || !p->world_sent_all || p->world_done) return true;
    if (meter_world_locked(p, size)) return true;
    p->catchup_held_at = GetTickCount64();
    return false;
}

// Game network thread. Channel 0 = tick updates (and the join snapshot), always sent at once.
bool hold_bulk(const void* identity, uint32_t size)
{
    RealTimeStatus st{};
    if (g_get_info(g_msgs, identity, nullptr, &st) != kStateConnected) return false;
    int64_t pending = st.pending_reliable;
    if (pending <= 0) return false; // never hold when Steam has nothing queued: the transfer always moves
    // While the share of a full upload holds the rate down (78 KB/s for 12 players on 1.1 MB/s), the 32 KB floor alone is
    // 400 ms of sending that tick updates wait behind, and host pacing (250 ms) would slow the world for everyone. Then
    // the floor is ~100 ms of the rate: one 16 KB piece at a time.
    const int64_t floor_bytes = g_share_binding.load(std::memory_order_relaxed) ? std::min<int64_t>(kPaceMinBytes, st.send_rate / 10) : kPaceMinBytes;
    int64_t budget = std::max(floor_bytes, static_cast<int64_t>(st.send_rate) * g_pace_ms / 1000);
    return pending + size > budget;
}

bool g_measure_compress = true;
// Per-connection settings (per-player rates): ISteamNetworkingUtils::SetConnectionConfigValueInt32 / SetConfigValue.
using SetConnInt32_t = bool(__cdecl*)(void* utils, uint32_t conn, int value_id, int32_t value);
SetConnInt32_t g_set_conn = nullptr;
GetConfigValue_t g_get_cfg = nullptr;
// ISteamNetworkingUtils::SetConfigValue (a null value clears a connection's own setting: it inherits again).
using SetConfig_t = bool(__cdecl*)(void* utils, int value_id, int scope, intptr_t scope_obj, int data_type, const void* value);
SetConfig_t g_set_cfg = nullptr;
// ISteamNetworkingSockets (the game server's on a dedicated server) and its GetConnectionInfo: the check of a handle.
void* g_sockets = nullptr;
using ConnInfo_t = bool(__cdecl*)(void* sockets, uint32_t conn, void* info);
ConnInfo_t g_conn_info = nullptr;
constexpr size_t kInfoDescription = 312; // SteamNetConnectionInfo_t::m_szConnectionDescription (char[128])

// Controller thread: the Steam connection behind a peer's session, from its description, checked by identity.
void find_conn(Peer& p, int index, const uint8_t* id, const uint8_t* info)
{
    if (!g_conn_info || !g_sockets) return;
    char desc[129] = {};
    memcpy(desc, info + kInfoDescription, 128);
    const char* hash = strchr(desc, '#');
    const uint32_t h = hash ? uint32_t(strtoul(hash + 1, nullptr, 10)) : 0;
    if (h == p.conn && h) return;
    alignas(8) uint8_t check[kInfoSize] = {};
    if (h && g_conn_info(g_sockets, h, check) && memcmp(check, id, 32) == 0) {
        swlog("net peer%d: Steam connection #%u (%s)", index + 1, h, desc);
        p.conn = h;
        p.own_rate = 0; // a new connection follows the global rate until it is given its own
        p.conn_failed_logged = false;
        return;
    }
    if (p.conn) swlog("net peer%d: its Steam connection #%u is gone", index + 1, p.conn);
    p.conn = 0;
    p.own_rate = 0;
    if (!p.conn_failed_logged) {
        p.conn_failed_logged = true;
        swlog("net peer%d: no checked Steam connection (description \"%s\")", index + 1, desc);
    }
}
std::atomic<uint64_t> g_cz_n{0}, g_cz_in{0}, g_cz_out1{0}, g_cz_out6{0}, g_cz_us1{0}, g_cz_us6{0};
uint32_t g_cz_count = 0; // game network thread

void sample_compress(const void* data, uint32_t size)
{
    if (size < 512 || (++g_cz_count & 31)) return;
    thread_local libdeflate_compressor* c1 = libdeflate_alloc_compressor(1);
    thread_local libdeflate_compressor* c6 = libdeflate_alloc_compressor(6);
    thread_local std::vector<uint8_t> out;
    if (!c1 || !c6) return;
    out.resize(libdeflate_zlib_compress_bound(c6, size));
    LARGE_INTEGER f, t0, t1, t2;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t0);
    size_t n1 = libdeflate_zlib_compress(c1, data, size, out.data(), out.size());
    QueryPerformanceCounter(&t1);
    size_t n6 = libdeflate_zlib_compress(c6, data, size, out.data(), out.size());
    QueryPerformanceCounter(&t2);
    if (!n1 || !n6) return;
    g_cz_n++;
    g_cz_in += size;
    g_cz_out1 += n1;
    g_cz_out6 += n6;
    g_cz_us1 += uint64_t((t1.QuadPart - t0.QuadPart) * 1000000 / f.QuadPart);
    g_cz_us6 += uint64_t((t2.QuadPart - t1.QuadPart) * 1000000 / f.QuadPart);
}

void log_compress()
{
    uint64_t n = g_cz_n.exchange(0), in = g_cz_in.exchange(0), o1 = g_cz_out1.exchange(0), o6 = g_cz_out6.exchange(0),
             u1 = g_cz_us1.exchange(0), u6 = g_cz_us6.exchange(0);
    if (!n || !in) return;
    swlog("tick compress 5s: %llu samples of channel 0 (avg %.0f B): level 1 -> %.0f%% of the size in %.0f us, level 6 -> %.0f%% "
          "in %.0f us",
          static_cast<unsigned long long>(n), double(in) / double(n), 100.0 * double(o1) / double(in), double(u1) / double(n),
          100.0 * double(o6) / double(in), double(u6) / double(n));
}

// Unreliable sends (the 1.15.28 pose stream) by Steam's answer: sent, ignored (Steam dropped a no-delay message it
// couldn't send soon), limit exceeded, other. For pose_first.cpp's 30 s line.
constexpr int kResultIgnored = 0x29;
std::atomic<uint64_t> g_unreliable[4] = {};

int __fastcall send_detour(void* self, const void* identity, const void* data, uint32_t size, int flags, int channel)
{
    const bool reliable = pose_first::holdable(flags);
    if (reliable) js_sent(identity, channel, data, size); // join status: the connect message, the mod request
    if (reliable) jc_sent(identity, channel, data, size); // join cancel: the server a join goes to
    ft_sent(identity, channel, data, size);     // fast ticket: a connection starting gets its auth ticket asked ahead
    // A joining client: the game's mod request waits while the server's Workshop mods come from Steam (mod_cache.cpp).
    if (reliable && mc_hold_send(channel, data, size)) return kResultLimitExceeded;
    if (g_pace_ms > 0 && reliable && channel >= 1 && channel <= 7 && identity && hold_bulk(identity, size)) {
        std::lock_guard lock(g_mutex);
        if (Peer* p = find_peer_locked(identity)) p->held++;
        return kResultLimitExceeded; // the game keeps it queued and retries on its next loop
    }
    bool join_data = false; // a joiner's own data after its world, through its meter (counted for its queue bound)
    if (identity && reliable && ((channel >= 1 && channel <= 7) || channel == 0)) {
        std::lock_guard lock(g_mutex);
        Peer* p = find_peer_locked(identity);
        bool small = channel != 0 || size < 8;
        if (channel == 0 && !small) {
            uint32_t total = 0;
            memcpy(&total, static_cast<const uint8_t*>(data) + 4, 4);
            small = total < kWorldBlob;
        }
        if (p && small && p->world_loading && p->world_sent_all && !p->world_done) {
            // Its tick updates the game held behind the world: a few times the live rate, so its game fast-forwards a
            // few ticks a frame instead of 10 a frame at its catch-up cap (catchup_pace.h).
            const uint32_t ticks = channel == 0 ? catchup_pace::messages_in(static_cast<const uint8_t*>(data), size) : 0;
            const double now = now_ms_precise();
            if (ticks && !p->catchup.can(now, ticks, g_catchup_multiple, kCatchupBurst)) {
                p->held++;
                p->catchup_paced++;
                p->catchup_held_at = GetTickCount64(); // still catching up: not in the game yet
                return kResultLimitExceeded;
            }
            if (!joiner_data_ok_locked(p, size)) {
                p->held++;
                return kResultLimitExceeded;
            }
            if (ticks) p->catchup.commit(ticks, g_catchup_multiple, kCatchupBurst);
            join_data = g_join_rate_bps.load(std::memory_order_relaxed) > 0;
        }
    }
    uint32_t blob = 0;
    thread_local std::vector<uint8_t> packed;
    bool fast = false;
    if (channel == 0 && identity && data && size > 8) {
        memcpy(&blob, static_cast<const uint8_t*>(data) + 4, 4);
        if (blob < kWorldBlob) {
            blob = 0;
        } else {
            std::lock_guard lock(g_mutex);
            Peer* p = find_peer_locked(identity);
            // A world: the first big blob after connecting. A big one to a player already in the game is sent as before
            // (held, its tick updates would wait behind it in the same channel).
            if (!p || p->world_done) {
                if (p && !p->world_skip_logged) {
                    p->world_skip_logged = true;
                    swlog("net: a %u KB channel-0 message to a player already in the game: sent as is (not a join)", blob / 1024);
                }
                blob = 0;
            } else {
                uint32_t piece = 0;
                memcpy(&piece, data, 4);
                if (piece == 0) {
                    p->fast_world = p->fast_cap && fw_on() && (flags & kSendReliable);
                    p->fw_raw_bytes = p->fw_wire_bytes = 0;
                    p->fw_started = GetTickCount64();
                }
                // Packed once: the game retries a held piece every loop.
                if (p->fast_world && (p->fw_raw.size() != size || memcmp(p->fw_raw.data(), data, size) != 0)) {
                    p->fw_raw.assign(static_cast<const uint8_t*>(data), static_cast<const uint8_t*>(data) + size);
                    if (!fw_pack(data, size, p->fw_packed)) p->fast_world = false, p->fw_raw.clear();
                }
                const uint32_t wire = p->fast_world ? uint32_t(p->fw_packed.size()) : size;
                if ((g_join_slots > 0 && hold_world_locked(p)) || !meter_world_locked(p, wire)) {
                    p->held++;
                    return kResultLimitExceeded; // the game keeps the piece and retries on its next loop
                }
                if (p->fast_world) packed = p->fw_packed, fast = true;
            }
        }
    }
    const int r = fast ? g_orig_send(self, identity, packed.data(), uint32_t(packed.size()), flags, kFastWorldChannel)
                       : g_orig_send(self, identity, data, size, flags, channel);
    const uint32_t sent = fast ? uint32_t(packed.size()) : size;
    if (!reliable) g_unreliable[r == kResultOK ? 0 : r == kResultIgnored ? 1 : r == kResultLimitExceeded ? 2 : 3].fetch_add(1, std::memory_order_relaxed);
    if (r == kResultOK && identity) {
        {
            std::lock_guard lock(g_mutex);
            if (Peer* p = find_peer_locked(identity)) {
                p->added += sent;
                if (blob) { // every piece of it counts, trickle pieces sent before the slot too
                    uint32_t piece = 0;
                    memcpy(&piece, data, 4);
                    if (piece == 0) {
                        p->world_sent = 0, p->world_sent_all = false, p->world_loading = true, p->mod_phase = false;
                        p->catchup.reset(), p->catchup_paced = 0;
                        swlog("net: a player's world download starts: %u KB, %s (join slots %d, joiners metered at %lld KB/s in all)",
                              blob / 1024, fast ? "fast (packed, channel 12)" : "as the game sends it", g_join_slots,
                              static_cast<long long>(g_join_rate_bps.load(std::memory_order_relaxed) / 1024));
                    }
                    if ((p->world_sent += size - 8) >= blob) p->world_sent_all = true;
                    p->world_piece_at = GetTickCount64();
                    p->world_queued_since += sent;
                    if (fast) {
                        p->fw_raw_bytes += size, p->fw_wire_bytes += sent;
                        if (p->world_sent_all) {
                            swlog("net: a fast world is all sent: %llu KB as %llu KB (%.0f%%) in %.1f s",
                                  static_cast<unsigned long long>(p->fw_raw_bytes / 1024),
                                  static_cast<unsigned long long>(p->fw_wire_bytes / 1024),
                                  100.0 * double(p->fw_wire_bytes) / double(std::max<uint64_t>(1, p->fw_raw_bytes)),
                                  double(GetTickCount64() - p->fw_started) / 1000.0);
                            p->fw_raw.clear(), p->fw_packed.clear();
                        }
                    }
                } else if (join_data) {
                    p->world_queued_since += sent;
                }
                const int ch = fast ? kFastWorldChannel : channel;
                if (ch >= 0 && ch < 16) p->out_n[ch]++, p->out_b[ch] += sent;
            }
        }
        if ((fw_on() || mc_on()) && !dedicated_server()) {
            bool due = false;
            {
                std::lock_guard lock(g_mutex);
                if (Peer* p = find_peer_locked(identity)) {
                    const ULONGLONG now = GetTickCount64();
                    if (!p->fw_announce_first) p->fw_announce_first = now;
                    due = now - p->fw_announce_first < 30000 && (!p->fw_announce_last || now - p->fw_announce_last >= 2000);
                    if (due) p->fw_announce_last = now;
                    if (channel == 15 && !p->ch15_logged) {
                        p->ch15_logged = true;
                        swlog("fast world: first channel-15 message to this peer: %u byte(s), first %u", size,
                              data && size ? unsigned(static_cast<const uint8_t*>(data)[0]) : 0u);
                    }
                }
            }
            if (due) fw_on_connect(self, identity, &counted_send), mc_on_connect(self, identity, &counted_send);
        }
        if (channel == 0) lat_on_ch0_send();
        if (channel == 0 && !fast && g_measure_compress && data) sample_compress(data, size);
        if (channel == 0 && dup_enabled()) dup_on_sent(self, identity, data, size, &counted_send);
    }
    return r;
}

// --- rate control (controller thread only) ------------------------------------------------
enum class Mode { startup, probe_up, cruise };
const char* mode_name(Mode m) { return m == Mode::startup ? "startup" : m == Mode::probe_up ? "probe-up" : "cruise"; }
constexpr double kCruiseGain[] = {1.25, 0.85, 1, 1, 1, 1};
constexpr int kCruisePhases = sizeof(kCruiseGain) / sizeof(kCruiseGain[0]);

Mode g_mode = Mode::startup;
int g_phase = 0;
double g_rate = 0;        // the controller's rate for one connection
double g_applied = 0;     // what Steam has: g_rate, or less when the share of the shared upload is smaller
double g_window_rate = 0;
// The share moves the rate inside a window (a drain starts, busy peers come and go): the window is judged against the
// average rate it really had, not the one it started with (a drain mid-window read as "every path is slow").
double g_applied_sum = 0;
int g_applied_n = 0;
int g_idle_windows = 0;
double g_session_start = 0; // the start rate (start_rate()), restored after a player leaves / a long idle
bool g_peer_left = false;   // a connected peer's session ended since the last idle window

// --- the upload all peers share (controller thread only) ------------------------------------
// Steam's send rate is per connection, and the controller judges each peer on its own. A host's upload is one link
// for all of them: 12 players at 256 KB/s ask a host for 3 MB/s, and a link that carries 1.1 MB/s queues the rest.
// Windows then refuses packets, Steam resends them later, and every player's ping grows by the queue (0.5-2 s). So
// the host also measures what all peers together get through. The upload is full when most peers' pings rise well
// over their own minimum at once, or when Steam reports its sends refused (WSASendTo would block): the cap for all
// peers together becomes 85% of what got through, and each connection gets cap / busy peers (busy: a backlog in the
// last 3 s, at least 16 KB queued, not stalled). While the upload is still full, they get 70% of that, so the queue the
// overrun left drains in a couple of seconds instead of through the 15% headroom (a 1 MB queue: ~6 s). Quiet windows
// that use most of the cap raise it 5% every 3 windows up to the cap it last overran at, then every 10 (each probe
// past it bumps every ping once), or 25% while it is under 70% of the best cap that ran clean. One window never more
// than halves it, and right after a cut (Steam's ping lags the queue) there is no second one. All of this needs two
// or more peers getting traffic: one connection (a client, a host with one guest) runs exactly as without it, also
// with a remembered cap or upload_kb. The cap is remembered for the next session ([rate] total_kb in status.ini);
// upload_kb sets it by hand.
// Only a queue this host makes counts. Pings that rise while nobody has a backlog, or while the host sends well under
// its cap (a longer relay route for everyone, another server or program on the same link), are not ours: cutting
// can't shorten them, and it crushed the cap to the floor in the model. At the cap and still full, it cuts again only
// while the delay keeps growing or Windows refuses packets; it never cuts under what the idle players' tick updates
// need.
constexpr int kPingWindows = 60;
constexpr int kInflateMinMs = 100;   // a ping this far over the peer's minimum (or half the minimum, if more) = queued
constexpr int kBlocksPerWindow = 10; // refused sends in one window = the link is full
constexpr int kBusyTicks = 15;       // 3 s of 200 ms ticks
constexpr double kMinTotal = 64 * 1024.0;
bool g_upload_control = true; // [net] upload_control
double g_total_fixed = 0;
double g_total_cap = 0;       // all peers together, bytes/s; 0 = no limit known
double g_idle_load = 0;       // last window: what peers without a backlog got (their tick updates)
int g_busy_hist[kBusyTicks] = {}, g_busy_next = 0;
int g_clean_windows = 0, g_cut_hold = 0;
int g_cut_inflation = 0;    // the delay when the cap was last cut: a growing one is still ours
double g_last_cut_cap = 0;  // the cap the upload last overran at: probing past it slows down; 0 = not known
int g_clean_past_cut = 0;   // clean windows in a row with the cap well past that point
double g_probe_from = 0;    // the cap before the last raise past the overrun point (0: none in flight)
uint64_t g_probe_window = 0;
double g_prev_window_rate = 0;
int g_steady_windows = 0;   // windows in a row at about the same send rate (Steam's wire figure lags a change)
int g_sharing_peers = 0;    // peers that got traffic in the last window: the cap is for 2 or more
// Connected players not loading their world (last window). With none, nobody feels the upload's queue: no cap, the
// joiners download at full speed (vanilla's speed; its queue only costs loading players, who aren't playing yet).
int g_playing = 1;
std::atomic<int> g_playing_pub{0};       // the same, for mod_cache.cpp's lanes
std::atomic<double> g_total_cap_pub{0};  // g_total_cap, for the lanes
bool g_shared_congested = false; // last window: several players held up by the shared upload
int g_playing_before = 1;
bool g_congested_hist[5] = {}; // the last windows: refused sends or a player's ping well over its minimum
int g_congested_next = 0;
ULONGLONG g_last_full_log = 0;
int g_full_unlogged = 0;
double g_last_total = 0; // what all peers got in the last window
uint64_t g_window_no = 0, g_last_cut_window = 0; // 1 s windows: the last cut's queue may take a few to drain
double g_good_cap = 0;      // the highest cap that ran clean (or the remembered one): fast regrowth up to it
double g_peak_hist[60] = {}; // what all peers got, per window, over the last minute
int g_peak_next = 0;
bool g_window_capped = false; // the share held a connection under the controller's rate in this window
bool g_draining = false;      // the upload was full in the last window: send under the cap until its queue is gone
ULONGLONG g_last_raise_log = 0;
std::atomic<int> g_would_block{0};  // Steam's refused sends (steam_output, Steam's threads)
std::atomic<int> g_inflation_ms{0}; // while the upload is full: how far pings are over their minimum (update_queue)
double g_wire_factor = 1.0;
// A player's tick updates alone: what an idle peer got, the highest of the last 30 windows (0: none seen yet).
double g_tick_hist[30] = {};
int g_tick_next = 0;
constexpr double kShareMinRate = 12 * 1024.0;

// The median of the windows that had idle peers: the highest read leftover downloads as ticks (19 KB/s for 13 in the
// model), and the floor built on it was over the upload.
double tick_need()
{
    double v[30];
    int n = 0;
    for (double x : g_tick_hist)
        if (x > 0) v[n++] = x;
    if (n == 0) return 0;
    std::nth_element(v, v + n / 2, v + n);
    return v[n / 2];
}

double share_floor()
{
    const double t = tick_need();
    return std::clamp(t > 0 ? 1.2 * t : 16 * 1024.0, std::min(kShareMinRate, g_min_rate), g_min_rate);
}

int busy_recent()
{
    int m = 0;
    for (int b : g_busy_hist) m = std::max(m, b);
    return m;
}

// Per connection: the cap less what idle peers' tick updates use, shared by the peers with a backlog.
double upload_share()
{
    // Busy peers count from their first tick: after everyone left, the last window had nobody sharing, and a rejoin wave
    // got the controller's full rate per connection for a second (live: 8 x 500 KB/s, the buffer full, pings ~950 ms).
    // Only players in the game with downloads waiting (a vehicle spawn) are shared out through Steam's rate: joiners are
    // metered on their own, and holding Steam's one rate down for them held every player's updates down with it.
    if (!g_upload_control || g_total_cap <= 0 || std::max(g_sharing_peers, busy_recent()) < 2 || g_playing == 0 ||
        busy_recent() < 1)
        return 1e18;
    const double cap = g_total_cap * (g_draining ? 0.7 : 1.0);
    const double room = std::max(cap * 0.5, cap - g_idle_load);
    return room / std::max(1, busy_recent()) / g_wire_factor;
}

bool g_per_player = true;
bool g_per_player_now = false; // push_rate: the last rates were set per player (joiners held to the room on their own)
bool g_per_player_logged = false;
int g_own_rate_refused = 0; // in a row, by whichever connection

void set_own_rate(Peer& p, int index, double want, double global)
{
    if (!p.conn || !g_set_conn || !g_set_cfg) return;
    if (want <= 0 || want >= global * 0.98) {
        if (p.own_rate > 0) { // back to the global rate: clear the higher limit first, so min never passes max
            const bool up = global > p.own_rate;
            const bool ok = up ? g_set_cfg(g_utils, kCfgSendRateMax, 4, intptr_t(p.conn), 1, nullptr) &&
                                     g_set_cfg(g_utils, kCfgSendRateMin, 4, intptr_t(p.conn), 1, nullptr)
                               : g_set_cfg(g_utils, kCfgSendRateMin, 4, intptr_t(p.conn), 1, nullptr) &&
                                     g_set_cfg(g_utils, kCfgSendRateMax, 4, intptr_t(p.conn), 1, nullptr);
            if (ok) p.own_rate = 0;
        }
        return;
    }
    if (p.own_rate > 0 && std::abs(want - p.own_rate) < p.own_rate * 0.02) return;
    const double cur = p.own_rate > 0 ? p.own_rate : global;
    const int32_t v = static_cast<int32_t>(want);
    const bool ok = want < cur ? g_set_conn(g_utils, p.conn, kCfgSendRateMin, v) && g_set_conn(g_utils, p.conn, kCfgSendRateMax, v)
                               : g_set_conn(g_utils, p.conn, kCfgSendRateMax, v) && g_set_conn(g_utils, p.conn, kCfgSendRateMin, v);
    if (ok) {
        if (p.own_rate == 0) swlog("net peer%d: own send rate %.0f KB/s (global %.0f)", index + 1, want / 1024, global / 1024);
        p.own_rate = want;
        p.win_own_changed = true;
        g_own_rate_refused = 0;
        return;
    }
    g_set_cfg(g_utils, kCfgSendRateMin, 4, intptr_t(p.conn), 1, nullptr);
    g_set_cfg(g_utils, kCfgSendRateMax, 4, intptr_t(p.conn), 1, nullptr);
    p.conn = 0;
    p.own_rate = 0;
    if (++g_own_rate_refused >= 8) {
        swlog("net peer%d: Steam refuses every player's own send rate: per-player rates off", index + 1);
        g_per_player = false;
    } else
        swlog("net peer%d: Steam refused its own send rate (its connection is gone?); looked for again", index + 1);
}

// What each peer should get (0: the global rate); false when a peer that needs its own rate has no checked connection.
bool per_player_rates(double share, double lowest, bool binding, double global)
{
    if (!g_per_player || !g_upload_control || !g_set_conn || !g_set_cfg || !g_sockets) return false;
    const double room = double(g_join_rate_bps.load(std::memory_order_relaxed));
    double want[kMaxPeers] = {};
    {
        std::lock_guard lock(g_mutex);
        // The room goes to the joiners with data waiting: one whose world is sent and that only waits for it to arrive
        // would take a slice it doesn't use (the model's waves ran 60% under the upload that way).
        int joiners = 0;
        for (const Peer& q : g_peers)
            if (q.used && q.live && q.join_busy) joiners++;
        for (int i = 0; i < kMaxPeers; i++) {
            const Peer& q = g_peers[i];
            if (!q.used || !q.live) continue;
            if (q.loading_now && room > 0) want[i] = std::max(8 * 1024.0, room / std::max(1, joiners)); // exactly its part: 1.2x overfilled the upload, the players' pings rose and the room was cut to half
            else if (!q.loading_now && binding && q.share_busy) want[i] = std::max(share, lowest);
            if (want[i] > 0 && want[i] < global * 0.98 && !q.conn) {
                if (!g_per_player_logged) {
                    g_per_player_logged = true;
                    swlog("net peer%d: no checked Steam connection: the shared upload holds the global rate again until it has one", i + 1);
                }
                return false;
            }
        }
    }
    g_per_player_logged = false;
    for (int i = 0; i < kMaxPeers; i++)
        if (g_peers[i].used && g_peers[i].live) set_own_rate(g_peers[i], i, want[i], global);
    return true;
}

void clear_own_rates(double global)
{
    for (int i = 0; i < kMaxPeers; i++)
        if (g_peers[i].used && g_peers[i].own_rate > 0) set_own_rate(g_peers[i], i, 0, global);
}

void push_rate(const char* why)
{
    const double share = upload_share();
    const bool binding = share < g_rate * 0.98;
    const double lowest = share < g_rate ? std::min(g_min_rate, share_floor()) : g_min_rate;
    double rate = std::clamp(g_rate, g_min_rate, g_max_rate);
    g_per_player_now = per_player_rates(share, lowest, binding, rate);
    if (g_per_player_now) {
        if (binding) g_window_capped = true; // the downloading players got their share, not their path
    } else {
        rate = std::clamp(std::min(g_rate, share), lowest, g_max_rate);
        clear_own_rates(rate);
        if (rate < g_rate * 0.98) g_window_capped = true;
    }
    g_share_binding.store(binding, std::memory_order_relaxed);
    if (g_applied > 0 && std::abs(rate - g_applied) < g_applied * 0.02) return;
    int32_t v = static_cast<int32_t>(rate);
    // Keep min <= max at every step: lowering sets min first, raising sets max first.
    bool ok = rate < g_applied ? g_set_int(g_utils, kCfgSendRateMin, v) && g_set_int(g_utils, kCfgSendRateMax, v)
                               : g_set_int(g_utils, kCfgSendRateMax, v) && g_set_int(g_utils, kCfgSendRateMin, v);
    if (ok) g_applied_rate.store(rate, std::memory_order_relaxed);
    if (!ok) swlog("net: setting send rate %d KB/s FAILED", v / 1024);
    else if (why) swlog("net: send rate %.0f -> %.0f KB/s (%s: %s)", g_applied / 1024, rate / 1024, mode_name(g_mode), why);
    g_applied = rate;
}

void apply_rate(double rate, const char* why)
{
    rate = std::clamp(rate, g_min_rate, g_max_rate);
    if (g_rate > 0 && std::abs(rate - g_rate) < g_rate * 0.02) return;
    g_rate = rate;
    push_rate(why);
}

void save_total(double cap);

// A 1 s window: what all peers together got through, and whether the upload is full.
// factor: wire bytes per byte of the send rate on the peers held to it this window (< 0: none was).
// typical_ms: the median player's ping over its minimum (-1: no player in the game with a ping to say).
// inflated_any: players (loading ones too) with a ping well over their minimum.
void upload_window(double total, double idle, int peers, int with_ping, int inflated, int worst_ms, int avg_ms, double factor,
                   int typical_ms, int inflated_any)
{
    g_idle_load = idle;
    g_sharing_peers = peers;
    g_window_no++;
    g_last_total = total;
    const int blocks = g_would_block.exchange(0);
    g_peak_hist[g_peak_next] = total;
    g_peak_next = (g_peak_next + 1) % 60;
    if (!g_upload_control) return;
    bool congested_lately = false;
    for (bool c : g_congested_hist) congested_lately = congested_lately || c;
    if (g_playing > 0 && g_playing_before == 0 && g_total_fixed <= 0 && g_sharing_peers >= 2 && congested_lately) {
        // The average of the last 5 windows: their highest can be a burst into a deep buffer (the cap then sat 37% over
        // the upload).
        double recent = 0;
        for (int k = 1; k <= 5; k++) recent += g_peak_hist[(g_peak_next + 60 - k) % 60] / 5;
        if (recent > kMinTotal) {
            // Only up: a cap above it stays (if the upload wasn't full, 90% of a lull would cut it: churn joins 13 -> 28 s).
            g_total_cap = std::max(g_total_cap, 0.9 * recent);
            g_last_cut_cap = std::max(g_last_cut_cap, recent);
            g_last_cut_window = g_window_no;
            // The queue the loading players left reads as overload for a few seconds while it drains: no cut on it
            // (each one took the cap lower, to 130 KB/s on a 420 KB/s upload, and pings stayed up after the wave).
            g_cut_hold = 8;
            g_draining = true;
        }
    }
    g_playing_before = g_playing;
    g_playing_pub.store(g_playing, std::memory_order_relaxed);
    g_total_cap_pub.store(g_total_cap, std::memory_order_relaxed);
    {
        double jr = 0; // all joiners together, payload bytes/s
        if (g_playing > 0 && g_total_cap > 0) {
            const double cap = g_total_cap * (g_draining ? 0.7 : 1.0);
            // 90%: the joiners' sends land just under the cap, not on it (the players in the game are the reason for it).
            jr = 0.9 * std::max(0.1 * cap, cap - g_playing_wire) / std::max(1.0, g_wire_factor);
            g_join_probe = 0;
        } else if (g_playing > 0) {
            // No cap known: start low and grow while the players in the game show no queue; a full window sets the cap.
            const bool clean = inflated == 0 && g_would_block.load(std::memory_order_relaxed) < kBlocksPerWindow &&
                               g_play_over_ms < 25;
            // Grows only while joiners use it (nobody joining for a while would otherwise let it grow without bound), and
            // only while about all of it gets through (90%; at 70% it grew to 563 KB/s on a 420 KB/s upload before the
            // players' pings, a second late, showed the queue: a player's updates waited 529 ms in the model).
            const double through = std::max(0.0, total - g_playing_wire) / std::max(1.0, g_wire_factor);
            const bool used = loading_busy_recent() > 0 && through >= 0.9 * g_join_probe;
            g_join_probe = g_join_probe <= 0 ? 128 * 1024.0 : clean && used ? g_join_probe * 1.5 : g_join_probe;
            jr = g_join_probe;
        } else {
            g_join_probe = 0;
        }
        if (g_playing > 0 && g_play_over_ms > 50) {
            g_ease_cut_at = g_join_ease, g_ease_clean = 0;
            g_join_ease = std::max(0.3, g_join_ease * 0.7);
        } else if (g_play_over_ms < 25) {
            const bool at_ceiling = g_join_ease >= 0.9 * g_ease_cut_at;
            g_join_ease = std::min(1.0, g_join_ease * (at_ceiling ? 1.05 : 1.1));
            if (++g_ease_clean >= 10) g_ease_cut_at = 1.0; // 10 clean windows: the level is forgotten
        }
        if (g_playing > 0) jr *= g_join_ease;
        g_join_rate_bps.store(int64_t(std::max(0.0, jr)), std::memory_order_relaxed);
    }
    double peak = 0;
    for (double v : g_peak_hist) peak = std::max(peak, v);
    const bool refused = blocks >= kBlocksPerWindow;
    // At least two peers, and most of them: one player's own queue (its Wi-Fi, its downlink) is not the host's upload.
    const bool shared_ping = inflated >= 2 && inflated * 2 >= with_ping;
    const double reference = g_total_cap > 0 ? std::min(g_total_cap, peak) : peak;
    // Or most players have downloads waiting: then the queue is ours whatever the totals say (a burst into a deep
    // buffer read 871 KB/s for a moment on a 420 KB/s upload, and 420 was then under half of it: a full queue at 2.4 s
    // never counted). Another program's traffic comes while players only get ticks, so that stays not ours.
    // Loading players count as load here (the share leaves them out: they are metered on their own).
    const int busy_all = busy_recent() + loading_busy_recent();
    const bool most_busy = busy_all >= 2 && busy_all * 2 >= peers;
    const bool our_load = busy_all >= 1 && (total >= 0.5 * reference || most_busy);
    // One connection (a client, or a host with one guest) is the controller's alone. The cap is for shared uploads.
    // Refused packets too: while the host only sends tick updates, another program filled the link (cutting can't help).
    // Pings count only for players in the game (loading ones are left out in end_window), and refusals only while
    // someone plays. One player in the game while others download: its ping alone says the queue is ours.
    const bool alone_delayed = with_ping == 1 && inflated == 1 && most_busy;
    // Several players held up together (loading ones included): what each gets is its slice of the shared upload, not
    // its own path. The per-connection controller holds then (end_window): it read 8 joiners at 40 KB/s each on a
    // 420 KB/s upload as 8 slow paths and set every connection to 40, leaving the upload a quarter empty for 30 s.
    g_shared_congested = peers >= 2 && busy_all >= 2 && (refused || inflated_any >= 2);
    g_congested_hist[g_congested_next] = refused || inflated_any >= 1;
    g_congested_next = (g_congested_next + 1) % 5;
    const bool full = peers >= 2 && our_load && g_playing > 0 && (refused || shared_ping || alone_delayed);
    if (factor > 0 && g_steady_windows >= 2 && ((!full && !refused) || factor > g_wire_factor))
        g_wire_factor += 0.3 * (std::clamp(factor, 1.0, 4.0) - g_wire_factor);
    // For vehicle corrections: how far a typical player's ping rose (not the worst player's own queue).
    const int delay = std::max(avg_ms, refused ? 200 : 0);
    const bool growing = refused || avg_ms > g_cut_inflation + 30;
    if (!full) {
        g_draining = false;
        g_cut_inflation = 0;
        g_inflation_ms.store(0, std::memory_order_relaxed);
    }
    if (g_total_fixed > 0) {
        g_total_cap = g_total_fixed;
        g_draining = full;
        if (full) g_inflation_ms.store(delay, std::memory_order_relaxed);
        return;
    }
    if (full && g_total_cap <= 0 && total < kMinTotal) {
        g_draining = true;
        return;
    }
    if (full) {
        g_clean_windows = 0;
        g_clean_past_cut = 0;
        // Right after a cut the queue it left is still draining, and Steam's ping lags it: no second cut on that (it
        // would cut again what draining already lowered).
        bool cut = g_cut_hold == 0;
        if (g_cut_hold > 0) g_cut_hold--;
        // The idle players' tick updates always get through, and so does every connection at the share's lowest rate:
        // cutting under that changes nothing on the wire (the rate can't follow) and only slows the regrowth.
        const double floor_cap = std::max({kMinTotal, 1.25 * g_idle_play, peers * share_floor() * g_wire_factor});
        double cap = std::max(floor_cap, 0.85 * total);
        if (g_total_cap > 0) {
            if (cap >= g_total_cap) {
                // Already at the cap and still full. A delay that stays put is not ours (a route, another program on the
                // link): cutting won't shorten it. One that keeps growing, or refused packets, is: 15% less.
                if (!growing) cut = false;
                cap = 0.85 * g_total_cap;
            }
            cap = std::max({floor_cap, cap, (refused ? 0.25 : 0.5) * g_total_cap});
        }
        const bool queue_left = typical_ms < 0 || typical_ms > 25;
        g_draining = cut || growing || (g_last_cut_window && g_window_no - g_last_cut_window < 10 && queue_left);
        g_inflation_ms.store(g_draining ? delay : 0, std::memory_order_relaxed);
        if (!cut) return;
        g_last_cut_window = g_window_no;
        g_cut_inflation = avg_ms;
        g_last_cut_cap = g_total_cap > 0 ? std::min(g_total_cap, total) : total;
        if (g_last_cut_cap < cap) g_last_cut_cap = 0;
        const double was = g_total_cap;
        g_total_cap = cap;
        g_cut_hold = 3;
        save_total(cap);
        const ULONGLONG now = GetTickCount64();
        if (now - g_last_full_log < 10000) {
            g_full_unlogged++;
            return;
        }
        char before[32] = "none";
        if (was > 0) snprintf(before, sizeof before, "%.0f KB/s", was / 1024);
        const double each = std::max(upload_share(), share_floor());
        char each_text[32] = "no limit"; // the share's "nobody busy" value is huge
        if (each < 1e12) snprintf(each_text, sizeof each_text, "%.0f KB/s", each / 1024);
        swlog("net: upload full (%d of %d players' pings over their minimum, %d ms on average, up to %d; %d sends refused by "
              "Windows): all players together put %.0f KB/s on the wire (%.2fx the send rate); total capped at %.0f KB/s (was "
              "%s), %s each for %d busy while the queue drains%s",
              inflated, with_ping, avg_ms, worst_ms, blocks, total / 1024, g_wire_factor, cap / 1024, before, each_text,
              std::max(1, busy_recent()),
              g_full_unlogged ? (" (" + std::to_string(g_full_unlogged) + " more cuts since the last line)").c_str() : "");
        g_last_full_log = now;
        g_full_unlogged = 0;
        return;
    }
    if (g_cut_hold > 0) g_cut_hold--;
    // A raise past the last overrun point that starts a queue (the typical ping 30+ ms over its minimum within 3
    // windows) is undone at once and marks the point: no overrun to 100+ ms, no 15% cut, no drain.
    if (g_probe_from > 0) {
        if (g_window_no - g_probe_window > 3) {
            g_probe_from = 0;
        } else if (typical_ms > 30 && our_load) {
            g_total_cap = g_probe_from;
            // It marks where the upload ends only if the upload was carrying about that much (a probe in flight while the
            // upload shrank marked the old cap and the cap regrew to it: pings 2.4 s in the model).
            if (total >= 0.9 * g_probe_from) g_last_cut_cap = g_probe_from;
            else g_total_cap = std::min(g_total_cap, std::max(kMinTotal, total));
            g_probe_from = 0;
            g_clean_windows = 0;
            return;
        }
    }
    if (g_last_cut_cap > 0 && g_total_cap >= 1.1 * g_last_cut_cap && total >= 0.75 * g_total_cap && inflated == 0 && !blocks) {
        // With per-player rates the point moves up to where it ran clean, it isn't forgotten: joiners are held to the
        // room on their own connections, and forgotten, the next raise was the unknown x1.25 one past the upload (model
        // fresh server, 420 KB/s: 450 -> 562, cut to 330, six times in a wave, ~50 s each). With one global rate the fast
        // regrowth is right (12 players joining a fresh 1.1 MB/s server: 118 s that way, 154 s with the point kept).
        if (++g_clean_past_cut >= 10) g_last_cut_cap = g_per_player_now ? g_total_cap : 0, g_clean_past_cut = 0;
    } else {
        g_clean_past_cut = 0;
    }
    // Grows only while it has players in the game to protect: with everyone loading nothing reads as full, and it drifted
    // far over the upload before the first player was in.
    if (g_total_cap > 0 && total >= 0.75 * g_total_cap && g_playing > 0) {
        // Under the cap it last overran at: up every 3 clean windows. At or past it: every 10, so a busy upload is
        // probed about every 30 s instead of every 10 (a probe that overruns bumps every player's ping once).
        // No overrun point known and nothing queued anywhere (no ping over its minimum, nothing refused): the cap is all
        // that holds the players back, x1.25 every 2 windows until the upload says where it ends.
        const bool unknown = g_last_cut_cap <= 0 && inflated == 0 && !blocks;
        // Past it: every 10 windows, or every 5 when pings show a forming queue (the raise is then undone cheaply).
        const bool past = g_total_cap >= 0.95 * g_last_cut_cap;
        const int need = unknown ? 2 : !past ? 3 : 10;
        const double step = g_total_cap < 0.85 * g_last_cut_cap ? 1.15 : 1.05;
        if (++g_clean_windows >= need) {
            const double old = g_total_cap;
            g_good_cap = std::max(g_good_cap, old); // ran clean at this cap
            if (past && !unknown && typical_ms >= 0) g_probe_from = old, g_probe_window = g_window_no;
            // Far under a cap that ran clean before (it was cut while something else used the link): back quickly.
            g_total_cap = unknown                         ? g_total_cap * 1.25
                          : g_total_cap < 0.7 * g_good_cap ? std::min(g_good_cap, g_total_cap * 1.25)
                          : step > 1.05                    ? std::min(0.9 * g_last_cut_cap, g_total_cap * step)
                                                           : g_total_cap * 1.05;
            g_clean_windows = 0;
            const ULONGLONG now = GetTickCount64();
            if (now - g_last_raise_log >= 30000) {
                swlog("net: upload keeps up: total cap %.0f -> %.0f KB/s", old / 1024, g_total_cap / 1024);
                g_last_raise_log = now;
            }
            save_total(g_total_cap);
        }
    } else {
        g_clean_windows = 0;
    }
}

// The lowest ping this peer had in the last minute (0: not enough samples yet).
int ping_floor_minute(const Peer& p)
{
    if (p.ping_n < 5) return 0;
    int m = INT_MAX;
    for (int i = 0; i < p.ping_n; i++)
        if (p.ping_hist[i] > 0) m = std::min(m, p.ping_hist[i]);
    return m == INT_MAX ? 0 : m;
}

int ping_floor(const Peer& p)
{
    const int m = ping_floor_minute(p);
    return m > 0 && p.floor_hold > 0 ? std::min(m, p.floor_hold) : m;
}

double best_bw(const Peer& p)
{
    double m = 0;
    for (double b : p.bw) m = std::max(m, b);
    return m;
}

// A 1 s window is complete: pick the rate for the next one.
void save_capacity(double bw, bool measured);

void end_window()
{
    int busy = 0, counted = 0;
    bool kept_up = true, probe_ok = true, all_through = true;
    double bw = 1e18;
    if (g_applied_n > 0) g_window_rate = g_applied_sum / g_applied_n;
    g_steady_windows = g_prev_window_rate > 0 && std::abs(g_window_rate - g_prev_window_rate) < 0.1 * g_prev_window_rate
                           ? g_steady_windows + 1
                           : 0;
    g_prev_window_rate = g_window_rate;
    g_applied_sum = 0;
    g_applied_n = 0;
    double total = 0, idle = 0;         // wire bytes/s (Steam's out_bytes; what got delivered if Steam has none)
    double playing_wire = 0, idle_play = 0; // the players in the game: all their load / the idle ones' (tick updates)
    int play_over = -1;
    double idle_got = 0, factor_wire = 0, factor_got = 0; // idle peers' delivery (tick updates); wire / delivered
    int idle_n = 0;
    int peers = 0, with_ping = 0, inflated = 0, worst_ms = 0, over_sum = 0, playing = 0, inflated_any = 0;
    int overs[kMaxPeers];
    int n_over = 0;
    std::vector<PlayerOver> player_over;
    const bool upload_bound =
        g_upload_control && g_sharing_peers >= 2 && g_total_cap > 0 && g_last_total >= 0.8 * g_total_cap;
    const bool capped = g_window_capped || upload_bound;
    const bool shared = g_upload_control && (g_shared_congested || loading_busy_recent() >= 2);
    g_window_capped = false;
    bool slow_under_share = false;
    for (Peer& p : g_peers) {
        if (!p.used || !p.live || p.win_ticks == 0) continue;
        p.d_last = p.win_dt > 0 ? p.win_delivered / p.win_dt : 0;
        // Backlogged for most of the window: what got delivered while busy is what the path carries at this rate.
        bool was_busy = p.win_busy_ticks * 2 > p.win_ticks;
        bool loading, world_now, slot_wait;
        {
            std::lock_guard lock(g_mutex);
            slot_wait = p.world_waiting && !p.world_active;
            // Just connected and no world yet: joining too (the world follows the handshake within seconds).
            loading = p.world_loading || p.mod_phase || (!p.world_done && p.live_since && GetTickCount64() - p.live_since < 30000);
            world_now = p.world_loading;
        }
        const bool metered = world_now && g_join_rate_bps.load(std::memory_order_relaxed) > 0;
        // What this peer took of the upload: Steam's wire figure, but no more than what got through (at the wire
        // factor). Steam counts what the socket took, and a deep buffer takes more than the upload carries while it
        // fills: counted as such, the cap grew past the upload (model churn: 3 players at 512 KB/s each on 1100).
        // Never less than what got through: Steam's figure for a new connection lags (live: two joining players read
        // 1 KB/s together, and that became the cap's overrun point).
        const double wire =
            p.st.out_bytes > 0 ? std::clamp(double(p.st.out_bytes), p.d_last, p.d_last * std::max(1.0, g_wire_factor)) : p.d_last;
        total += wire;
        if (p.d_last >= 1024) peers++; // getting something: a connection that shares the upload
        // The players in the game's own load; joiners count as load for the share (they use the cap too).
        if (!loading) playing_wire += wire;
        if (!was_busy || metered) idle += wire;
        if (!was_busy && !loading) idle_got += p.d_last, idle_n++, idle_play += wire;
        const bool bulk = !p.win_own_changed && (p.d_last >= 32 * 1024 || (p.own_rate > 0 && was_busy && p.d_last >= 4 * 1024));
        if (!p.win_stalled && bulk && p.st.out_bytes > 0) factor_wire += p.st.out_bytes, factor_got += p.d_last;
        if (!loading) playing++;
        if (p.st.ping > 0) {
            const int floor = ping_floor(p);
            // While its world loads, the queue it waits behind is its own download: only a lower ping enters its history,
            // so it starts playing with the minimum it had before (not a loading queue as its "minimum").
            if (!loading || floor == 0 || p.st.ping < floor) {
                p.ping_hist[p.ping_next] = p.st.ping;
                p.ping_next = (p.ping_next + 1) % kPingWindows;
                p.ping_n = std::min(p.ping_n + 1, kPingWindows);
                if (const int m = ping_floor_minute(p); m > 0)
                    p.floor_hold = busy_recent() == 0 || p.floor_hold == 0 ? m : std::min(p.floor_hold, m);
            }
            if (floor > 0 && !p.win_stalled && p.st.ping - floor > std::max(kInflateMinMs, floor / 2)) inflated_any++;
            if (floor > 0 && !p.win_stalled && !loading) play_over = std::max(play_over, std::max(0, p.st.ping - floor));
            if (floor > 0 && !p.win_stalled && !loading) {
                int32_t type = 0;
                uint64_t steam_id = 0;
                memcpy(&type, p.id, sizeof type);
                memcpy(&steam_id, p.id + 8, sizeof steam_id);
                if (type == 16 && steam_id) player_over.push_back({steam_id, std::max(0, p.st.ping - floor)}); // a SteamID
            }
            if (floor > 0 && !p.win_stalled && !loading) {
                with_ping++;
                const int over = p.st.ping - floor;
                if (n_over < kMaxPeers) overs[n_over++] = std::max(0, over);
                if (over > std::max(kInflateMinMs, floor / 2)) inflated++, worst_ms = std::max(worst_ms, over), over_sum += over;
            }
        }
        if (metered || slot_wait || p.win_own) was_busy = false;
        if (was_busy && p.win_stalled) {
            busy++; // a peer that stopped answering says nothing about the path: hold
            p.skipped_stalled++;
        } else if (was_busy && !p.last_tick_busy) {
            busy++; // the backlog drained inside the window: its delivery includes the drain, hold
            p.skipped_drain++;
        } else if (was_busy) {
            busy++;
            double d = p.win_busy_dt > 0 ? p.win_busy_delivered / p.win_busy_dt : 0;
            bool full = d >= 0.8 * g_window_rate;
            // Only tick updates queued (a few KB, nothing held back): the peer got what it had to send. Such a window
            // can show the path keeps up, never that it is slow. Counting it was a loop: at a low rate the tick stream
            // keeps every queue non-empty, every idle peer "delivers" ~25 KB/s, and that set the rate, down to the
            // 32 KB/s floor, where it stayed (a dedicated server's log: twice in 16 minutes).
            const bool app_limited = p.win_held == 0 && p.win_max_queued < std::max<int64_t>(16 * 1024, int64_t(0.2 * g_window_rate));
            if (capped && d < 0.75 * g_window_rate && !app_limited) {
                if (++p.under_share >= 2) slow_under_share = true;
            } else {
                p.under_share = 0;
            }
            const bool share_only = (capped && (d >= 0.75 * g_window_rate || p.under_share < 2)) || (app_limited && !full);
            // A transfer's first window (after an idle one) may still be ramping up: it can only say "kept up".
            if ((!p.warm || full) && !share_only) {
                counted++;
                p.bw[p.bw_next] = d;
                p.bw_next = (p.bw_next + 1) % kBwWindows;
                bw = std::min(bw, best_bw(p));
                kept_up = kept_up && full;
                probe_ok = probe_ok && d >= 0.9 * g_window_rate;
                all_through = all_through && d >= 0.95 * g_window_rate;
            }
        }
        p.warm = !was_busy || p.win_stalled; // after a stall, the first window back may still be ramping up
        p.win_stalled = false;
        p.win_delivered = p.win_dt = p.win_busy_delivered = p.win_busy_dt = 0;
        p.win_ticks = p.win_busy_ticks = 0;
        p.win_held = 0;
        p.win_own = false;
        p.win_own_changed = false;
        p.win_max_queued = 0;
    }
    g_tick_hist[g_tick_next] = idle_n > 0 ? idle_got / idle_n : 0;
    g_tick_next = (g_tick_next + 1) % 30;
    g_playing = playing;
    g_playing_wire = playing_wire;
    g_play_over_ms = play_over;
    g_play_over_pub.store(play_over, std::memory_order_relaxed);
    {
        std::lock_guard lock(g_player_over_mu);
        g_player_over.swap(player_over);
        g_player_over_at = GetTickCount64();
    }
    g_idle_play = idle_play;
    // One player in the game: its own ping says it. With -1 there, a raise of the cap past the upload was never a probe
    // and never undone; joiners paced at the room overfilled the upload until the end of a wave (model rejoin wave: the
    // room swung 142 <-> 218 KB/s every 5 s for 2 minutes, the world moving at 68 KB/s instead of ~95).
    int typical = -1;
    if (n_over >= 1) {
        std::nth_element(overs, overs + n_over / 2, overs + n_over);
        typical = overs[n_over / 2];
    }
    upload_window(total, idle, peers, with_ping, inflated, worst_ms, inflated ? over_sum / inflated : 0,
                  factor_got > 0 ? factor_wire / factor_got : -1, typical, inflated_any);
    if (busy > 0 && counted == 0) { // only warm-up / stalled / drain windows: hold
        g_idle_windows = 0;
        g_window_rate = g_applied;
        return;
    }
    if (busy == 0) {
        // Nothing queued: hold the rate. After a long pause the path may have changed, so the next
        // transfer probes upward again (gently, from the current rate).
        ++g_idle_windows;
        if ((g_peer_left || g_idle_windows == 30) && g_rate < g_session_start * 0.98) {
            const char* why = g_peer_left ? "a player left" : "30 s idle";
            g_mode = Mode::startup;
            g_phase = 0;
            for (Peer& q : g_peers) memset(q.bw, 0, sizeof q.bw), q.bw_next = 0;
            apply_rate(g_session_start, why);
            g_window_rate = g_applied;
            g_peer_left = false;
            return;
        }
        g_peer_left = false;
        if (g_idle_windows == 30 && g_mode == Mode::cruise) g_mode = Mode::probe_up;
        g_window_rate = g_applied;
        return;
    }
    g_idle_windows = 0;
    // The upload all peers share was full: what each one got says nothing about its own path, hold. Capped by the
    // share: the same, unless a peer got well under its share (its path is slower than even that).
    if (g_draining || (capped && !slow_under_share)) {
        g_window_rate = g_applied;
        return;
    }
    if (g_mode != Mode::cruise) {
        if (kept_up) {
            if (g_mode == Mode::startup && !all_through) g_mode = Mode::probe_up;
            apply_rate(g_rate * (g_mode == Mode::startup ? 2.0 : 1.25), "delivery keeps up");
        } else {
            if (shared) { // each player's slice of a full shared upload, not its path
                g_window_rate = g_applied;
                return;
            }
            g_mode = Mode::cruise;
            g_phase = 1;
            apply_rate(bw * kCruiseGain[g_phase], "delivery fell behind, rate = measured capacity");
        }
    } else if (kCruiseGain[g_phase] > 1 && probe_ok && !capped) {
        g_mode = Mode::probe_up;
        apply_rate(g_rate * 1.25, "probe delivered in full");
    } else {
        g_phase = (g_phase + 1) % kCruisePhases;
        if (!shared || bw * kCruiseGain[g_phase] >= g_rate) apply_rate(bw * kCruiseGain[g_phase], nullptr);
    }
    if (bw < 1e17 && g_mode == Mode::cruise && !capped) save_capacity(bw, true);
    g_window_rate = g_applied;
}

// The capacity the controller settled on, for the next session's start (this mod's status.ini, [rate]).
constexpr double kMaxRememberedStart = 2048 * 1024.0;
ULONGLONG g_last_save = 0;
double g_saved_kb = 0;

std::wstring status_ini() { return std::wstring(mod_dir()) + L"\\status.ini"; }

void save_capacity(double bw, bool measured)
{
    ULONGLONG now = GetTickCount64();
    double kb = bw / 1024;
    if (!measured && kb <= g_saved_kb) return; // a lower bound only ever raises it
    if (g_last_save && now - g_last_save < 30000 && measured) return;
    if (std::abs(kb - g_saved_kb) < g_saved_kb * 0.1) return;
    g_last_save = now;
    g_saved_kb = kb;
    wchar_t v[32];
    swprintf(v, 32, L"%d", static_cast<int>(kb));
    WritePrivateProfileStringW(L"rate", L"capacity_kb", v, status_ini().c_str());
}

// The upload cap for all peers together, for the next session ([rate] total_kb): written when it moved 10%, at most
// every 30 s.
ULONGLONG g_last_total_save = 0;
double g_saved_total_kb = 0;

void save_total(double cap)
{
    const ULONGLONG now = GetTickCount64();
    const double kb = cap / 1024;
    if (g_last_total_save && now - g_last_total_save < 30000) return;
    if (g_saved_total_kb > 0 && std::abs(kb - g_saved_total_kb) < g_saved_total_kb * 0.1) return;
    g_last_total_save = now;
    g_saved_total_kb = kb;
    wchar_t v[32];
    swprintf(v, 32, L"%d", static_cast<int>(kb));
    WritePrivateProfileStringW(L"rate", L"total_kb", v, status_ini().c_str());
}

double start_total()
{
    if (!g_upload_control) return 0;
    if (g_total_fixed > 0) return g_total_fixed;
    g_saved_total_kb = GetPrivateProfileIntW(L"rate", L"total_kb", 0, status_ini().c_str());
    g_good_cap = g_saved_total_kb * 1024;
    return g_saved_total_kb > 0 ? std::max(kMinTotal, 0.9 * g_saved_total_kb * 1024) : 0;
}

// max(start_rate_kb, 0.75 x the remembered capacity), at most 2 MB/s and inside min..max.
double start_rate(double& remembered)
{
    remembered = GetPrivateProfileIntW(L"rate", L"capacity_kb", 0, status_ini().c_str()) * 1024.0;
    g_saved_kb = remembered / 1024;
    double r = std::max(g_start_rate, std::min(0.75 * remembered, kMaxRememberedStart));
    return std::clamp(r, g_min_rate, g_max_rate);
}

void tick(double dt)
{
    int busy_now = 0, lbusy_now = 0;
    for (int i = 0; i < kMaxPeers; i++) {
        Peer& p = g_peers[i];
        uint64_t added;
        uint32_t held;
        int64_t ch0_last;
        bool world_wait = false, loading_t = false, mod_phase = false;
        uint8_t id[kIdentitySize];
        {
            std::lock_guard lock(g_mutex); // a send may be reusing this slot for a new peer
            if (!p.used) continue;
            added = p.added;
            held = p.held;
            ch0_last = p.ch0_last;
            world_wait = p.world_waiting && !p.world_active;
            if (p.mod_phase && GetTickCount64() - p.mod_phase_at > 300000) p.mod_phase = false; // a download over 5 min: given up on
            mod_phase = p.mod_phase;
            loading_t = p.world_loading || mod_phase || (!p.world_done && p.live_since && GetTickCount64() - p.live_since < 30000);
            p.added = 0;
            p.held = 0;
            memcpy(id, p.id, kIdentitySize);
        }
        RealTimeStatus st{};
        alignas(8) uint8_t info[kInfoSize] = {};
        int state = g_get_info(g_msgs, id, info, &st);
        if (state == kStateConnected) find_conn(p, i, id, info);
        const bool was_live = p.live;
        p.live = state > 0 && state < 4; // connecting / finding route / connected
        p.ticked = true;
        if (p.live && !was_live) {
            std::lock_guard lock(g_mutex);
            p.live_since = GetTickCount64();
            p.world_done = false;
            p.fw_announce_first = p.fw_announce_last = 0, p.ch15_logged = false; // a new connection: announce again
            mc_new_connection(p.id);
        }
        if (!p.live) {
            if (was_live) {
                g_peer_left = true; // end_window restores the start rate once everything is idle
                memset(p.bw, 0, sizeof p.bw), p.bw_next = 0;
                p.ping_n = p.ping_next = 0; // a rejoin may take another route: its minimum starts over
                p.floor_hold = 0;
                p.warm = true;
            }
            p.have_last = p.in_transfer = false;
            {
                std::lock_guard lock(g_mutex);
                p.world_active = p.world_waiting = p.world_sent_all = p.world_loading = p.mod_phase = false; // gone: its slot is free
            }
            continue;
        }
        // Channel 0 from this peer (its inputs to the host / the host's ticks) silent for > kGapMs: it stopped
        // answering, and so did its acks. Unknown (no clock, nothing received yet) counts as answering.
        // A player in its mod download sends the game nothing until its world (only its Steam acks): while Steam still has
        // a ping and packets from it, it answers (stalled, every window of a 36 s download went unmeasured and the rate never
        // left its start).
        const bool acking = mod_phase && st.ping > 0 && st.in_packets > 0;
        if (g_now_usec && ch0_last && (g_now_usec(g_utils) - ch0_last) / 1000 > kGapMs && !acking) p.win_stalled = true;
        p.st = st;
        bool acked = p.have_last && st.sent_unacked_reliable < p.last_unacked && st.quality_local >= 0;
        int64_t queued = static_cast<int64_t>(st.pending_reliable) + st.pending_unreliable;
        int64_t outstanding = queued + st.sent_unacked_reliable;
        if (p.have_last) {
            // Unacked bytes up to about one round trip at the current rate are on the wire, not waiting: counting them
            // as outstanding made every transfer's first second look like a slow path (see the top of the file).
            // From the path's own round trip: a ping inflated by a full upload's queue is waiting, not in flight
            // (it read the queued bytes as delivered: 2.1 MB/s "through" a 1.1 MB/s upload).
            const int floor = ping_floor(p);
            const int rtt = floor > 0 && g_upload_control && g_sharing_peers >= 2 ? std::min(st.ping, floor + 50) : st.ping;
            // At the rate this connection is sent at: its own one when it has one (per-player rates), not the global rate.
            const double conn_rate = p.own_rate > 0 ? std::min(p.own_rate, g_window_rate) : g_window_rate;
            double allow = conn_rate * std::clamp(rtt, 0, 1000) / 1000.0 * 1.25;
            auto waiting = [allow](int64_t q, int64_t unacked) { return double(q) + std::max(0.0, double(unacked) - allow); };
            const double raw =
                static_cast<double>(added) - (waiting(queued, st.sent_unacked_reliable) - waiting(p.last_queued, p.last_unacked));
            const double delivered = std::clamp(raw, 0.0, 4 * g_max_rate * dt);
            p.win_delivered += delivered;
            p.win_dt += dt;
            p.win_ticks++;
            // With pacing the backlog waits in the game's queues, so held sends count as busy too.
            p.last_tick_busy = st.pending_reliable > 0 || st.pending_unreliable > 0 || held > 0;
            p.win_held += held;
            p.win_max_queued = std::max(p.win_max_queued, queued);
            // For the share: a real backlog (a stray tick update queued at the sample isn't one), not a frozen peer.
            // A joiner waiting for a join slot holds its world back on purpose: not a share of the upload.
            // A loading player is metered on its own (meter_world_locked): it counts there, not in the share.
            const bool backlog = held > 0 || queued >= 16 * 1024;
            if (!p.win_stalled && !loading_t && !(world_wait && queued < 16 * 1024) && backlog) busy_now++;
            if (loading_t && backlog && !(world_wait && queued < 16 * 1024)) lbusy_now++;
            p.loading_now = loading_t;
            p.join_busy = loading_t && backlog;
            if (p.own_rate > 0 && p.own_rate < g_rate * 0.98) p.win_own = true;
            p.share_busy = !loading_t && !p.win_stalled && backlog;
            {
                std::lock_guard lock(g_mutex);
                const ULONGLONG now_ms = GetTickCount64();
                if (!p.world_sent_all) p.world_all_at = 0, p.world_added_after = 0;
                else if (!p.world_all_at) p.world_all_at = now_ms, p.world_added_after = 0;
                else p.world_added_after += added;
                // Through: Steam's queue nearly empty, or no more in it than what came after the world (one queue per
                // peer, in order: the world itself is out). Vehicle and addon data right after a world kept Steam's
                // queue up, and the slot taken until that transfer ended too. A fixed 5 s after the last piece was
                // wrong the other way: with nobody in the game a whole world goes into Steam's queue at once, and every
                // joiner of a wave counted as in the game 5 s later with its world still queued (their downloads then
                // shared the upload as players' downloads, at a fraction of Steam's rate).
                // And not while the joiner's own data after the world (the game's queued tick updates) is still held.
                const bool catching_up = p.catchup_held_at && now_ms - p.catchup_held_at < 1000;
                if (p.world_sent_all && !catching_up && (st.pending_reliable < 64 * 1024 || now_ms - p.world_all_at > 60000)) {
                    p.world_active = false; // the next joiner's turn
                    p.world_waiting = false, p.world_loading = false, p.world_done = true;
                    if (p.catchup_paced) { // once (this runs on every check while it stays in)
                        swlog("net peer%d: in the game; its catch-up after the world went at %.0fx the live rate (%llu sends held for it)", i + 1,
                              g_catchup_multiple, static_cast<unsigned long long>(p.catchup_paced));
                        p.catchup_paced = 0;
                    }
                }
                // A slot holder that sent nothing for 30 s (its game stalled) lets the others go first.
                if (p.world_active && p.world_piece_at && now_ms - p.world_piece_at > 30000) p.world_active = false;
            }
            if (p.last_tick_busy) {
                p.win_busy_ticks++;
                p.win_busy_delivered += delivered;
                p.win_busy_dt += dt;
            }
            // Unclamped: over a whole transfer the queue terms cancel out, so the sum is what actually got through
            // (clamping a tick where the queue grew faster than the game added counted its later drain twice).
            if (p.in_transfer) {
                p.xfer_bytes += raw;
                p.xfer_time += dt;
            }
        }
        p.have_last = true;
        p.last_outstanding = outstanding;
        p.last_queued = queued;
        {
            std::lock_guard lock(g_mutex);
            p.world_queued_since = 0; // Steam's queue just read: it holds what was handed to it
        }
        if (acked) {
            std::lock_guard lock(g_mutex);
            p.inbound_at = GetTickCount64();
        }
        p.last_unacked = st.sent_unacked_reliable;
        p.held_window += held;
        // Transfer summary: from a backlog of >= 128 KB (or sends held back) until it is (nearly) all delivered.
        if (!p.in_transfer && (outstanding >= 128 * 1024 || held > 0)) {
            p.in_transfer = true;
            p.xfer_bytes = p.xfer_time = 0;
        } else if (p.in_transfer && outstanding < 8 * 1024 && held == 0) {
            p.in_transfer = false;
            if (p.xfer_time > 0.5) {
                const double goodput = p.xfer_bytes / p.xfer_time;
                swlog("net peer%d: transfer done: %.0f KB in %.1f s = %.0f KB/s (send rate now %.0f KB/s, %.2fx that)", i + 1,
                      p.xfer_bytes / 1024, p.xfer_time, goodput / 1024, g_applied / 1024, goodput > 0 ? g_applied / goodput : 0.0);
                // What a whole transfer delivered is a true lower bound of the path (no in-flight guess in it).
                // Not an upper bound: a transfer still ramping up (a join at 200+ ms) gets through less than the path
                // carries, and capping the rate to it lost the path (rate_control_test, 216 ms / 3000 KB/s).
                if (p.xfer_bytes >= 512 * 1024 && p.xfer_time >= 1.0) save_capacity(goodput, false);
            }
        }
    }
    // The share follows the busy peers at once: when a spawn makes all of them busy, each one's rate drops in this
    // tick instead of after the next window has overrun the upload.
    g_busy_hist[g_busy_next] = busy_now;
    g_busy_next = (g_busy_next + 1) % kBusyTicks;
    g_lbusy_hist[g_lbusy_next] = lbusy_now;
    g_lbusy_next = (g_lbusy_next + 1) % 15;
    push_rate(nullptr);
    g_applied_sum += g_applied;
    g_applied_n++;
}

// The largest send queue Steam reports among the connected peers (ms; -1 none), for correction_rate.cpp, and among
// the peers in the game, for pacing.cpp (a joining player's queue holds the world snapshot). Stats thread.
std::atomic<int> g_queue_ms{-1}, g_queue_playing_ms{-1};
void update_queue()
{
    int worst = -1, playing = -1;
    for (int i = 0; i < kMaxPeers; i++) {
        uint8_t id[kIdentitySize];
        {
            std::lock_guard lock(g_mutex);
            if (!g_peers[i].used) continue;
            memcpy(id, g_peers[i].id, kIdentitySize);
        }
        RealTimeStatus st{};
        if (g_get_info(g_msgs, id, nullptr, &st) != kStateConnected) continue;
        int q = static_cast<int>(std::min<long long>(st.queue_time_usec / 1000, 1000000));
        worst = std::max(worst, q);
        if (dup_enabled() && dup_peer_reporting(id, 2000)) playing = std::max(playing, q); // g_mutex not held here
    }
    // A full upload queues outside Steam (Windows, the router), where Steam's own queue doesn't show it: vehicle
    // corrections back off on how far pings rose instead (correction_rate.cpp). Host pacing keeps Steam's queue only.
    const int inflation = g_inflation_ms.load(std::memory_order_relaxed);
    if (worst >= 0 && inflation > worst) worst = inflation;
    g_queue_ms.store(worst, std::memory_order_relaxed);
    g_queue_playing_ms.store(playing, std::memory_order_relaxed);
}

void log_status()
{
    for (int i = 0; i < kMaxPeers; i++) {
        Peer& p = g_peers[i];
        if (!p.used || !p.live) continue;
        const RealTimeStatus& st = p.st;
        uint32_t held = p.held_window;
        p.held_window = 0;
        const uint32_t stalled = p.skipped_stalled, drained = p.skipped_drain;
        p.skipped_stalled = p.skipped_drain = 0;
        // quiet when idle
        if (st.pending_reliable == 0 && st.pending_unreliable == 0 && st.sent_unacked_reliable < 16 * 1024 && held == 0 &&
            !stalled && !drained)
            continue;
        char cap[128] = "";
        if (g_total_cap > 0)
            snprintf(cap, sizeof cap, "  upload cap %.0f KB/s for all (%d busy, own rate %.0f, wire %.2fx the rate)",
                     g_total_cap / 1024, busy_recent(), g_rate / 1024, g_wire_factor);
        swlog("net peer%d: rate %.0f KB/s (%s, Steam reports %d)  delivered %.0f KB/s (best %.0f)  wire %.0f KB/s  "
              "backlog %d KB + %d KB unreliable + %d KB unacked  ping %d ms (minimum %d)  quality %.2f/%.2f  bulk sends held %u (ticks first)  "
              "windows not measured: %u peer silent, %u queue drained%s",
              i + 1, g_applied / 1024, mode_name(g_mode), st.send_rate / 1024, p.d_last / 1024, best_bw(p) / 1024,
              st.out_bytes / 1024, st.pending_reliable / 1024, st.pending_unreliable / 1024, st.sent_unacked_reliable / 1024, st.ping,
              ping_floor(p), st.quality_local, st.quality_remote, held, stalled, drained, cap);
    }
}

// "net gap": the moment channel 0 from a player goes silent for more than kGapMs (host -> player: the host's tick
// updates; player -> host: its inputs), what Steam says about the connection right then, and again when it resumes.
// The 5 s lines average a stall away; this is the state during it. At most one report per peer per 5 s.
void log_gaps()
{
    if (!g_now_usec) return;
    int64_t now = g_now_usec(g_utils);
    for (int i = 0; i < kMaxPeers; i++) {
        Peer& p = g_peers[i];
        int64_t silent_ms = 0, ended_ms = 0;
        bool report_now = false;
        {
            std::lock_guard lock(g_mutex);
            if (!p.used || !p.ch0_last) continue;
            silent_ms = (now - p.ch0_last) / 1000;
            ended_ms = p.gap_ended_ms;
            p.gap_ended_ms = 0;
            if (ended_ms) p.gap_logged = false;
            report_now = silent_ms > kGapMs && !p.gap_logged;
            if (!report_now && !ended_ms) continue;
            ULONGLONG t = GetTickCount64();
            if (report_now && t - p.gap_last_log < 5000) {
                p.gaps_suppressed++;
                p.gap_logged = true;
                continue;
            }
            if (report_now) p.gap_logged = true, p.gap_last_log = t;
        }
        if (!report_now) {
            if (ended_ms > kGapMs) swlog("net gap peer%d: channel 0 resumed after %lld ms", i + 1, static_cast<long long>(ended_ms));
            continue;
        }
        RealTimeStatus st{};
        int state = g_get_info(g_msgs, p.id, nullptr, &st);
        swlog("net gap peer%d: nothing on channel 0 for %lld ms (%s); Steam now: state %d, ping %d ms, quality %.2f local / %.2f "
              "remote, out %.0f pkt/s %.1f KB/s, in %.0f pkt/s %.1f KB/s, waiting %d KB reliable + %d KB unreliable, %d KB "
              "unacked, queue %.0f ms%s",
              i + 1, static_cast<long long>(silent_ms), dup_enabled() ? "redundant copies on" : "no redundant copies", state,
              st.ping, st.quality_local, st.quality_remote, st.out_packets, st.out_bytes / 1024, st.in_packets, st.in_bytes / 1024,
              st.pending_reliable / 1024, st.pending_unreliable / 1024, st.sent_unacked_reliable / 1024,
              double(st.queue_time_usec) / 1000.0,
              p.gaps_suppressed ? (" (" + std::to_string(p.gaps_suppressed) + " more gaps in the last 5 s)").c_str() : "");
        p.gaps_suppressed = 0;
    }
}

// Per player and channel, both ways, every 5 s (channels with traffic only).
void log_channels()
{
    if (!g_log_channels) return;
    std::lock_guard lock(g_mutex);
    for (int i = 0; i < kMaxPeers; i++) {
        Peer& p = g_peers[i];
        if (!p.used) continue;
        std::string out, in;
        char b[96];
        for (int c = 0; c < 16; c++) {
            if (p.out_n[c]) snprintf(b, sizeof b, " ch%d %u/%.0f KB", c, p.out_n[c], p.out_b[c] / 1024.0), out += b;
            if (p.in_n[c]) snprintf(b, sizeof b, " ch%d %u/%.0f KB", c, p.in_n[c], p.in_b[c] / 1024.0), in += b;
        }
        if (out.empty() && in.empty()) continue;
        swlog("net channels 5s peer%d: sent%s | received%s | ch0 arrivals: longest gap %.0f ms, %u gaps over 100 ms", i + 1,
              out.empty() ? " -" : out.c_str(), in.empty() ? " -" : in.c_str(), p.ch0_gap / 1000.0, p.ch0_gaps100);
        memset(p.out_n, 0, sizeof p.out_n), memset(p.in_n, 0, sizeof p.in_n);
        memset(p.out_b, 0, sizeof p.out_b), memset(p.in_b, 0, sizeof p.in_b);
        p.ch0_gap = 0;
        p.ch0_gaps100 = 0;
    }
}

void log_config(GetConfigValue_t get_cfg, const char* when)
{
    struct Item {
        int id;
        const char* name;
    } items[] = {{kCfgSendBufferSize, "SendBufferSize"}, {kCfgRecvBufferSize, "RecvBufferSize"},
                 {kCfgRecvMaxMessageSize, "RecvMaxMessageSize"}, {kCfgRecvBufferMessages, "RecvBufferMessages"},
                 {kCfgSendRateMin, "SendRateMin"}, {kCfgSendRateMax, "SendRateMax"}, {kCfgNagleTime, "NagleTime"},
                 {kCfgMtuPacketSize, "MTU_PacketSize"},
                 {kCfgIceEnable, "P2P_ICE_Enable"}, {kCfgIcePenalty, "P2P_ICE_Penalty"}, {kCfgSdrPenalty, "P2P_SDR_Penalty"}};
    std::string line;
    for (const Item& it : items) {
        int32_t value = 0;
        int type = 0;
        size_t size = sizeof(value);
        int r = get_cfg(g_utils, it.id, kScopeGlobal, 0, &type, &value, &size);
        char buf[96];
        if (r > 0) snprintf(buf, sizeof(buf), " %s=%d", it.name, value);
        else snprintf(buf, sizeof(buf), " %s=?(%d)", it.name, r);
        line += buf;
    }
    swlog("net: Steam config (%s):%s", when, line.c_str());
}

// Steam's debug output (its own threads): "steam: [level] text", at most 30 lines a minute.
bool g_steam_log_on = false;
void steam_output(int type, const char* msg)
{
    // Windows refused one of Steam's packets: its send buffer is full, the upload can't keep up (upload_window).
    if (msg && strstr(msg, "WSASendTo") && (strstr(msg, "0x2733") || strstr(msg, "could not be completed immediately")))
        g_would_block.fetch_add(1, std::memory_order_relaxed);
    static std::atomic<ULONGLONG> minute{0};
    static std::atomic<int> lines{0}, dropped{0};
    ULONGLONG m = GetTickCount64() / 60000;
    if (minute.exchange(m) != m) {
        int d = dropped.exchange(0);
        lines = 0;
        if (d) swlog("steam: (%d more lines in the last minute not logged)", d);
    }
    if (lines.fetch_add(1) >= 30) {
        dropped++;
        return;
    }
    swlog("steam: [%d] %s", type, msg ? msg : "");
}

SRWLOCK g_round = SRWLOCK_INIT;
volatile LONG g_stopped = 0;
using Shutdown_t = void (*)();
Shutdown_t g_orig_shutdown;

struct SteamRound {
    bool active;
    SteamRound() { AcquireSRWLockExclusive(&g_round); active = InterlockedCompareExchange(&g_stopped, 0, 0) == 0; }
    ~SteamRound() { ReleaseSRWLockExclusive(&g_round); }
};

// join_status.cpp's js_poll, from this thread inside a round: the Steam session state with that identity (0 none,
// 1 connecting, 2 finding route, 3 connected, 4 closed by peer, 5 problem detected locally), -1 not known.
int session_state_for_join(const void* identity)
{
    if (!g_get_info || !g_msgs) return -1;
    RealTimeStatus st{};
    return g_get_info(g_msgs, identity, nullptr, &st);
}

void stop_net_thread()
{
    InterlockedExchange(&g_stopped, 1);
    AcquireSRWLockExclusive(&g_round); // a round in progress finishes; later ones see g_stopped
    ReleaseSRWLockExclusive(&g_round);
}

void shutdown_detour()
{
    stop_net_thread();
    g_orig_shutdown();
}

void report_no_steam(int minutes, HMODULE api)
{
    const bool context = api && steam_context_ready(api);
    swlog("net: NO Steam networking after %d min (steam_api64 %s, Steam %s, messages %s, utils %s): send rate, tick "
          "priority, Steam's warnings and the mod's player channel (redundant updates, backlog reports for host pacing "
          "and the slow-player kick, object push, shared sea state) are off until it comes",
          minutes, api ? "loaded" : "not loaded", context ? "up" : "not up yet", g_msgs ? "found" : "missing",
          g_utils ? "found" : "missing");
    if (dedicated_server())
        mod_status("partly running: no Steam networking after %d min (see this mod's log in logs\\mods)", minutes);
}

DWORD WINAPI net_thread(void*)
{
    HMODULE api = nullptr;
    bool reported = false;
    int i = 0; // half-second rounds waited
    // Steam may still be initialising; wait up to ~2 minutes.
    // A dedicated server's Steam comes up with its world: keep waiting there (and say so every 10 minutes from 2).
    for (; (dedicated_server() || i < 240) && (!g_msgs || !g_utils); i++) {
        if (InterlockedCompareExchange(&g_stopped, 0, 0)) return 0;
        if (!api) api = GetModuleHandleW(L"steam_api64.dll");
        if (api && steam_context_ready(api)) {
            SteamRound round;
            if (!round.active) return 0;
            // Not the flat accessors alone: asked a moment too early, they answer null for the whole session.
            if (!g_msgs) g_msgs = steam_networking_messages(api);
            if (!g_utils) g_utils = steam_networking_utils(api);
        }
        if (g_msgs && g_utils) break;
        if (i >= 240 && (i - 240) % 1200 == 0) {
            report_no_steam(i / 120, api);
            reported = true;
        }
        Sleep(500);
    }
    if (reported && g_msgs && g_utils) {
        swlog("net: Steam networking found after all");
        // Still a fault: this session ran that long without it.
        if (dedicated_server())
            mod_status("partly running: Steam networking only from minute %d on (see this mod's log in logs\\mods)",
                       i / 120);
    }
    if (!g_msgs || !g_utils) {
        swlog("net: Steam networking interfaces not available (api=%p msgs=%p utils=%p) - network fixes off", api, g_msgs,
              g_utils);
        return 0;
    }
    {
    SteamRound initialization;
    if (!initialization.active) return 0;
    g_set_int = reinterpret_cast<SetGlobalInt32_t>(GetProcAddress(api, "SteamAPI_ISteamNetworkingUtils_SetGlobalConfigValueInt32"));
    auto get_cfg = reinterpret_cast<GetConfigValue_t>(GetProcAddress(api, "SteamAPI_ISteamNetworkingUtils_GetConfigValue"));
    g_get_cfg = get_cfg;
    g_set_conn = reinterpret_cast<SetConnInt32_t>(GetProcAddress(api, "SteamAPI_ISteamNetworkingUtils_SetConnectionConfigValueInt32"));
    g_set_cfg = reinterpret_cast<SetConfig_t>(GetProcAddress(api, "SteamAPI_ISteamNetworkingUtils_SetConfigValue"));
    g_conn_info = reinterpret_cast<ConnInfo_t>(GetProcAddress(api, "SteamAPI_ISteamNetworkingSockets_GetConnectionInfo"));
    {
        using Get_t = void*(__cdecl*)();
        auto get = reinterpret_cast<Get_t>(GetProcAddress(api, dedicated_server() ? "SteamAPI_SteamGameServerNetworkingSockets_SteamAPI_v012"
                                                                                  : "SteamAPI_SteamNetworkingSockets_SteamAPI_v012"));
        g_sockets = get ? get() : nullptr;
        swlog("net: per-connection settings %s", g_sockets && g_conn_info && g_set_conn && g_set_cfg ? "available (connections found from "
              "each session's description, checked by identity)" : "unavailable (Steam's sockets interface or exports missing)");
    }
    if (!g_set_int || !get_cfg) {
        swlog("net: Steam config exports missing - network fixes off");
        return 0;
    }
    g_now_usec = reinterpret_cast<GetTimestamp_t>(GetProcAddress(api, "SteamAPI_ISteamNetworkingUtils_GetLocalTimestamp"));
    log_config(get_cfg, "Steam defaults");
    if (g_send_buffer_kb > 0) g_set_int(g_utils, kCfgSendBufferSize, g_send_buffer_kb * 1024);
    if (g_recv_buffer_kb > 0) g_set_int(g_utils, kCfgRecvBufferSize, g_recv_buffer_kb * 1024);
    if (g_nagle_us >= 0) g_set_int(g_utils, kCfgNagleTime, g_nagle_us);
    if (g_mtu > 0)
        swlog("net: Steam packets at most %d bytes (MTU_PacketSize; fits IPv6 / Tailscale paths) %s", g_mtu,
              g_set_int(g_utils, kCfgMtuPacketSize, g_mtu) ? "set" : "FAILED to set");
    if (g_direct) {
        bool ok = g_set_int(g_utils, kCfgIceEnable, kIceEnableAll) && g_set_int(g_utils, kCfgIcePenalty, 0) &&
                  g_set_int(g_utils, kCfgSdrPenalty, g_sdr_penalty);
        swlog("net: direct connections %s (ICE allowed for all peers, relay penalty %d ms); path per peer in \"net path\" lines",
              ok ? "on" : "FAILED to set", g_sdr_penalty);
        using SetStr_t = bool(__cdecl*)(void*, int, const char*);
        auto set_str = reinterpret_cast<SetStr_t>(GetProcAddress(api, "SteamAPI_ISteamNetworkingUtils_SetGlobalConfigValueString"));
        if (g_stun[0] && set_str)
            swlog("net: STUN servers %s: %s", set_str(g_utils, kCfgStunList, g_stun) ? "set" : "FAILED to set", g_stun);
        using DbgFn = void (*)(int, const char*);
        using SetDbg_t = void(__cdecl*)(void*, int, DbgFn);
        auto set_dbg = reinterpret_cast<SetDbg_t>(GetProcAddress(api, "SteamAPI_ISteamNetworkingUtils_SetDebugOutputFunction"));
        if (g_ice_log > 0 && set_dbg) {
            g_set_int(g_utils, kCfgLogP2P, kDbgMsg + std::min(g_ice_log, 2) - 1);
            set_dbg(g_utils, kDbgMsg + std::min(g_ice_log, 2) - 1, &steam_output);
            g_steam_log_on = true;
            swlog("net: Steam P2P/ICE log on (\"steam:\" lines)");
        }
    }
    // Steam's own warnings and errors ("steam: [4] ..."), also without direct connections: timeouts, relay / config
    // fetch failures, its lock held for too long (its service thread stalled). At most 30 lines a minute.
    if (!g_steam_log_on) {
        using DbgFn = void (*)(int, const char*);
        using SetDbg_t = void(__cdecl*)(void*, int, DbgFn);
        auto set_dbg = reinterpret_cast<SetDbg_t>(GetProcAddress(api, "SteamAPI_ISteamNetworkingUtils_SetDebugOutputFunction"));
        if (set_dbg) {
            set_dbg(g_utils, kDbgWarning, &steam_output);
            swlog("net: Steam's warnings go to this log (\"steam:\" lines)");
        }
    }

    if (g_redundancy) {
        dup_init(g_utils, reinterpret_cast<void*>(GetProcAddress(api, "SteamAPI_ISteamNetworkingUtils_AllocateMessage")));
    }
    bool hook_recv = true; // playout arrivals, redundancy, and the latency breakdown
    if (g_rate_control || g_pace_ms > 0 || hook_recv) {
        void** vt = *static_cast<void***>(g_msgs);
        memcpy(g_vtable, vt, sizeof(g_vtable));
        g_orig_send = reinterpret_cast<Send_t>(vt[0]);
        g_get_info = reinterpret_cast<GetSessionInfo_t>(vt[5]);
        g_vtable[0] = reinterpret_cast<void*>(&send_detour);
        g_orig_recv = reinterpret_cast<Receive_t>(vt[1]);
        if (hook_recv) g_vtable[1] = reinterpret_cast<void*>(&recv_detour);
        fw_init(g_utils, reinterpret_cast<void*>(GetProcAddress(api, "SteamAPI_ISteamNetworkingUtils_AllocateMessage")), g_orig_recv,
                g_fast_world);
        mc_init(g_orig_recv, &counted_send);
        jc_init(g_utils, reinterpret_cast<void*>(GetProcAddress(api, "SteamAPI_ISteamNetworkingUtils_AllocateMessage")));
        InterlockedExchangePointer(static_cast<void**>(g_msgs), g_vtable);
        if (g_pace_ms > 0) {
            swlog("net: tick priority on: channels 1..7 wait in the game's queue while Steam holds > %d ms of sending "
                  "(min %lld KB)", g_pace_ms, kPaceMinBytes / 1024);
        }
    }

    if (!g_rate_control) {
        if (g_fixed_rate_kb > 0) {
            g_set_int(g_utils, kCfgSendRateMin, g_fixed_rate_kb * 1024);
            g_set_int(g_utils, kCfgSendRateMax, g_fixed_rate_kb * 1024);
        }
        log_config(get_cfg, "rate_control=0, fixed settings");
        if (!dup_enabled()) return 0;
    } else {
        double remembered = 0;
        g_session_start = start_rate(remembered);
        g_total_cap = start_total();
        apply_rate(g_session_start, "start");
        g_window_rate = g_applied;
        log_config(get_cfg, "after fixes");
        swlog("net: adaptive send rate on: start %.0f KB/s (start_rate_kb %.0f, last measured capacity %.0f KB/s), range %.0f..%.0f KB/s",
              g_rate / 1024, g_start_rate / 1024, remembered / 1024, g_min_rate / 1024, g_max_rate / 1024);
        if (g_join_slots > 0)
            swlog("net: join slots: players joining together get their world %d at a time (join_slots)", g_join_slots);
        if (!g_upload_control)
            swlog("net: upload shared by all players: off (upload_control=0), every connection gets the full rate");
        else if (g_total_fixed > 0)
            swlog("net: upload shared by all players: %.0f KB/s for all together (upload_kb), split between busy players",
                  g_total_fixed / 1024);
        else
            swlog("net: upload shared by all players: measured (players' pings rising together, sends refused); starts %s",
                  g_total_cap > 0 ? ("at the last session's " + std::to_string(int(g_total_cap / 1024)) + " KB/s").c_str()
                                  : "without a cap");
    }

    }
    using clock = std::chrono::steady_clock;
    auto last = clock::now();
    for (int ticks = 1;; ticks++) {
        Sleep(200);
        AcquireSRWLockExclusive(&g_round);
        if (g_stopped) {
            ReleaseSRWLockExclusive(&g_round);
            swlog("net: Steam is shutting down, stats thread stopped");
            return 0;
        }
        auto now = clock::now();
        if (g_rate_control) {
            tick(std::chrono::duration<double>(now - last).count());
            if (ticks % kTicksPerWindow == 0) end_window();
        }
        last = now;
        js_poll(&session_state_for_join); // join status: a failed connection clears its text
        update_queue();
        log_gaps();
        if (ticks % 25 == 0) { // every 5 s
            if (g_rate_control) log_status();
            dup_log_status();
            log_latency();
            log_channels();
            log_compress();
            fw_log_status();
        }
        ReleaseSRWLockExclusive(&g_round);
    }
}

bool install()
{
    const wchar_t* ini = settings_ini();
    g_send_buffer_kb = GetPrivateProfileIntW(L"net", L"send_buffer_kb", 8192, ini);
    g_recv_buffer_kb = GetPrivateProfileIntW(L"net", L"recv_buffer_kb", 8192, ini);
    g_rate_control = GetPrivateProfileIntW(L"net", L"rate_control", 1, ini) != 0;
    g_fixed_rate_kb = GetPrivateProfileIntW(L"net", L"send_rate_kb", 0, ini);
    g_start_rate = GetPrivateProfileIntW(L"net", L"start_rate_kb", 256, ini) * 1024.0;
    g_min_rate = GetPrivateProfileIntW(L"net", L"min_rate_kb", 32, ini) * 1024.0;
    g_max_rate = std::max(g_min_rate, GetPrivateProfileIntW(L"net", L"max_rate_kb", 8192, ini) * 1024.0);
    g_upload_control = GetPrivateProfileIntW(L"net", L"upload_control", 1, ini) != 0;
    g_join_slots = std::clamp(static_cast<int>(GetPrivateProfileIntW(L"net", L"join_slots", 0, ini)), 0, 16);
    g_per_player = GetPrivateProfileIntW(L"net", L"per_player_rate", 1, ini) != 0;
    // Both need the controller's tick (it frees a slot when a world is through) and are part of the shared upload:
    // with upload_control=0 or rate_control=0 everything stays as before.
    if (!g_upload_control || !g_rate_control) g_join_slots = 0;
    g_world_queue_bound = g_upload_control && g_rate_control;
    g_total_fixed = std::max(0, static_cast<int>(GetPrivateProfileIntW(L"net", L"upload_kb", 0, ini))) * 1024.0;
    if (g_total_fixed > 0) g_total_fixed = std::max(g_total_fixed, kMinTotal);
    g_pace_ms = std::max(0, static_cast<int>(GetPrivateProfileIntW(L"net", L"pace_ms", 40, ini)));
    g_catchup_multiple = std::clamp(static_cast<int>(GetPrivateProfileIntW(L"net", L"join_catchup_ticks", 3, ini)), 0, 20);
    g_nagle_us = static_cast<int>(GetPrivateProfileIntW(L"net", L"nagle_us", 0, ini));
    g_mtu = static_cast<int>(GetPrivateProfileIntW(L"net", L"mtu_packet_size", 1200, ini));
    if (g_mtu > 0) g_mtu = std::clamp(g_mtu, 576, 1300);
    g_direct = GetPrivateProfileIntW(L"net", L"direct_connect", 0, ini) != 0;
    g_sdr_penalty = std::clamp(static_cast<int>(GetPrivateProfileIntW(L"net", L"relay_penalty_ms", 10, ini)), 0, 1000);
    g_ice_log = static_cast<int>(GetPrivateProfileIntW(L"net", L"ice_log", 1, ini));
    wchar_t stun[512];
    GetPrivateProfileStringW(L"net", L"stun_servers", L"", stun, 512, ini);
    WideCharToMultiByte(CP_UTF8, 0, stun, -1, g_stun, sizeof g_stun, nullptr, nullptr);
    g_redundancy = GetPrivateProfileIntW(L"net", L"redundancy", 1, ini) != 0;
    g_fast_world = GetPrivateProfileIntW(L"net", L"fast_world", 1, ini) != 0;
    g_mod_download_join = GetPrivateProfileIntW(L"net", L"mod_download_join", 1, ini) != 0;
    g_log_channels = GetPrivateProfileIntW(L"mp", L"channels", 1, ini) != 0;
    g_measure_compress = GetPrivateProfileIntW(L"measure", L"tick_compress", 1, ini) != 0;
    if (g_rate_control && g_fixed_rate_kb > 0) {
        swlog("net: send_rate_kb=%d ignored: the adaptive rate replaces it (rate_control=0 for a fixed rate)", g_fixed_rate_kb);
    }
    if (!hook_api(L"steam_api64.dll", steam_shutdown_export(), reinterpret_cast<void*>(&shutdown_detour),
                  reinterpret_cast<void**>(&g_orig_shutdown))) {
        swlog("net: couldn't hook %s; the stats thread may still call Steam during exit", steam_shutdown_export());
    }
    // Steam may not be ready yet; the rest happens on a background thread.
    HANDLE t = CreateThread(nullptr, 0, net_thread, nullptr, 0, nullptr);
    if (!t) return false;
    CloseHandle(t);
    return true;
}

HookRegistrar reg{{"Steam send buffer / adaptive send rate", false, &install}};

} // namespace

uint64_t net_bulk_received() { return g_bulk_in.load(std::memory_order_relaxed); }
int net_send_queue_ms() { return g_queue_ms.load(std::memory_order_relaxed); }
int net_send_queue_playing_ms() { return g_queue_playing_ms.load(std::memory_order_relaxed); }
int net_play_over_ms() { return g_play_over_pub.load(std::memory_order_relaxed); }
int net_peer_silent_ms(uint64_t steam_id)
{
    std::lock_guard lock(g_mutex);
    for (const Peer& p : g_peers) {
        int32_t type = 0;
        uint64_t id = 0;
        memcpy(&type, p.id, 4), memcpy(&id, p.id + 8, 8);
        if (!p.used || type != 16 || id != steam_id) continue;
        const ULONGLONG at = p.inbound_at;
        return at ? int(std::min<ULONGLONG>(GetTickCount64() - at, 3600000)) : -1;
    }
    return -1;
}


LaneBudget net_lane_budget()
{
    LaneBudget b;
    b.playing = g_playing_pub.load(std::memory_order_relaxed);
    b.room_bps = double(g_join_rate_bps.load(std::memory_order_relaxed));
    b.play_over_ms = g_play_over_pub.load(std::memory_order_relaxed);
    b.total_cap = g_total_cap_pub.load(std::memory_order_relaxed);
    return b;
}
void* net_sockets() { return g_sockets; }
bool net_set_conn_int(uint32_t conn, int id, int32_t value) { return g_set_conn && g_utils && g_set_conn(g_utils, conn, id, value); }
int net_player_over_ms(uint64_t steam_id)
{
    std::lock_guard lock(g_player_over_mu);
    if (!g_player_over_at || GetTickCount64() - g_player_over_at > 10000) return -1; // no window lately
    for (const auto& p : g_player_over)
        if (p.steam_id == steam_id) return p.over_ms;
    return -1;
}

void take_unreliable_sends(uint64_t out[4])
{
    for (int i = 0; i < 4; i++) out[i] = g_unreliable[i].exchange(0, std::memory_order_relaxed);
}
