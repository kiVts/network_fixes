#pragma once
// Host guard: the host refuses client messages that an unmodified game only sends in situations the host can check
// (an admin's menu, the sender's own character, a connection that has passed the password and ban checks). Pure code
// over the sender's state and the message's bytes, so the rules can be tested on their own; host_guard.cpp finds the
// game's classes and applies the verdicts.
//
// Two levels:
//  - Connection messages (handshake, set_loaded, request, mod download, vehicle spawn), judged by their connection's
//    state. Request messages are handled as coming from the connection they arrived on.
//  - Requests inside a request message, judged by class against the sender's player record.
// A refused message or request keeps its place and gets type 0, which the game's switches skip (their default case),
// so nothing is freed or reordered.
#include <cmath>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <map>
#include <vector>

namespace host_guard {

// Who sent a request: from the sender's player record. The host's own record (a listen server's host, a dedicated
// server's own record) is trusted with everything.
struct Sender {
    uint16_t peer = 0;
    bool local = false;      // the host's own record
    bool admin = false;      // ?add_admin
    bool authorised = false; // ?add_auth
    bool has_character = false;
    uint32_t character_id = 0;
    bool has_position = false; // the character's world position on the host
    double position[3] = {};
    bool carrying = false;
    uint32_t carried_id = 0;
    bool flying = false;         // an odd number of teleports allowed so far: in no-clip, its exit is still to come
};

namespace setting {
constexpr uint8_t ceasefire = 0x36, no_clip = 0x38, map_teleport = 0x39, vehicle_spawning = 0x3a, cleanup_vehicle = 0x3d,
                  teleport_vehicle = 0x50, fast_travel = 0x51;
}
struct PlayerCharacter {
    uint32_t id = 0;
    bool has_position = false;
    double position[3] = {};
};
struct World {
    const uint8_t* settings = nullptr; // null: settings unknown on this build (their rules are skipped)
    bool ceasefire_settled = false;    // ceasefire has been on for longer than requests in flight take
    std::vector<PlayerCharacter> players; // every joined player's character (the sender's too)
    const PlayerCharacter* player(uint32_t character) const
    {
        for (const PlayerCharacter& p : players)
            if (p.id == character) return &p;
        return nullptr;
    }
};

// Requests with a check of their own (judge_special).
enum class Special : uint8_t {
    none,
    teleport,         // no_clip setting (its exit is allowed while flying)
    fast_travel,
    teleport_vehicle,
    seat,
    follow,
    carry,
    recover,          // the game's three (amount, revive) pairs; others' characters within reach
};

enum class Need : uint8_t {
    any,        // no sender rule
    admin,      // an admin (the game's player list, chat commands and debug menu offer it to admins only)
    authorised, // workbench use: authorised or admin (what the game's own workbench UI requires)
    host,       // only the host's own code sends it
};

enum class FieldKind : uint8_t {
    none,
    self_character_u32, // must be the sender's own character id
    finite_f32,         // finite, |value| <= hi (hi 0: finite only)
    finite_f64,
    u32_range,          // lo <= value <= hi
    safe_path,          // a game string {char* data; uint32 length} naming a file under the game's own folder
    near_f64,           // a world position (3 doubles) within hi metres of the sender's character
    bomb_position,      // place_bomb: when attached to nothing (vehicle or body -1, object -1), its world matrix's
};
struct Field {
    FieldKind kind = FieldKind::none;
    uint16_t offset = 0; // from the object's start
    uint16_t count = 1;  // consecutive values of that kind (a position: 3)
    double lo = 0, hi = 0;
};

constexpr int kMaxFields = 6;
struct Rule {
    const char* name = nullptr; // the request class, without c_client_to_server_request_
    Need need = Need::any;
    Field fields[kMaxFields] = {};
    // Per sender: at most `rate` a second, `burst` at once (0: no limit).
    float rate = 0, burst = 0;
    // Per sender and the u32 at repeat_offset (a vehicle id): at most once every repeat_ms (0: no limit).
    uint16_t repeat_offset = 0;
    uint32_t repeat_ms = 0;
    uint8_t setting = 0;      // a settings byte that must be on (0: none); admins may switch settings, so they're exempt
    bool ceasefire = false;   // a weapon: refused while the ceasefire setting is on
    Special special = Special::none;
};

enum class Verdict : uint8_t {
    allow, not_admin, not_authorised, not_host, not_sender, no_character, bad_number, bad_path, too_far, too_often,
    repeated, setting_off, ceasefire, not_npc, too_many, no_group
};

inline const char* verdict_text(Verdict v)
{
    switch (v) {
    case Verdict::allow: return "allowed";
    case Verdict::not_admin: return "sender is not an admin";
    case Verdict::not_authorised: return "sender is not authorised";
    case Verdict::not_host: return "only the host's own code sends this";
    case Verdict::not_sender: return "names another player's character";
    case Verdict::no_character: return "sender has no character";
    case Verdict::bad_number: return "number out of range";
    case Verdict::bad_path: return "file name leaves the game's folder";
    case Verdict::too_far: return "too far from the sender";
    case Verdict::too_often: return "more often than a player can";
    case Verdict::repeated: return "asked again too soon";
    case Verdict::setting_off: return "the game setting for it is off";
    case Verdict::ceasefire: return "ceasefire is on";
    case Verdict::not_npc: return "names a player's character where only NPCs are possible";
    case Verdict::too_many: return "more requests than any client sends";
    case Verdict::no_group: return "a vehicle not spawned from a workbench (its handler would crash the host)";
    }
    return "?";
}

inline bool has_fields(const Rule& r)
{
    for (const Field& f : r.fields)
        if (f.kind != FieldKind::none) return true;
    return false;
}

inline int field_width(FieldKind k)
{
    switch (k) {
    case FieldKind::self_character_u32:
    case FieldKind::finite_f32:
    case FieldKind::u32_range: return 4;
    case FieldKind::finite_f64: return 8;
    case FieldKind::safe_path: return 16;
    case FieldKind::near_f64: return 24;
    case FieldKind::bomb_position: return 0;
    case FieldKind::none: return 0;
    }
    return 0;
}

// A relative file name the game may open under its own folder: 1..260 printable characters, no drive, no root, no
// parent directory, no alternate data stream.
inline bool path_is_safe(const char* s, uint32_t n)
{
    if (!s || n == 0 || n > 260) return false;
    if (s[0] == '/' || s[0] == '\\') return false;
    for (uint32_t i = 0; i < n; ++i) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        if (c < 0x20 || c == 0x7f || c == ':' || c == '*' || c == '?' || c == '"' || c == '<' || c == '>' || c == '|')
            return false;
        if (c == '.' && i + 1 < n && s[i + 1] == '.') {
            const bool starts = i == 0 || s[i - 1] == '/' || s[i - 1] == '\\';
            const bool ends = i + 2 == n || s[i + 2] == '/' || s[i + 2] == '\\';
            if (starts && ends) return false;
        }
    }
    return true;
}

