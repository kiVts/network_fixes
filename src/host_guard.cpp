
#include "host_guard.h"
#include "host_guard_rules.h"

#include "game.h"
#include "hooks.h"
#include "log.h"
#include "resolve.h"
#include "sdk.h"

#include <windows.h>
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <map>
#include <set>
#include <string>

namespace {

using namespace host_guard;
using U = uint64_t;

constexpr uintptr_t kRequests = 0x140851630; // the host's request handler (host_watch.cpp hooks it)
constexpr uintptr_t kSession = 0x14084d610;  // the host's connection-message handler (game, ?, session); a dedicated
                                             // server build can pass (game, ?, application, session): session_argument()

constexpr size_t kSessionConnections = 0x190, kSessionPlayers = 0x1c0;
// Player record (one per connection): peer id, character, local (the host's own), admin, authorised, message queue,
// state (host_guard.h Connection). Original-build offsets (game_field "player" keys): 1.15.28 grew the record, so the
// running build's are resolved at install (resolve_player()); the part is off while one isn't known.
constexpr uint32_t kPlayerId = 0x80, kPlayerCharacter = 0x98, kPlayerLocal = 0xa0, kPlayerAdmin = 0xa2,
                   kPlayerAuthorised = 0xa3, kPlayerQueue = 0xc0, kPlayerState = 0x118;
uint32_t g_id = kPlayerId, g_character = kPlayerCharacter, g_local = kPlayerLocal, g_admin = kPlayerAdmin,
         g_authorised = kPlayerAuthorised, g_queue = kPlayerQueue, g_state = kPlayerState;
constexpr size_t kCharacterId = 0x98; // character object id (what clients name in requests)
constexpr size_t kCarriedId = 0x438, kCarrying = 0x43c;
// Every request from one sender: an unmodified client sends at most a few dozen per network tick.
constexpr double kTotalRate = 2400, kTotalBurst = 4800;
constexpr uint32_t kReportedPosition = 0x0;
constexpr uint32_t kMsgSender = 0x10, kMsgRequests = 0x18, kType = 0x8;
constexpr uint32_t kSpawnTransform = 0x10, kSpawnVehicle = 0x90, kSpawnInventory = 0xa0, kSpawnPosition = 0xd0,
                   kSpawnParts = 0xe8, kSpawnOwner = 0x100;

struct Entry {
    const RuleRow* row = nullptr;
    uintptr_t vtable = 0;
    bool fields_known = false;
};
constexpr size_t kRules = sizeof(kRuleRows) / sizeof(kRuleRows[0]);
constexpr size_t kMessages = sizeof(kMessageRows) / sizeof(kMessageRows[0]);
Entry g_rules[kRules];
struct MessageEntry {
    const MessageRow* row = nullptr;
    uintptr_t vtable = 0;
    bool fields_known = false;
};
MessageEntry g_messages[kMessages];

std::atomic<bool> g_requests_ready{false}, g_session_ready{false};
size_t g_off_connections = 0, g_off_players = 0, g_off_character_id = 0, g_off_carried_id = 0, g_off_carrying = 0;
bool g_settings_trusted = false;
size_t g_off_world_holder = 0; // game -> the world's holder (0: the vehicle group check is off)
bool g_spawn_needs_auth = true;

using Session_t = void(__fastcall*)(U, U, U, U);
Session_t o_session = nullptr;

// Update thread only.
std::map<uint16_t, LogBudget> g_budget;
std::map<std::pair<uint16_t, uint16_t>, Bucket> g_buckets; // (peer, rule)
std::map<uint16_t, Bucket> g_totals;                       // every request of a peer
std::map<uint16_t, uint32_t> g_teleports;                  // teleports allowed per peer (odd: in no-clip)
DWORD g_ceasefire_since = 0;                               // when the ceasefire setting was first seen on (0: off)
RepeatGate g_repeats;
DWORD g_buckets_pruned = 0;
struct Seen {
    int downloads = 0;
    uint64_t steam = 0;
    bool present = false;
};
std::map<const uint8_t*, Seen> g_connections;
std::set<uint16_t> g_peers; // peers with a connection record at the last pass (their per-player state is kept)
uint64_t g_refused = 0, g_restamped = 0;

template <typename T> T at(const uint8_t* p, size_t off)
{
    T v;
    memcpy(&v, p + off, sizeof v);
    return v;
}

struct Ring {
    uint8_t* const* data = nullptr;
    uint32_t cap = 0, first = 0, count = 0;
    bool ok() const { return data && cap && count <= cap; }
    uint8_t* operator[](uint32_t i) const { return data[(first + i) % cap]; }
};
Ring ring_at(const uint8_t* p)
{
    return {at<uint8_t* const*>(p, 0), at<uint32_t>(p, 8), at<uint32_t>(p, 0xc), at<uint32_t>(p, 0x10)};
}

// Per player: true when this line may be logged (5 a minute); logs the count suppressed in the minute that ended.
bool log_budget(uint16_t peer)
{
    int summary = 0;
    const bool log = g_budget[peer].take(GetTickCount(), &summary);
    if (summary) swlog("host guard: player %u: %d more refused messages in the last minute", peer, summary);
    return log;
}

void log_refusal(uint16_t peer, const char* what, const char* why)
{
    ++g_refused;
    if (log_budget(peer)) swlog("host guard: refused %s from player %u (%s)", what, peer, why);
}

// A player who left: its rate buckets, repeat entries and log budget go (a new player may get its peer id).
void forget_peer(uint16_t peer)
{
    for (auto it = g_buckets.begin(); it != g_buckets.end();)
        it = it->first.first == peer ? g_buckets.erase(it) : std::next(it);
    g_repeats.forget(peer);
    g_budget.erase(peer);
    g_totals.erase(peer);
    g_teleports.erase(peer);
}

// The game's settings object (its getter's static; resolved on the update thread at first use), or null when its
// offsets aren't trusted on this build.
const uint8_t* game_settings()
{
    static bool tried = false;
    static const uint8_t* settings = nullptr;
    if (!tried) {
        tried = true;
        if (g_settings_trusted)
            if (auto get = reinterpret_cast<const uint8_t* (*)()>(game_live(kSettingsGetter))) settings = get();
    }
    return settings;
}

void neutralize(uint8_t* object)
{
    const uint32_t none = 0;
    memcpy(object + kType, &none, sizeof none);
}

// --- connection messages ----------------------------------------------------------------------------------------

const MessageEntry* message_entry(uintptr_t vtable)
{
    for (const MessageEntry& e : g_messages)
        if (e.vtable && e.vtable == vtable) return &e;
    return nullptr;
}

bool spawn_fields_ok(const uint8_t* m)
{
    for (int i = 0; i < 3; ++i) {
        const double v = at<double>(m, kSpawnPosition + 8 * i);
        if (!std::isfinite(v) || std::fabs(v) > kWorld) return false;
    }
    // where the vehicle goes: a 4x4 matrix, translation in its last row
    for (int i = 0; i < 16; ++i) {
        const double v = at<double>(m, kSpawnTransform + 8 * i);
        if (!std::isfinite(v) || (i >= 12 && i < 15 && std::fabs(v) > kWorld)) return false;
    }
    return compressed_blob_ok(m + kSpawnVehicle, kMaxVehicleUnpack) &&
           compressed_blob_ok(m + kSpawnInventory, kMaxVehicleUnpack) && part_counts_ok(m + kSpawnParts);
}

void guard_connections(const uint8_t* session)
{
    const Ring conns = ring_at(session + g_off_connections);
    if (!conns.ok()) return;
    for (auto& [record, seen] : g_connections) seen.present = false;
    std::set<uint16_t> peers;
    for (uint32_t ci = 0; ci < conns.count; ++ci) {
        const uint8_t* r = conns[ci];
        if (!r) continue;
        Connection c{at<uint16_t>(r, g_id), at<uint8_t>(r, g_local) != 0, at<uint8_t>(r, g_admin) != 0,
                     at<uint8_t>(r, g_authorised) != 0, at<int>(r, g_state)};
        peers.insert(c.peer);
        Seen& seen = g_connections[r];
        const uint64_t steam = at<uint64_t>(r, 0x140);
        if (c.state == 0 || seen.steam != steam) seen = Seen{0, steam, true}; // a new connection in this record
        seen.present = true;
        if (c.local) continue;
        const Ring queue = ring_at(r + g_queue);
        if (!queue.ok()) continue;
        PassState pass;
        for (uint32_t i = 0; i < queue.count; ++i) {
            uint8_t* m = queue[i];
            if (!m) continue;
            const MessageEntry* e = message_entry(at<uintptr_t>(m, 0));
            if (!e) continue;
            const MessageKind kind = e->row->kind;
            if (kind == MessageKind::request && e->fields_known) {
                const uint16_t claimed = at<uint16_t>(m, kMsgSender);
                if (claimed != c.peer) {
                    // Its requests are handled as the connection's own instead.
                    ++g_restamped;
                    if (log_budget(c.peer))
                        swlog("host guard: player %u sent requests as player %u; handled as its own", c.peer, claimed);
                    memcpy(m + kMsgSender, &c.peer, sizeof c.peer);
                }
            }
            const bool spawn_ok = kind != MessageKind::spawn_vehicle || !e->fields_known || spawn_fields_ok(m);
            const uint8_t* settings = kind == MessageKind::spawn_vehicle ? game_settings() : nullptr;
            const bool spawning_on = !settings || settings[setting::vehicle_spawning] != 0;
            const Gate g = gate_message(kind, c, pass, seen.downloads, g_spawn_needs_auth, spawn_ok, spawning_on);
            if (g != Gate::allow) {
                neutralize(m);
                log_refusal(c.peer, e->row->name, gate_text(g));
            } else if (kind == MessageKind::mod_download) {
                ++seen.downloads;
            } else if (kind == MessageKind::spawn_vehicle && e->fields_known) {
                // The vehicle's owner (scripts' onVehicleSpawn peer): the workbench sends its own peer id. Naming another
                // player or the host is set to the sender; 0xffff (no owner) stays.
                const uint16_t owner = at<uint16_t>(m, kSpawnOwner);
                if (owner != c.peer && owner != 0xffff) {
                    if (log_budget(c.peer))
                        swlog("host guard: player %u spawned a vehicle as player %u's; owner set to its own", c.peer, owner);
                    memcpy(m + kSpawnOwner, &c.peer, sizeof c.peer);
                }
            }
        }
    }
    for (auto it = g_connections.begin(); it != g_connections.end();)
        it = it->second.present ? std::next(it) : g_connections.erase(it);
    for (uint16_t gone : g_peers)
        if (!peers.count(gone)) forget_peer(gone);
    g_peers.swap(peers);
}

int g_session_arg = 2; // which argument is the session (install_session: host_guard::session_argument)

void __fastcall session_detour(U game, U a2, U a3, U a4)
{
    if (g_session_ready.load(std::memory_order_acquire)) { // published with g_session_arg (install_session)
        const U session = g_session_arg == 3 ? a4 : a3;
        if (session) guard_connections(reinterpret_cast<const uint8_t*>(session));
    }
    o_session(game, a2, a3, a4);
}

// --- requests ---------------------------------------------------------------------------------------------------

const uint8_t* find_player(const uint8_t* session, uint16_t peer)
{
    const Ring players = ring_at(session + g_off_players);
    if (!players.ok()) return nullptr;
    for (uint32_t i = 0; i < players.count; ++i) {
        const uint8_t* p = players[i];
        if (p && at<uint16_t>(p, g_id) == peer) return p;
    }
    return nullptr;
}

// --- install ----------------------------------------------------------------------------------------------------

// A switch over the type at [reg+8] whose default takes type 0: `mov e?x,[r+8]; dec; cmp imm8; ja rel32`.
bool switch_skips_type0(uintptr_t fn, size_t window)
{
    const uint8_t* p = reinterpret_cast<const uint8_t*>(fn);
    int found = 0;
    for (size_t i = 0; i + 10 <= window; ++i) {
        const bool ecx = p[i] == 0x8b && (p[i + 1] & 0xf8) == 0x48 && p[i + 2] == 0x08 && p[i + 3] == 0xff &&
                         p[i + 4] == 0xc9 && p[i + 5] == 0x83 && p[i + 6] == 0xf9;
        const bool eax = p[i] == 0x8b && (p[i + 1] & 0xf8) == 0x40 && p[i + 2] == 0x08 && p[i + 3] == 0xff &&
                         p[i + 4] == 0xc8 && p[i + 5] == 0x83 && p[i + 6] == 0xf8;
        if ((ecx || eax) && p[i + 7] < 0x80 && p[i + 8] == 0x0f && p[i + 9] == 0x87) ++found;
    }
    return found == 1;
}

bool writes_state(uintptr_t fn)
{
    uintptr_t begin = 0, end = 0;
    if (!native_function_bounds(fn, &begin, &end) || begin != fn || end - begin > 0x10000) return false;
    const uint8_t* p = reinterpret_cast<const uint8_t*>(fn);
    const size_t n = end - begin;
    for (size_t i = 1; i + 6 <= n; ++i) {
        if (p[i] != 0x89 || (p[i + 1] & 0xc0) != 0x80) continue;
        uint32_t off;
        memcpy(&off, p + i + 2, 4);
        if (off != g_state) continue;
        const uint8_t rex = (p[i - 1] & 0xf0) == 0x40 ? p[i - 1] : 0;
        if (rex & 0x08) continue; // 64-bit store: not the dword state
        const int base = ((rex & 1) << 3) | (p[i + 1] & 7);
        if (base != 4 && base != 5) return true;
    }
    return false;
}

bool same_bytes(uintptr_t code, const char* hex)
{
    const uint8_t* p = reinterpret_cast<const uint8_t*>(code);
    for (size_t i = 0; hex[2 * i]; ++i) {
        auto nibble = [](char c) { return c <= '9' ? c - '0' : c - 'a' + 10; };
        if (p[i] != uint8_t(nibble(hex[2 * i]) << 4 | nibble(hex[2 * i + 1]))) return false;
    }
    return true;
}

bool layout_known(uintptr_t vtable, uintptr_t serializer)
{
    if (!vtable || !serializer) return false;
    const uintptr_t slot0 = *reinterpret_cast<const uintptr_t*>(vtable);
    if (const uintptr_t live = game_live_if_mapped(serializer)) return slot0 == live;
    for (const LeafBody& b : kLeafBodies)
        if (b.serializer == serializer && same_bytes(slot0, b.hex)) return true;
    return false;
}

// The player record's fields on the running build (both handlers read them).
bool resolve_player()
{
    g_id = uint32_t(game_field("player", kPlayerId));
    g_character = uint32_t(game_field("player", kPlayerCharacter));
    g_local = uint32_t(game_field("player", kPlayerLocal));
    g_admin = uint32_t(game_field("player", kPlayerAdmin));
    g_authorised = uint32_t(game_field("player", kPlayerAuthorised));
    g_queue = uint32_t(game_field("player", kPlayerQueue));
    g_state = uint32_t(game_field("player", kPlayerState));
    if (g_id && g_character && g_local && g_admin && g_authorised && g_queue && g_state) return true;
    swlog("host guard: off (the player records' layout isn't known on this build)");
    return false;
}

bool install_requests()
{
    const uintptr_t handler = game_live(kRequests);
    if (!handler) return false;
    if (!switch_skips_type0(handler, 0x600)) {
        game_code_missing("host guard: the request handler's dispatch isn't the known shape");
        return false;
    }
    g_off_players = game_field("session", kSessionPlayers);
    g_off_character_id = game_field("character", kCharacterId);
    g_off_carried_id = game_field("character", kCarriedId);
    g_off_carrying = game_field("character", kCarrying);
    if (!g_off_players) return false;
    g_settings_trusted = game_live_if_mapped(kSettingsNames) && game_live(kSettingsGetter);
    if (game_live_if_mapped(kTeleportVehicleHandler)) g_off_world_holder = game_field("game", kGameWorldHolder);
    if (!g_off_world_holder) swlog("host guard: the world's vehicle groups aren't the known layout on this build; vehicle teleports aren't checked for a group");
    if (!g_settings_trusted) swlog("host guard: the game's settings aren't the known layout on this build; rules on settings are off");
    const bool items = game_live_if_mapped(kItemSerializer) != 0;
    int on = 0, with_fields = 0;
    for (size_t i = 0; i < kRules; ++i) {
        Entry& e = g_rules[i];
        e.row = &kRuleRows[i];
        const char* name = e.row->rule.name;
        e.vtable = native_find_vtable((std::string("c_client_to_server_request_") + name).c_str());
        if (!e.vtable) {
            swlog("host guard: request %s isn't in this build; its rule is off", name);
            continue;
        }
        ++on;
        if (!has_fields(e.row->rule) && !e.row->rule.repeat_ms && e.row->rule.special == Special::none) continue;
        bool self = false;
        for (const Field& f : e.row->rule.fields) self |= f.kind == FieldKind::self_character_u32;
        const Special sp = e.row->rule.special;
        const bool characters = sp == Special::seat || sp == Special::follow || sp == Special::carry || sp == Special::recover;
        e.fields_known = layout_known(e.vtable, e.row->serializer) && (!e.row->item_fields || items) &&
                         ((!self && !characters) || g_off_character_id) &&
                         (sp != Special::seat || (g_off_carried_id && g_off_carrying)) &&
                         (!e.row->bound_in || game_live_if_mapped(e.row->bound_in));
        if (e.fields_known)
            ++with_fields;
        else
            swlog("host guard: %s's fields changed on this build; only its sender rule is checked", name);
    }
    g_requests_ready.store(on > 0, std::memory_order_release);
    swlog("host guard: requests %s (%d rules, %d with field checks)", on ? "on" : "off", on, with_fields);
    return on > 0;
}

bool install_session()
{
    // A transparent wrapper (all arguments forwarded): on a dedicated server its own compile of the handler, whose
    // dispatch and state store are checked below like the client's.
    const uintptr_t handler = game_live_wrap(kSession);
    if (!handler) return false;
    if (!switch_skips_type0(handler, 0x200) || !writes_state(handler)) {
        game_code_missing("host guard: the connection handler isn't the known shape");
        return false;
    }
    g_off_connections = game_field("session", kSessionConnections);
    if (!g_off_connections) return false;
    g_session_arg = session_argument(reinterpret_cast<const uint8_t*>(handler), 0x80, static_cast<uint32_t>(g_off_connections + 0x10));
    if (g_session_arg < 0) {
        game_code_missing("host guard: the connection handler's session argument");
        return false;
    }
    bool all = true;
    for (size_t i = 0; i < kMessages; ++i) {
        MessageEntry& e = g_messages[i];
        e.row = &kMessageRows[i];
        e.vtable = native_find_vtable((std::string("c_network_message_client_to_server_") + e.row->name).c_str());
        e.fields_known = e.row->serializer && layout_known(e.vtable, e.row->serializer) &&
                         (e.row->kind != MessageKind::spawn_vehicle || game_live_if_mapped(kPartListSerializer));
        if (!e.vtable || (e.row->serializer && !e.fields_known)) {
            swlog("host guard: connection message %s %s on this build", e.row->name,
                  e.vtable ? "changed its fields" : "isn't found");
            all = false;
        }
    }
    const MessageEntry* request = nullptr;
    for (const MessageEntry& e : g_messages)
        if (e.row->kind == MessageKind::request) request = &e;
    if (!request || !request->vtable || !request->fields_known) {
        swlog("host guard: can't fix request senders on this build: a modified client can act as another player");
        return false;
    }
    g_spawn_needs_auth = GetPrivateProfileIntW(L"guard", L"spawn_needs_auth", 1, settings_ini()) != 0;
    g_session_ready.store(true, std::memory_order_release);
    if (!hook_game_wrap(kSession, reinterpret_cast<void*>(&session_detour), reinterpret_cast<void**>(&o_session))) {
        g_session_ready.store(false, std::memory_order_release);
        return false;
    }
    swlog("host guard: connections on (request senders fixed, joins need an accepted handshake%s%s)",
          g_spawn_needs_auth ? ", vehicle spawns need auth" : "", all ? "" : "; some message checks off");
    return true;
}

bool install()
{
    if (GetPrivateProfileIntW(L"guard", L"enabled", 1, settings_ini()) == 0) {
        swlog("host guard: off ([guard] enabled=0)");
        return true;
    }
    if (!resolve_player()) return false;
    const bool session = install_session();
    const bool requests = install_requests();
    if (!session && requests)
        swlog("host guard: request rules are on, but a client can still claim another player's id");
    return session && requests;
}

HookRegistrar reg{{"host guard (client messages)", /*needs_known_build=*/true, &install}};

} // namespace

