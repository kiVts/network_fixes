#pragma once
#include <windows.h>
#include <cstdint>
#include <vector>

using Send_t = int(__fastcall*)(void* self, const void* identity, const void* data, uint32_t size, int flags, int channel);
using Receive_t = int(__fastcall*)(void* self, int channel, void** out, int max);

// steamnet.cpp -> playout.cpp: Steam's receive time (SteamNetworkingMessage_t::m_usecTimeReceived) of every
// channel-0 message handed to the game (one per server tick on a client). Game network thread.
void playout_on_arrival(int64_t usec_received);
bool playout_wants_arrivals();
void playout_take_arrivals(uint64_t& n, double& longest_gap_ms); // mp_watch.cpp

// redundancy.cpp (game network thread, except dup_log_status / redundancy_active).
void dup_init(void* utils, void* alloc_message_fn);
bool dup_enabled();
bool redundancy_active(); // redundant copies arrived in the last 2 s
void dup_on_sent(void* self, const void* identity, const void* data, uint32_t size, Send_t send);
void dup_poll(void* self, Receive_t recv, Send_t send);
int dup_receive_ch0(void* self, void** out, int max, Receive_t recv);
void dup_log_status();

// Host pacing (pacing.cpp). Client: playout.cpp's latest tick queue depth, if this is a client (catch-up ran in the
// last second). Host: the largest backlog a peer reported within max_age_ms (-1 if none), and how many reported.
bool playout_client_depth(int& depth);
// Ticks the backlog report to the host leaves out while the elastic client can absorb them by batching (0 otherwise).
int playout_elastic_slack();
// playout.cpp (any thread): the newest host tick this client applied (0 / false before any)
bool playout_host_tick(uint32_t& tick);
// mp_watch.cpp (any thread): the host's newest tick this client knows of (replayed + still queued); false before any
bool mp_client_host_newest(uint32_t& tick);
// mp_watch.cpp (client): this PC's average simulate time per host tick since the last call; false with under 10 ticks
bool mp_client_tick_ms(double& ms);
// Client: the game simulates on the render thread (full-screen map or another screen such as the editor in front).
bool map_inline_active();
int dup_max_peer_backlog(DWORD max_age_ms, int& peers);
// Host (slow-player kick, host_watch.cpp): every peer that reported a backlog within max_age_ms, by SteamID64, with
// that backlog; returns how many were written (at most max).
struct PeerBacklog {
    uint64_t steam_id;
    int backlog;
};
int dup_peer_backlogs(DWORD max_age_ms, PeerBacklog* out, int max);
// Host: SteamID64 of every peer known to run this mod (answered our hello or sent a backlog report, ever this session);
// returns how many were written (at most max).
int dup_modded_steam_ids(uint64_t* out, int max);
// host_watch.cpp, update thread: the largest queued-tick count a player WITHOUT this mod sent in the game's own net
// stats lately (-1 if none, or no scan within max_age_ms), and how many such players count (host_pacing_for_vanilla).
int vanilla_max_backlog(DWORD max_age_ms, int& players);
constexpr int kVanillaInSync = 4;
inline int vanilla_scaled(int behind, int target, int vanilla_target, bool round_up)
{
    const long long t = target > 0 ? target : 1;
    const long long vt = vanilla_target > kVanillaInSync ? vanilla_target : kVanillaInSync + 1;
    if (behind <= vt) return behind > kVanillaInSync ? int(t / 2) : 0;
    const long long over = behind - vt - 1; // vt + 1: at the target
    const long long range = vt - kVanillaInSync;
    const long long n = t + (over * t + (round_up ? range - 1 : 0)) / range;
    return n > 1000000 ? 1000000 : int(n);
}
// host_watch.cpp, update thread: every player in the session at the last scan as host pacing sees it (the "pacing 5s"
// line, and the per-player holds): players without this mod with their counting state, and every player's own net
// stats (its game loop rate and whether they still come). Returns how many were written (at most max); none when the
// last scan is older than max_age_ms.
struct PlayerView {
    enum State : uint8_t {
        counted,     // without the mod, counted (past the joining grace)
        joining,     // without the mod, fresh reports, joining grace not over (grace_left_ms)
        stale,       // without the mod, its last report older than its window (quiet_ms > window_ms)
        no_report,   // without the mod, no net stats from this connection yet
        not_counted, // without the mod, host_pacing_for_vanilla off
        modded       // runs this mod: its own backlog reports count instead
    };
    uint64_t steam_id;
    int16_t peer;
    State state;
    int behind;      // ticks: counted: as pacing takes it (an overdue report grows it); else its last report (-1 none)
    int rate;        // its game's update loops per second, last report
    int quiet_ms;    // since its last net stats (-1 none)
    int window_ms;   // how long a report stays fresh at its loop rate
    int grace_left_ms;
    bool game_running; // net stats fresh and its backlog moved between the last two: its game loop is playing
    // Its last report as it sent it (-1 none). `behind` of a counted player grows while a report is overdue (a guess
    // to slow the world on); a client's limit is learnt only from what it reported.
    int reported = -1;
    // Without the mod: its last report showed more queued than the one before (host_watch kVanillaSinkTicks): its game's
    // catch-up is losing ground, and at 10 ticks a call it can't win it back by itself.
    bool sinking = false;
};
int host_player_views(DWORD max_age_ms, PlayerView* out, int max);
// host_watch.cpp: other players in this host's session as of its last client message (none for 3 s: 0); -1 unknown.
int host_other_players();
// conn_rows.cpp: one look (at most once a second) at the session's connection / player rows ("rows:" lines).
void conn_rows_scan(const void* session);
// pacing.cpp, update thread: false when host pacing is off; else the host's tick period now (16 ms = not slowed) and
// how many ticks behind a client may be before it slows the world (pacing_target_ticks).
bool host_pacing_state(double& period_ms, int& target_ticks);
// pacing.cpp, update thread: the time host pacing has spent waiting for players so far, in ms (only grows).
double host_pacing_waited_ms();
// pacing.cpp: ms since host pacing last stepped (INT_MAX never; -1 host pacing off), for host_watch's check that it runs.
int host_pacing_quiet_ms();
// pacing.cpp: SteamID64 of the player host pacing held the world for at its last step (slowed or held the period for,
// or whose logic loop / learnt limit stopped it easing back); 0 nobody. The slow-player kick blames this one.
uint64_t host_pacing_holding_player();
// Host: this peer sent a backlog report within max_age_ms, i.e. it is in the game and simulating (a joining player
// downloading the world, or one with the map / editor open, doesn't report).
bool dup_peer_reporting(const void* identity, DWORD max_age_ms);