// A world position (3 doubles at p): finite and within `radius` metres of the sender's character.
inline bool near_sender(const Sender& s, const uint8_t* p, double radius)
{
    if (!s.has_position) return false;
    double d2 = 0;
    for (int i = 0; i < 3; ++i) {
        double v;
        memcpy(&v, p + 8 * i, sizeof v);
        if (!std::isfinite(v)) return false;
        const double d = v - s.position[i];
        d2 += d * d;
    }
    return d2 <= radius * radius;
}

constexpr double kRecoverReach = 30; // metres: first aid and defibrillator reach 3 m from the eye; lag and moving vehicles

inline uint32_t u32_of(const uint8_t* o, size_t off)
{
    uint32_t v;
    memcpy(&v, o + off, sizeof v);
    return v;
}

inline bool within(const double* a, const double* b, double radius)
{
    double d2 = 0;
    for (int i = 0; i < 3; ++i) d2 += (a[i] - b[i]) * (a[i] - b[i]);
    return d2 <= radius * radius;
}

inline bool setting_on(const World* w, uint8_t offset) { return !w || !w->settings || w->settings[offset] != 0; }

// The checks of Special rules (fields known). w may be null (nothing about settings or other players known).
inline Verdict judge_special(const Rule& r, const Sender& s, const uint8_t* o, const World* w)
{
    const bool admin = s.admin;
    switch (r.special) {
    case Special::none: return Verdict::allow;
    case Special::teleport:
        // Entering no-clip needs the setting; leaving it is sent while flying even after the setting went off.
        if (!admin && !setting_on(w, setting::no_clip) && !s.flying) return Verdict::setting_off;
        return Verdict::allow;
    case Special::fast_travel: {
        if (admin) return Verdict::allow;
        double y;
        memcpy(&y, o + 0x18, sizeof y);
        if (o[0x28] == 1) return setting_on(w, setting::map_teleport) && y == 0.0 ? Verdict::allow : Verdict::setting_off;
        return setting_on(w, setting::fast_travel) ? Verdict::allow : Verdict::setting_off;
    }
    case Special::teleport_vehicle:
        if (admin) return Verdict::allow;
        if (!setting_on(w, setting::teleport_vehicle)) return Verdict::setting_off;
        if (o[0x14] && !setting_on(w, setting::cleanup_vehicle)) return Verdict::setting_off;
        return Verdict::allow;
    case Special::seat: {
        if (!s.has_character) return Verdict::no_character;
        const uint32_t who = u32_of(o, 0x10);
        if (who == s.character_id || (s.carrying && who == s.carried_id)) return Verdict::allow;
        return Verdict::not_sender;
    }
    case Special::follow:
        if (!s.has_character) return Verdict::no_character;
        if (u32_of(o, 0x10) != s.character_id) return Verdict::not_sender;
        if (w && w->player(u32_of(o, 0x14))) return Verdict::not_npc;
        return Verdict::allow;
    case Special::carry:
        if (!s.has_character) return Verdict::no_character;
        if (u32_of(o, 0x10) != s.character_id || u32_of(o, 0x14) == s.character_id) return Verdict::not_sender;
        return Verdict::allow;
    case Special::recover: {
        if (!s.has_character) return Verdict::no_character;
        const uint32_t target = u32_of(o, 0x10), amount = u32_of(o, 0x14);
        const uint8_t revive = o[0x18];
        const bool own = target == s.character_id;
        // defibrillator (30, revive), first aid kit (50), medical seat (0, revive: own character or a creature)
        const bool defib = amount == 0x41f00000u && revive == 1, kit = amount == 0x42480000u && revive == 0,
                   seat = amount == 0 && revive == 1;
        if (!defib && !kit && !seat) return Verdict::bad_number;
        if (own) return defib ? Verdict::not_sender : Verdict::allow;
        const PlayerCharacter* p = w ? w->player(target) : nullptr;
        if (seat) return p ? Verdict::not_sender : Verdict::allow;
        if (p && p->has_position && s.has_position && !within(p->position, s.position, kRecoverReach)) return Verdict::too_far;
        return Verdict::allow;
    }
    }
    return Verdict::allow;
}