// host_watch.cpp's request detour, before the game handles a client message (game: the handler's first argument).
void host_guard_message(uintptr_t game, uintptr_t session, uintptr_t message)
{
    if (!session || !message || !g_requests_ready.load(std::memory_order_acquire)) return;
    const uint8_t* msg = reinterpret_cast<const uint8_t*>(message);
    const uint8_t* player = find_player(reinterpret_cast<const uint8_t*>(session), at<uint16_t>(msg, kMsgSender));
    if (!player) return; // the game ignores the message too
    Sender s{at<uint16_t>(player, g_id), at<uint8_t>(player, g_local) != 0, at<uint8_t>(player, g_admin) != 0,
             at<uint8_t>(player, g_authorised) != 0};
    if (s.local) return;
    if (const uint8_t* character = at<const uint8_t*>(player, g_character); character && g_off_character_id) {
        s.has_character = true;
        s.character_id = at<uint32_t>(character, g_off_character_id);
        s.has_position = true;
        for (int k = 0; k < 3; ++k) s.position[k] = at<double>(player, kReportedPosition + 8 * k);
        if (g_off_carrying && g_off_carried_id && at<uint8_t>(character, g_off_carrying)) {
            s.carrying = true;
            s.carried_id = at<uint32_t>(character, g_off_carried_id);
        }
    }
    s.flying = g_teleports[s.peer] & 1;
    const DWORD now = GetTickCount();
    // settings and the joined players' characters (the request rules about others)
    World w;
    w.settings = game_settings();
    if (w.settings && w.settings[setting::ceasefire]) {
        if (!g_ceasefire_since) g_ceasefire_since = now | 1;
        w.ceasefire_settled = now - g_ceasefire_since >= 2000; // requests sent before it went on are still arriving
    } else {
        g_ceasefire_since = 0;
    }
    if (g_off_character_id) {
        const Ring players = ring_at(reinterpret_cast<const uint8_t*>(session) + g_off_players);
        for (uint32_t i = 0; players.ok() && i < players.count && i < 256; ++i) {
            const uint8_t* p = players[i];
            const uint8_t* character = p ? at<const uint8_t*>(p, g_character) : nullptr;
            if (!character) continue;
            PlayerCharacter pc;
            pc.id = at<uint32_t>(character, g_off_character_id);
            pc.has_position = true;
            for (int k = 0; k < 3; ++k) pc.position[k] = at<double>(p, kReportedPosition + 8 * k);
            w.players.push_back(pc);
        }
    }
    if (now - g_buckets_pruned > 60000) {
        // players who left: their buckets would refill to full anyway
        g_buckets_pruned = now;
        for (auto it = g_buckets.begin(); it != g_buckets.end();)
            it = now - it->second.at_ms > 60000 ? g_buckets.erase(it) : std::next(it);
        for (auto it = g_totals.begin(); it != g_totals.end();)
            it = now - it->second.at_ms > 60000 ? g_totals.erase(it) : std::next(it);
        g_repeats.prune(now);
    }
    const Ring requests = ring_at(msg + kMsgRequests);
    if (!requests.ok()) return;
    for (uint32_t i = 0; i < requests.count; ++i) {
        uint8_t* r = requests[i];
        if (!r) continue;
        if (!g_totals[s.peer].take(now, kTotalRate, kTotalBurst)) {
            neutralize(r);
            log_refusal(s.peer, "a request", verdict_text(Verdict::too_many));
            continue;
        }
        const uintptr_t vt = at<uintptr_t>(r, 0);
        for (const Entry& e : g_rules) {
            if (!e.vtable || e.vtable != vt) continue;
            const Rule& rule = e.row->rule;
            const uint16_t index = uint16_t(&e - g_rules);
            Verdict v = judge(rule, s, r, e.fields_known, &w);
            if (v == Verdict::allow && rule.special == Special::teleport_vehicle && e.fields_known && g_off_world_holder && game) {
                const uint8_t* holder = at<const uint8_t*>(reinterpret_cast<const uint8_t*>(game), g_off_world_holder);
                const uint8_t* world = holder ? at<const uint8_t*>(holder, 0x38) : nullptr;
                if (world && !vehicle_group_ok(world, at<uint32_t>(r, 0x10))) v = Verdict::no_group;
            }
            if (v == Verdict::allow && rule.rate > 0 && !g_buckets[{s.peer, index}].take(now, rule.rate, rule.burst))
                v = Verdict::too_often;
            if (v == Verdict::allow && rule.repeat_ms && e.fields_known &&
                !g_repeats.allow(s.peer, index, at<uint32_t>(r, rule.repeat_offset), now, rule.repeat_ms))
                v = Verdict::repeated;
            if (v != Verdict::allow) {
                neutralize(r);
                log_refusal(s.peer, e.row->rule.name, verdict_text(v));
            } else if (rule.special == Special::teleport && e.fields_known) {
                s.flying = ++g_teleports[s.peer] & 1; // no-clip: in, out
            }
            break;
        }
    }
}