// addon_api.cpp: temporary changes addon scripts made (swml.network_fixes.*), on top of the settings. Any thread.
// Kick mode: 0 off, 1 observe (decide and log, never kick), 2 kick. revision changes with every change made or ended.
struct AddonKick {
    int mode;
    double minimum_world_tps;
    int observation_seconds;
    uint64_t revision;
};
struct AddonPacing {
    bool include_vanilla_players;
    int max_tick_ms, max_catchup_tick_ms;
};
struct AddonPendingKick {
    uint64_t steam_id = 0;
    uint64_t kick_at_ms = 0;
    uint64_t revision = 0;
    int peer_id = -1;
    double world_tps = 0;
    double minimum_world_tps = 0;
    double ticks_behind = 0;
    int observation_seconds = 0;
};
void addon_set_kick_base(bool available, int mode, double minimum_world_tps, int observation_seconds); // host_watch install
AddonKick addon_kick_policy();
bool addon_kick_held(int peer_id);
void addon_kick_players(const int* peers, int n);                                            // host_watch, each second
void addon_kick_decision(const char* outcome, int peer_id, double world_tps, double behind); // host_watch
void addon_publish_pending_kick(const AddonPendingKick& pending);
bool addon_take_pending_kick(const AddonPendingKick& pending);
void addon_set_pacing_base(bool on, bool include_vanilla, int max_tick_ms, int max_catchup_tick_ms); // pacing install
AddonPacing addon_pacing();
struct AddonTickRate {
    double ticks_per_second = 0, tick_ms_avg = 0, tick_ms_p95 = 0, tick_ms_max = 0, window_seconds = 0;
    int host_tick = 0;
    uint64_t at_ms = 0; // GetTickCount64 at the window's end; 0: no window yet
};
void addon_set_tick_rate_available(bool on);            // mp_watch install
void addon_publish_tick_rate(const AddonTickRate& rate); // mp_watch, every 5 s while hosting