// fields_known: the class's field layout is the one the rule was written for (its serializer passed the port
// signatures); otherwise its field checks are skipped and only the sender rule applies. w: settings and players
// (nullable: those checks are skipped).
inline Verdict judge(const Rule& r, const Sender& s, const uint8_t* object, bool fields_known, const World* w = nullptr)
{
    if (s.local) return Verdict::allow;
    switch (r.need) {
    case Need::any: break;
    case Need::admin:
        if (!s.admin) return Verdict::not_admin;
        break;
    case Need::authorised:
        if (!s.admin && !s.authorised) return Verdict::not_authorised;
        break;
    case Need::host: return Verdict::not_host;
    }
    if (r.setting && !s.admin && !setting_on(w, r.setting)) return Verdict::setting_off;
    if (r.ceasefire && w && w->settings && w->settings[setting::ceasefire] && w->ceasefire_settled) return Verdict::ceasefire;
    if (!fields_known || !object) return Verdict::allow;
    for (const Field& f : r.fields) {
        const int width = field_width(f.kind);
        for (uint16_t i = 0; i < f.count; ++i) {
            const uint8_t* p = object + f.offset + width * i;
            switch (f.kind) {
            case FieldKind::none: break;
            case FieldKind::self_character_u32: {
                uint32_t v;
                memcpy(&v, p, sizeof v);
                if (!s.has_character) return Verdict::no_character;
                if (v != s.character_id) return Verdict::not_sender;
                break;
            }
            case FieldKind::finite_f32: {
                float v;
                memcpy(&v, p, sizeof v);
                if (!std::isfinite(v) || (f.hi > 0 && std::fabs(double(v)) > f.hi)) return Verdict::bad_number;
                break;
            }
            case FieldKind::finite_f64: {
                double v;
                memcpy(&v, p, sizeof v);
                if (!std::isfinite(v) || (f.hi > 0 && std::fabs(v) > f.hi)) return Verdict::bad_number;
                break;
            }
            case FieldKind::u32_range: {
                uint32_t v;
                memcpy(&v, p, sizeof v);
                if (double(v) < f.lo || double(v) > f.hi) return Verdict::bad_number;
                break;
            }
            case FieldKind::near_f64:
                if (!near_sender(s, p, f.hi)) return s.has_position ? Verdict::too_far : Verdict::no_character;
                break;
            case FieldKind::bomb_position: {
                const uint8_t* o = object;
                uint32_t vehicle, body, attached;
                memcpy(&vehicle, o + 0x10, 4);
                memcpy(&body, o + 0x14, 4);
                memcpy(&attached, o + 0x28, 4);
                if ((vehicle == 0xffffffffu || body == 0xffffffffu) && attached == 0xffffffffu && !near_sender(s, o + 0x90, f.hi))
                    return s.has_position ? Verdict::too_far : Verdict::no_character;
                break;
            }
            case FieldKind::safe_path: {
                const char* data;
                uint32_t n;
                memcpy(&data, p, sizeof data);
                memcpy(&n, p + 8, sizeof n);
                if (!path_is_safe(data, n)) return Verdict::bad_path;
                break;
            }
            }
        }
    }
    return judge_special(r, s, object, w);
}

inline bool vehicle_group_ok(const uint8_t* world, uint32_t vehicle)
{
    auto ring = [](const uint8_t* r, uint8_t* const*& data, uint32_t& cap, uint32_t& first, uint32_t& count) {
        memcpy(&data, r, sizeof data);
        memcpy(&cap, r + 8, 4);
        memcpy(&first, r + 0xc, 4);
        memcpy(&count, r + 0x10, 4);
        return data && cap && count <= cap;
    };
    uint8_t* const* vehicles;
    uint32_t vcap, vfirst, vcount;
    if (!world || !ring(world + 0x30, vehicles, vcap, vfirst, vcount)) return true;
    for (uint32_t i = 0; i < vcount; ++i) {
        const uint8_t* v = vehicles[(vfirst + i) % vcap];
        if (!v || u32_of(v, 4) != vehicle) continue;
        const uint32_t group = u32_of(v, 8);
        uint8_t* const* groups;
        uint32_t gcap, gfirst, gcount;
        if (!ring(world + 0x18, groups, gcap, gfirst, gcount)) return false;
        for (uint32_t j = 0; j < gcount; ++j) {
            const uint8_t* g = groups[(gfirst + j) % gcap];
            if (g && u32_of(g, 0xc4) == group) return true;
        }
        return false;
    }
    return true;
}

// --- connection messages ------------------------------------------------------------------------------------------

struct Connection {
    uint16_t peer = 0;
    bool local = false;
    bool admin = false, authorised = false;
    int state = 0;
};

enum class MessageKind : uint8_t { other, handshake, set_loaded, request, mod_download, spawn_vehicle };

enum class Gate : uint8_t { allow, again, no_handshake, not_joined, not_authorised, too_many, bad_spawn, join_again,
                           spawning_off };

inline const char* gate_text(Gate g)
{
    switch (g) {
    case Gate::allow: return "allowed";
    case Gate::again: return "handshake again on a connection already accepted";
    case Gate::no_handshake: return "join without an accepted handshake";
    case Gate::not_joined: return "before joining";
    case Gate::not_authorised: return "vehicle spawn by a player who isn't authorised";
    case Gate::too_many: return "repeated mod download";
    case Gate::bad_spawn: return "vehicle spawn with an invalid position, size or part count";
    case Gate::join_again: return "a second join in one pass";
    case Gate::spawning_off: return "vehicle spawn while the vehicle_spawning setting is off";
    }
    return "?";
}