// fast_world.cpp (game network thread): a joining player's world compressed on channel 12, between players who both
// have this mod. fw_recv stands in for Steam's ReceiveMessagesOnChannel on channel 0 (pieces back in their place).
void fw_init(void* utils, void* alloc_message_fn, Receive_t steam_recv, bool on);
bool fw_on();
void fw_on_connect(void* self, const void* identity, Send_t send); // client: its connect message went out
void fw_poll(void* self);                                          // read channel 12 (the game polls channel 15)
bool fw_pack(const void* data, uint32_t size, std::vector<uint8_t>& out); // host: a world piece for channel 12
int __fastcall fw_recv(void* self, int channel, void** out, int max);
void fw_log_status();
// steamnet.cpp: this peer said it takes its world on channel 12 (after its connect message).
void net_on_fast_world_cap(const void* identity);
// mod_cache.cpp: the game queued this player mod files (host, update thread): joining until its world starts.
void net_mod_files_queued(uint64_t steam_id);
// mod_cache.cpp (channel 13): set up with steamnet's receive / counted send; polled with channel 15; a client's hello in
// the first 30 s of a connection; its join finished (mp_watch.cpp: reported loaded).
void mc_init(Receive_t recv, Send_t send);
bool mc_on();
void mc_poll(void* self);
void mc_on_connect(void* self, const void* identity, Send_t send);
// For mod_cache.cpp's lanes (extra connections that carry a joiner's mod files): what the host's upload has for joiners.
struct LaneBudget {
    int playing = 0;          // players in the game (not joining)
    double room_bps = 0;      // what joiners may take while someone plays (0: not metered)
    int play_over_ms = -1;    // the players in the game: the highest ping over its minimum (-1: none)
    double total_cap = 0;     // the upload all players share, bytes/s (0: not known)
};
LaneBudget net_lane_budget();
void* net_sockets();                                       // ISteamNetworkingSockets of this side (null until Steam is up)
bool net_set_conn_int(uint32_t conn, int id, int32_t value); // ISteamNetworkingUtils::SetConnectionConfigValueInt32
void mc_new_connection(const uint8_t* identity); // steamnet: a peer's connection (re)started
bool mc_hold_send(int channel, const void* data, uint32_t size); // client: hold the game's mod request (Workshop prefetch)
void mod_cache_on_loaded();
// join_status.cpp: a joining player's steps on SWML's status line (it also shows catchup_banner's "CATCHING UP...")
bool js_on();
void js_sent(const void* identity, int channel, const void* data, uint32_t size); // steamnet send_detour (reliable sends)
void js_poll(int (*session_state)(const void* identity)); // steamnet stats thread, every 200 ms
void js_mod_files_listed(uint32_t n);                      // mod_cache: the server's list of its mod files
void js_mod_file();                                        // mod_cache: the game read a mod file message
void js_received_ch0(const uint8_t* data, uint32_t size);  // steamnet: a channel-0 message (world pieces)
void js_loaded();                                          // mp_watch: the first host tick simulated after joining
void js_catchup(bool shown);                               // catchup_banner
void jc_init(void* utils, void* alloc_fn);                  // join_cancel.cpp: Steam AllocateMessage for the notice
void jc_sent(const void* identity, int channel, const void* data, uint32_t size); // steamnet send_detour (reliable sends)
int jc_receive(void** out, int n, int max);                  // steamnet recv_detour, channel 15: n, or n + 1 with the notice
void ft_sent(const void* identity, int channel, const void* data, uint32_t size); // fast_ticket.cpp: steamnet sends