struct PassState {
    bool handshake_seen = false; // a handshake allowed earlier in this connection's queue this pass
    bool joined = false;         // a set_loaded allowed earlier this pass
};

constexpr int kModDownloadsPerConnection = 2;

// spawn_ok: the spawn message's own checks (position finite, every part count positive); true when its layout is
// unknown. downloads: mod downloads this connection already had.
inline Gate gate_message(MessageKind k, const Connection& c, PassState& pass, int downloads, bool spawn_needs_auth,
                         bool spawn_ok, bool spawning_on = true)
{
    if (c.local) return Gate::allow; // the host's own handshake runs while its record is already joined
    switch (k) {
    case MessageKind::other: return Gate::allow;
    case MessageKind::handshake:
        if (c.state != 0 || pass.handshake_seen || pass.joined) return Gate::again;
        pass.handshake_seen = true;
        return Gate::allow;
    case MessageKind::set_loaded:
        // An honest client sends it once, after the host's handshake reply, so never in the same pass as its handshake.
        if (pass.joined) return Gate::join_again;
        if (c.state != 1 || pass.handshake_seen) return Gate::no_handshake;
        pass.joined = true;
        return Gate::allow;
    case MessageKind::request: return Gate::allow; // the sender id is fixed instead; unjoined senders aren't found
    case MessageKind::mod_download:
        if (c.state < 1) return Gate::not_joined;
        if (downloads >= kModDownloadsPerConnection) return Gate::too_many;
        return Gate::allow;
    case MessageKind::spawn_vehicle:
        if (c.state != 2) return Gate::not_joined;
        if (spawn_needs_auth && !c.admin && !c.authorised) return Gate::not_authorised;
        if (!spawning_on && !c.admin) return Gate::spawning_off;
        if (!spawn_ok) return Gate::bad_spawn;
        return Gate::allow;
    }
    return Gate::allow;
}

constexpr int32_t kMaxPartCount = 1000000;
inline bool part_counts_ok(const uint8_t* ring)
{
    const uint8_t* data;
    uint32_t cap, first, count;
    memcpy(&data, ring, sizeof data);
    memcpy(&cap, ring + 8, 4);
    memcpy(&first, ring + 0xc, 4);
    memcpy(&count, ring + 0x10, 4);
    if (count == 0) return true;
    if (!data || !cap || count > cap || count > 0x8000) return false;
    for (uint32_t i = 0; i < count; ++i) {
        int32_t n;
        memcpy(&n, data + size_t((first + i) % cap) * 0x18 + 0x10, 4);
        if (n < 1 || n > kMaxPartCount) return false;
    }
    return true;
}

// A token bucket per sender and rule: `rate` a second, at most `burst` saved up.
struct Bucket {
    double tokens = -1;
    uint32_t at_ms = 0;
    bool take(uint32_t now_ms, double rate, double burst)
    {
        if (tokens < 0) {
            tokens = burst;
        } else {
            tokens = tokens + (now_ms - at_ms) * rate / 1000.0;
            if (tokens > burst) tokens = burst;
        }
        at_ms = now_ms;
        if (tokens < 1) return false;
        tokens -= 1;
        return true;
    }
};

// Last time each (sender, rule, key) was allowed, each entry kept for its own rule's window. The key (a vehicle id) is
// the client's choice, so a sender has at most kPerPeer live entries (new keys past that are refused until old ones
// expire) and expired entries are pruned at most once a second: a client sending made-up ids can't grow the map or
// make every request walk it.
struct RepeatGate {
    struct Key {
        uint16_t peer;
        uint16_t rule;
        uint32_t key;
        bool operator<(const Key& o) const
        {
            return peer != o.peer ? peer < o.peer : rule != o.rule ? rule < o.rule : key < o.key;
        }
    };
    struct Seen {
        uint32_t at_ms, window_ms;
    };
    static constexpr uint32_t kPerPeer = 4096;
    std::map<Key, Seen> last;
    std::map<uint16_t, uint32_t> per_peer;
    uint32_t pruned_at = 0;
    bool pruned_once = false;
    bool allow(uint16_t peer, uint16_t rule, uint32_t key, uint32_t now_ms, uint32_t window_ms)
    {
        const Key k{peer, rule, key};
        auto it = last.find(k);
        if (it != last.end()) {
            if (now_ms - it->second.at_ms < it->second.window_ms) return false;
            it->second = {now_ms, window_ms};
            return true;
        }
        if (per_peer[peer] >= kPerPeer) {
            prune(now_ms);
            if (per_peer[peer] >= kPerPeer) return false;
        }
        last.emplace(k, Seen{now_ms, window_ms});
        ++per_peer[peer];
        return true;
    }
    // Drops expired entries (each by its own window); at most once a second.
    void prune(uint32_t now_ms)
    {
        if (pruned_once && now_ms - pruned_at < 1000) return;
        pruned_once = true;
        pruned_at = now_ms;
        for (auto it = last.begin(); it != last.end();) {
            if (now_ms - it->second.at_ms >= it->second.window_ms) {
                if (--per_peer[it->first.peer] == 0) per_peer.erase(it->first.peer);
                it = last.erase(it);
            } else {
                ++it;
            }
        }
    }
    // A player who left: its entries go (a new player can get its peer id).
    void forget(uint16_t peer)
    {
        last.erase(last.lower_bound(Key{peer, 0, 0}), last.upper_bound(Key{peer, 0xffff, 0xffffffffu}));
        per_peer.erase(peer);
    }
};

// A compressed blob in a message ({data, u32 size}: the u32 uncompressed size, then deflate data): its declared size
// within `max` and within deflate's ratio (~1032:1). The spawn's second blob is decompressed by the spawn code itself,
// which allocates the declared size and inflates into it whether or not the allocation succeeded.
constexpr uint32_t kMaxVehicleUnpack = 256u << 20;
inline bool compressed_blob_ok(const uint8_t* array, uint32_t max)
{
    const uint8_t* data;
    uint32_t size, declared;
    memcpy(&data, array, sizeof data);
    memcpy(&size, array + 8, 4);
    if (!data || size < 4) return true; // the game decompresses nothing
    memcpy(&declared, data, 4);
    return declared <= max && uint64_t(declared) <= uint64_t(size - 4) * 1032 + (1 << 16);
}

// Refusals logged per player: the first few, then one summary a minute (a client sending them in a loop must not
// fill the host's log).
struct LogBudget {
    uint32_t window_start = 0;
    int in_window = 0, suppressed = 0;
    static constexpr int kPerMinute = 5;
    // true: log this refusal. Sets *summary to the number suppressed in the window that just ended (0: none).
    bool take(uint32_t now_ms, int* summary)
    {
        *summary = 0;
        if (!window_start || now_ms - window_start >= 60000) {
            *summary = suppressed;
            window_start = now_ms ? now_ms : 1;
            in_window = 0;
            suppressed = 0;
        }
        if (in_window < kPerMinute) {
            ++in_window;
            return true;
        }
        ++suppressed;
        return false;
    }
};