// steamnet.cpp: bytes received on channels 1..7 so far (session data: world snapshot, vehicles, mod files).
uint64_t net_bulk_received();
// steamnet.cpp: the largest send queue Steam reports among the connected peers, in ms (-1: none), and among the peers
// that are in the game (dup_peer_reporting). Updated 5 times a second.
int net_send_queue_ms();
int net_send_queue_playing_ms();
// steamnet.cpp: the highest ping over its own minimum among the players in the game, last 5 s window (-1: none). Over
// ~100 ms their updates wait in a network queue (joins, a full upload). Updated every 5 s.
int net_play_over_ms();
// steamnet.cpp: this player's own Steam ping over its minimum in the last window (-1: not known, or not in the game).
int net_player_over_ms(uint64_t steam_id);
// ms since this player's connection last acked (-1: not known). A closed or crashed game goes silent; a slow or frozen
// one still acks.
int net_peer_silent_ms(uint64_t steam_id);

// remote_push.cpp (host): where the remote players' characters were put in the last 500 ms; returns how many (<= max).
int remote_character_positions(double out[][3], int max);
// remote_push.cpp: its hook follows the remote players' characters (remote_character_positions is live).
bool remote_characters_tracked();

// object_push.cpp <-> redundancy.cpp (network thread; object_push locks its own state).
// Unreliable sends since the last call by Steam's answer: sent, ignored, limit exceeded, other (steamnet.cpp).
void take_unreliable_sends(uint64_t out[4]);
bool push_enabled();
bool push_hosting();                                            // on, and this PC hosts
bool push_follows_claims(); // hosting and able to check claims against the remote players: say so (kPushCap)
// kPushCap's header count: what the host follows. 0 (older hosts): loose objects, and vehicles on
// game builds before 1.15.28 (1.15.0 hosts don't follow vehicles there); else kPushCapFlags plus the parts it follows.
constexpr uint16_t kPushCapFlags = 0x8000, kPushCapVehicles = 1;
uint16_t push_cap_flags();                                      // host: kPushCap's count
void push_on_host_cap(uint16_t flags = kPushCapFlags | kPushCapVehicles); // client: the host said it follows pushed objects
uint32_t push_client_payload(uint8_t* out, uint32_t cap);       // client: the newest batch of owned objects, once
void push_on_states(int peer, const uint8_t* data, uint32_t size); // host: a client's batch
uint32_t push_take_denies(int peer, uint8_t* out, uint32_t cap);   // host: refusals for this peer
void push_on_denies(const uint8_t* data, uint32_t size);           // client: refusals from the host

// version_check.cpp: this machine's mod manifest (built once), and a peer's manifest received on channel 11.
#include <string>
const std::string& version_manifest();
void version_on_manifest(int peer, const char* data, size_t size);

// Pallet/native box states omitted by vanilla's cylinder-only object replay.
uint32_t push_host_payload(uint8_t* out,uint32_t cap);
void push_on_host_states(const uint8_t* data,uint32_t size);

uint32_t push_client_force_payload(uint8_t* out,uint32_t cap);
void push_on_forces(int peer,const uint8_t* data,uint32_t bytes);
// Second form of the large vehicle push (vehicle_push2.h): to hosts that announce it, from clients that send it.
uint32_t push_client_force2_payload(uint8_t* out,uint32_t cap);
void push_on_forces2(int peer,const uint8_t* data,uint32_t bytes);

// env_sync.cpp <-> redundancy.cpp (network thread): shared sea state and the tornado weather fix.
bool env_available();                                        // installed on this build
bool env_hosting();                                          // this PC hosts (or plays alone)
uint32_t env_host_payload(uint8_t* out, uint32_t cap);       // host: ocean wind target + flags (12 bytes), or 0
void env_on_host(const uint8_t* data, uint32_t size);        // client: the host's
void env_set_peers_capable(bool all);                        // host: every connected player has it (call 4x a second)
uint8_t env_client_caps();                                   // client: bit 0 = it can follow the host's tornado fix