inline int session_argument(const uint8_t* code, size_t n, uint32_t count_offset)
{
    // [base + disp32] memory operand at code[i] (optional REX, opcode, ModRM mod 10): its base register, or -1
    auto mem_base = [&](size_t i, size_t op_len, uint32_t disp) -> int {
        const bool rex = (code[i] & 0xf0) == 0x40;
        const size_t m = i + (rex ? 1 : 0) + op_len;
        if (m + 5 > n || (code[m] & 0xc0) != 0x80 || (code[m] & 7) == 4) return -1; // mod 10, no SIB
        uint32_t d;
        memcpy(&d, code + m + 1, sizeof d);
        if (d != disp) return -1;
        return ((rex && (code[i] & 1)) ? 8 : 0) | (code[m] & 7);
    };
    // does the instruction-shaped bytes at code[i] write the 64-bit register r (8..15)?
    auto writes = [&](size_t i, int r) -> bool {
        if (i + 2 > n) return false;
        const uint8_t rex = code[i], op = code[i + 1];
        if ((rex & 0xf0) != 0x40 || !(rex & (r >= 8 ? 0x05 : 0))) return false;
        const int low = r & 7;
        if ((rex & 1) && (op == static_cast<uint8_t>(0xb8 + low) || op == static_cast<uint8_t>(0x58 + low))) return true; // mov r, imm / pop r
        if (i + 3 > n) return false;
        const uint8_t modrm = code[i + 2];
        const bool reg_is_r = (rex & 4) && ((modrm >> 3) & 7) == low;
        const bool rm_is_r = (rex & 1) && (modrm & 0xc7) == (0xc0 | low);
        static const uint8_t kToReg[] = {0x8b, 0x8d, 0x33, 0x03, 0x2b, 0x0b, 0x23, 0x13, 0x1b, 0x63, 0x87};
        static const uint8_t kToRm[] = {0x89, 0x31, 0x01, 0x29, 0x09, 0x21, 0x11, 0x19, 0x87, 0x81, 0x83, 0xc1, 0xd1, 0xd3, 0xf7, 0xff, 0xc7};
        for (uint8_t o : kToReg) if (op == o && reg_is_r) return true;
        for (uint8_t o : kToRm) if (op == o && rm_is_r) return true;
        if (op == 0x0f && i + 4 <= n) { // movzx / movsx / cmovcc r, r/m
            const uint8_t op2 = code[i + 2], m2 = code[i + 3];
            if ((op2 == 0xb6 || op2 == 0xb7 || op2 == 0xbe || op2 == 0xbf || (op2 & 0xf0) == 0x40) && (rex & 4) && ((m2 >> 3) & 7) == low)
                return true;
        }
        return false;
    };
    int arg_reg = -1;
    size_t at = 0;
    for (size_t i = 0; i + 7 <= n; ++i) {
        if ((code[i] & 0xf9) != 0x41 || code[i + 1] != 0x8b) continue; // REX.B (no W), mov r32, r/m32
        const int base = mem_base(i, 1, count_offset);
        if (base != 8 && base != 9) continue;
        if (arg_reg >= 0) return -1;
        arg_reg = base;
        at = i;
    }
    if (arg_reg < 0) return -1;
    for (size_t i = 0; i < at; ++i)
        if (writes(i, arg_reg)) return -1;
    // 64-bit copies of the argument register in the entry: mov r64, r64 (8b: reg <- r/m, 89: r/m <- reg)
    uint16_t aliases = static_cast<uint16_t>(1u << arg_reg);
    for (size_t i = 0; i + 3 <= n; ++i) {
        const uint8_t rex = code[i], op = code[i + 1], modrm = code[i + 2];
        if ((rex & 0xf8) != 0x48 || (modrm & 0xc0) != 0xc0 || (op != 0x8b && op != 0x89)) continue;
        const int reg = ((rex & 4) ? 8 : 0) | ((modrm >> 3) & 7), rm = ((rex & 1) ? 8 : 0) | (modrm & 7);
        const int dst = op == 0x8b ? reg : rm, src = op == 0x8b ? rm : reg;
        if (aliases & (1u << src)) aliases = static_cast<uint16_t>(aliases | (1u << dst));
    }
    // the ring's other fields: mov r64, [b + data] / mov r32, [b + head] / div dword [b + capacity]
    int confirmed = 0;
    for (size_t i = 0; i + 7 <= n; ++i) {
        if (i > 0 && (code[i - 1] & 0xf0) == 0x40) continue; // the opcode of a REX-prefixed instruction, not a start
        int base = -1;
        if (code[i + ((code[i] & 0xf0) == 0x40 ? 1 : 0)] == 0x8b) {
            base = mem_base(i, 1, count_offset - 0x10);
            if (base < 0) base = mem_base(i, 1, count_offset - 4);
        } else if (code[i + ((code[i] & 0xf0) == 0x40 ? 1 : 0)] == 0xf7) {
            base = mem_base(i, 1, count_offset - 8);
        }
        if (base < 0 || base == 4 || base == 5) continue; // rsp / rbp: a local
        if (!(aliases & (1u << base))) return -1;          // the ring read through something else
        ++confirmed;
    }
    return confirmed ? arg_reg - 6 : -1;
}

} // namespace host_guard
