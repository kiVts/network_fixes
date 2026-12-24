
#include "hooks.h"
#include "log.h"
#include "sdk.h"
#include "game.h"
#include "net_shared.h"
#include "own_actions.h"
#include "resolve.h"

#include <windows.h>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <deque>
#include <initializer_list>
#include <mutex>
#include <vector>

// own_echo.cpp
bool net_own_seat(const void* game, const void* ctx, const void** seat, uint8_t** buttons, const uint8_t** pressed);
void net_seat_keys_elsewhere(bool on);

namespace {

constexpr uintptr_t kTickMessages = 0x14085aeb0, kQueuePush = 0x140234890, kIsHost = 0x140ceb6ff;
constexpr size_t kCtxQueue = 0x340, kCtxLocalPeer = 0x338, kGameWorld = 0xce190, kWorldSub = 0x38;
size_t g_ctx_queue = kCtxQueue, g_ctx_peer = kCtxLocalPeer, g_game_world = kGameWorld;
constexpr size_t g_world_sub = kWorldSub;
constexpr size_t kScanBytes = 0xA000;

enum Kind { kAttach, kDetach, kSfx, kInteract, kButton, kFloat, kLadderOn, kLadderOff, kScopeOn, kScopeOff, kDoor, kAnim, kKinds };
const char* const kNames[kKinds] = {"seat enter", "seat leave", "tool sound", "interactable", "button", "dial / slider",
                                    "ladder grab", "ladder leave", "scope raise", "scope lower", "door", "animation"};
constexpr uintptr_t kVt[kKinds] = {0x140af0ec0, 0x140b838a0, 0x140b58680, 0x140b3eb50, 0x140b053c8, 0x140b06dc0,
                                   0x140b69c40, 0x140b5ada0, 0x140b4b268, 0x140b54838, 0x140b114a0, 0x140b7bbb8};
constexpr size_t kLen[kKinds] = {0x18, 4, 0x24, 5, 0x28, 0x1c, 0x1c, 0x10, 0x14, 0, 0x16, 8};
// on / off pairs: they install together, and a mismatch drops the waiting copies of both (the host's order wins)
constexpr int kGroup[kKinds] = {1, 1, 0, 0, 0, 0, 2, 2, 3, 3, 0, 0};

struct Action {
    Kind kind;
    uint8_t d[0x28];
    ULONGLONG at;
    char name[64]; // a sound's name
};

struct GameString {
    const char* text;
    uint32_t len, cap;
};

// A sound name's key in the fields (FNV-1a hash at d + 8, length at d + 0x10, d + 0x14 zero) and, with `copy`, its text.
// false: unreadable or longer than Action::name (that sound isn't played early; its echo plays it).
bool name_key(uint8_t* d, const void* str, char* copy, size_t cap)
{
    __try {
        const GameString* g = static_cast<const GameString*>(str);
        if (!g || (!g->text && g->len) || g->len >= cap) return false;
        uint64_t h = 1469598103934665603ull;
        for (uint32_t i = 0; i < g->len; i++) h = (h ^ uint8_t(g->text[i])) * 1099511628211ull;
        uint32_t len = g->len, zero = 0;
        memcpy(d + 8, &h, 8), memcpy(d + 0x10, &len, 4), memcpy(d + 0x14, &zero, 4);
        if (copy) {
            if (len) memcpy(copy, g->text, len);
            copy[len] = 0;
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

using Push_t = uint64_t(__fastcall*)(void* queue, void* item);
using Messages_t = uint64_t(__fastcall*)(void*, void*, void*, void*, void*, void*);
using Attach_t = uint64_t(__fastcall*)(void* w, void* ctx, uint32_t peer, uint32_t player, uint32_t vehicle, uint32_t body,
                                       const void* voxel, void* game_x);
using Detach_t = uint64_t(__fastcall*)(void* w, void* ctx, uint32_t peer, uint32_t player, void* game_x);
using Sfx_t = uint64_t(__fastcall*)(void* w, void* ctx, uint32_t a, uint32_t b, const void* name, uint32_t c, float f1, float f2);
using Interact_t = uint64_t(__fastcall*)(void* w, void* ctx, uint32_t peer, uint32_t id, uint32_t flag);
using Button_t = uint64_t(__fastcall*)(void* w, void* ctx, uint32_t peer, uint32_t a, uint32_t b, const void* v1, const void* v2,
                                       uint32_t c, uint32_t d);
using Float_t = uint64_t(__fastcall*)(void* w, void* ctx, void* game_x, uint32_t peer, uint32_t a, uint32_t b, const void* v,
                                      float f, uint32_t e);
using LadderOn_t = uint64_t(__fastcall*)(void* w, void* ctx, uint32_t peer, uint32_t a, uint32_t b, uint32_t c, const void* v,
                                         uint32_t d);
using LadderOff_t = uint64_t(__fastcall*)(void* w, void* ctx, uint32_t peer, uint32_t a, const void* v);
using ScopeOn_t = uint64_t(__fastcall*)(void* w, void* ctx, uint32_t peer, uint32_t a, uint32_t b, const void* v);
using ScopeOff_t = uint64_t(__fastcall*)(void* w, void* ctx, uint32_t peer);
using Door_t = uint64_t(__fastcall*)(void* w, void* ctx, void* game_x1, void* game_x2, uint32_t peer, uint32_t a, uint32_t b,
                                     const void* v, uint32_t c, uint32_t d);

Push_t g_push = nullptr;
Messages_t g_messages = nullptr;
void* g_fn[kKinds] = {}; // the handlers (live)
uintptr_t g_vt[kKinds] = {};
const volatile uint8_t* g_is_host = nullptr;
size_t g_game_x = 0;
size_t g_game_door = 0;
bool g_on[kKinds] = {};

std::mutex g_mu;
std::deque<Action> g_pending; // queued requests not applied yet
std::deque<Action> g_waiting; // applied locally, echo not back yet (in order)
uint8_t* g_ctx = nullptr;     // the tick-message handler's 3rd argument (holds the request queue)
// own animation: read from case 0xc's code at install
using Lookup_t = uint8_t*(__fastcall*)(void* ctx, uint32_t peer);
using Deref_t = uint8_t*(__fastcall*)(void* handle);
using SetWord_t = void(__fastcall*)(void* comp, const uint32_t* v);
using SetByte_t = void(__fastcall*)(void* comp, uint32_t v);
Deref_t g_deref = nullptr;
SetWord_t g_set_a = nullptr, g_set_b = nullptr;
SetByte_t g_set_c = nullptr, g_set_d = nullptr, g_set_e = nullptr;
constexpr size_t kPlayerObj = 0x98, kObjHandle = 0x90, kCharAnim = 0x290, kCharAnimByte = 0x43d;
size_t g_char_anim = kCharAnim, g_char_anim_byte = kCharAnimByte; // the running build's (install)
size_t g_player_obj = kPlayerObj;
bool g_anim_local = false; // our own animation has been applied here: the host's echoes of it are stale
uint8_t* g_game = nullptr;    // its 1st

// The player's clicks on vehicles and the keys of the seat (own_actions.h), under g_mu.
struct Request {
    Kind kind;
    uint8_t d[0x28];
};
using Clicks = own_actions::PartClicks<Request>;
bool g_repeats = true;
Clicks g_clicks;
own_actions::SeatKeys g_keys;
bool g_trace_keys = false;
uint64_t g_trace_message = 0;
char g_trace[400] = "";
void trace_keys(char what, const own_actions::Keys& k)
{
    if (!g_trace_keys) return;
    const size_t n = strlen(g_trace);
    snprintf(g_trace + n, sizeof g_trace - n, " %c%02llx", what, static_cast<unsigned long long>((k & own_actions::kCounted).w[0] >> 15 & 0xff));
}
const void* g_seat = nullptr;   // the seat the player is in
uint32_t g_seat_vehicle = 0;    // and its vehicle's id
uint64_t g_button_type = 0, g_keys_type = 0; // the request types as the game writes them, from its own requests
uintptr_t g_keys_request[2] = {}, g_keys_event[2] = {}; // set_input_buttons and set_input: both have the 16 bytes of keys
std::vector<const void*> g_own_items; // keys requests of ours on their way through the game's queues
size_t g_world_vehicles = 0;
uintptr_t g_button_vt = 0;      // the button part, its press method's definition field and button type
size_t g_part_definition = 0, g_button_kind = 0;
using Part_t = void**(__fastcall*)(void* body, const void* voxel);
Part_t g_part_at = nullptr;
using New_t = void*(__fastcall*)(size_t);
using AlignedNew_t = void*(__fastcall*)(size_t, size_t);
New_t g_new = nullptr;
AlignedNew_t g_aligned_new = nullptr;
thread_local bool tl_messages = false;                 // inside the game's tick-message handler
struct Left { uint32_t vehicle; uint64_t since; };
std::vector<Left> g_left;       // vehicles whose states are being left out, since when
std::atomic<uint64_t> g_left_out{0}, g_let_in{0}, g_repeated{0}, g_unsent{0}, g_lost_seats{0};

std::atomic<uint64_t> g_applied[kKinds], g_skipped[kKinds], g_mismatch[kKinds], g_aged{0};
std::atomic<uint64_t> g_last_log{0};

bool is_client() { return g_is_host && *g_is_host == 0; }
void* world_sub() { return reinterpret_cast<uint8_t*>(*reinterpret_cast<uintptr_t*>(g_game + g_game_world)) + g_world_sub; }
uint32_t local_peer() { return *reinterpret_cast<uint16_t*>(g_ctx + g_ctx_peer); }
uint32_t u32(const uint8_t* p) { uint32_t v; memcpy(&v, p, 4); return v; }
float f32(const uint8_t* p) { float v; memcpy(&v, p, 4); return v; }

// ---- clicks and keys (own_actions.h) ----
bool is_click(int kind) { return kind == kButton || kind == kFloat || kind == kDoor; }

struct Ring {
    uint8_t* const* data;
    uint32_t cap, head, count;
};
uint8_t* ring_at(const Ring& r, uint32_t i) { return r.data[(r.head + i) % r.cap]; }

// A vehicle's entry in the world by its id (the handlers' own search) or by the vehicle itself; null: gone.
const uint8_t* vehicle_entry(uint32_t id, const void* vehicle = nullptr)
{
    if (!g_game || (!id && !vehicle)) return nullptr;
    __try {
        const auto* world = *static_cast<const uint8_t* const*>(world_sub());
        const Ring& r = *reinterpret_cast<const Ring*>(world + g_world_vehicles);
        if (!r.data || !r.cap || r.count > r.cap) return nullptr;
        for (uint32_t i = 0; i < r.count; ++i) {
            const uint8_t* v = ring_at(r, i);
            if (v && (vehicle ? *reinterpret_cast<const void* const*>(v + 8) == vehicle : u32(v + 4) == id)) return v;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return nullptr;
}

uint32_t vehicle_of(const void* part)
{
    __try {
        const auto* body = *reinterpret_cast<const uint8_t* const*>(static_cast<const uint8_t*>(part) + 0x28);
        const auto* world = *static_cast<const uint8_t* const*>(world_sub());
        const Ring& r = *reinterpret_cast<const Ring*>(world + g_world_vehicles);
        if (!body || !g_world_vehicles || !r.data || !r.cap || r.count > r.cap) return 0;
        for (uint32_t i = 0; i < r.count; ++i) {
            const uint8_t* v = ring_at(r, i);
            const auto* bodies = v ? *reinterpret_cast<const Ring* const*>(v + 8) : nullptr;
            if (!bodies || !bodies->data || !bodies->cap || bodies->count > bodies->cap) continue;
            for (uint32_t b = 0; b < bodies->count; ++b)
                if (ring_at(*bodies, b) == body) return u32(v + 4);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return 0;
}

// What a click does to the part it is on.
own_actions::Part part_kind(const uint8_t* d)
{
    using own_actions::Part;
    if (!g_part_at || !g_button_vt) return Part::other;
    const uint8_t* entry = vehicle_entry(u32(d));
    __try {
        if (!entry || u32(entry + 0x10) != 5) return Part::other;
        const auto* bodies = *reinterpret_cast<const Ring* const*>(entry + 8);
        if (!bodies || !bodies->data || !bodies->cap || u32(d + 4) >= bodies->count) return Part::other;
        uint8_t* body = ring_at(*bodies, u32(d + 4));
        alignas(8) uint8_t voxel[16] = {};
        for (int i = 0; i < 12; ++i) voxel[i] = d[8 + i];
        void** slot = body ? g_part_at(body, voxel) : nullptr;
        const auto* part = slot ? static_cast<const uint8_t*>(*slot) : nullptr;
        if (!part || *reinterpret_cast<const uintptr_t*>(part) != g_button_vt) return Part::other;
        const auto* definition = *reinterpret_cast<const uint8_t* const*>(part + g_part_definition);
        switch (definition ? u32(definition + g_button_kind) : ~0u) {
        case 0: case 2: return Part::held;  // push button, key switch
        case 1: case 3: return Part::flips; // toggle button, lockable button
        default: return Part::other;        // lever, keypads
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return Part::other;
    }
}

Clicks::Click click_of(Kind kind, const uint8_t* d)
{
    Clicks::Click c;
    c.vehicle = u32(d);
    memcpy(c.part.data(), d, 20); // vehicle, body, place
    c.part[20] = uint8_t(kind);
    c.press = kind != kButton || (d[0x14] && !d[0x24]);
    return c;
}

// A request of the game's kind, made as the game makes it: from its allocator, which it is given back to when sent.
uint8_t* make_request(uintptr_t vtable, uint64_t type, const void* fields, size_t bytes)
{
    constexpr size_t kRoom = 0x80; // more than either has
    auto* item = static_cast<uint8_t*>(g_new(kRoom));
    if (!item) return nullptr;
    memset(item, 0, kRoom);
    memcpy(item, &vtable, 8), memcpy(item + 8, &type, 8), memcpy(item + 0x10, fields, bytes);
    return item;
}
void repeat_button(const Request& r)
{
    auto* text = static_cast<char*>(g_aligned_new(0x20, 0x10));
    if (!text) return;
    *text = 0;
    uint8_t* item = make_request(g_vt[kButton], g_button_type, r.d, sizeof r.d);
    if (!item) return; // (the 32 bytes stay behind: there is no memory left anyway)
    const GameString label{text, 0, 0x20};
    memcpy(item + 0x38, &label, sizeof label);
    g_push(g_ctx + g_ctx_queue, item);
}

own_actions::Keys keys_at(const uint8_t* p)
{
    own_actions::Keys k;
    memcpy(k.w, p, sizeof k.w);
    return k;
}

// This player's keys among the events of the message about to be read, in their order.
constexpr int kMostKeys = 256;
int read_own_keys(const uint8_t* events, own_actions::Keys* out)
{
    int n = 0;
    __try {
        const Ring& r = *reinterpret_cast<const Ring*>(events);
        if (!r.data || !r.cap || r.count > r.cap) return 0;
        const auto peer = uint16_t(local_peer());
        for (uint32_t i = 0; i < r.count && n < kMostKeys; ++i) {
            const uint8_t* e = ring_at(r, i);
            const uintptr_t vt = e ? *reinterpret_cast<const uintptr_t*>(e) : 0;
            if (vt && (vt == g_keys_event[0] || vt == g_keys_event[1]) && *reinterpret_cast<const uint16_t*>(e + 0x10) == peer)
                memcpy(out[n++].w, e + 0x18, 16);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return n;
}
void own_keys_back(const uint8_t* events)
{
    static thread_local own_actions::Keys keys[kMostKeys];
    const int n = read_own_keys(events, keys);
    if (!n) return;
    std::lock_guard<std::mutex> l(g_mu);
    for (int i = 0; i < n; ++i) g_keys.echo(keys[i]), trace_keys('E', keys[i]);
}

void apply(const Action& a);

// After a tick's messages, before the tick runs: what is to be done here now, and what to send again.
void own_actions_step()
{
    const void* seat = nullptr;
    uint8_t* buttons = nullptr;
    const uint8_t* pressed = nullptr;
    const bool seated = net_own_seat(g_game, g_ctx, &seat, &buttons, &pressed); // (in a menu: still the same seat, but no input)
    std::vector<Request> now, again;
    own_actions::Keys keys, more;
    bool show_keys = false, more_keys = false;
    static uint64_t last = 0; // (update thread)
    const uint64_t now_ms = GetTickCount64();
    const int ms = last ? int(std::min<uint64_t>(now_ms - last, 1000)) : 0;
    last = now_ms;
    int depth = 0;
    const bool behind = playout_client_depth(depth) && depth > own_actions::kBehind;
    {
        std::lock_guard<std::mutex> l(g_mu);
        if (seat != g_seat) {
            g_seat = seat;
            g_keys.reset_seat();
            g_seat_vehicle = seat ? vehicle_of(seat) : 0;
            if (seat && !g_seat_vehicle) g_lost_seats.fetch_add(1, std::memory_order_relaxed);
        }
        g_keys.end_message(seated, ms, behind);
        g_clicks.end_message(ms, behind);
        g_clicks.show([&](const Request& r) { now.push_back(r); });
        if (g_keys.known()) {
            keys = g_keys.show();
            show_keys = seated;
        }
        if (seated && pressed && g_keys_type && g_keys.overdue(keys_at(pressed))) {
            trace_keys('H', g_keys.wanted());
            g_unsent.fetch_add(1, std::memory_order_relaxed);
        }
        if (g_keys_type) more_keys = g_keys.ask();
        more = g_keys.wanted();
        if (++g_trace_message; g_trace_keys && *g_trace) {
            swlog("keys m%llu%s%s", static_cast<unsigned long long>(g_trace_message), seated ? "" : " (no input)", g_trace);
            *g_trace = 0;
        }
        if (g_repeats && g_button_type)
            g_clicks.repeat([&](const Request& r) { again.push_back(r); }, [](uint32_t vehicle) { return vehicle_entry(vehicle) != nullptr; });
    }
    if (show_keys) memcpy(buttons, keys.w, sizeof keys.w);
    for (const Request& r : now) {
        Action a{r.kind, {}, 0, {}};
        memcpy(a.d, r.d, sizeof a.d);
        apply(a);
    }
    for (const Request& r : again) repeat_button(r);
    if (more_keys)
        if (uint8_t* item = make_request(g_keys_request[0], g_keys_type, more.w, sizeof more.w)) {
            {
                std::lock_guard<std::mutex> l(g_mu);
                if (g_own_items.size() >= 64) g_own_items.erase(g_own_items.begin()); // (never sent: the queue was emptied)
                g_own_items.push_back(item);
            }
            g_push(g_ctx + g_ctx_queue, item);
        }
    g_repeated.fetch_add(again.size() + more_keys, std::memory_order_relaxed);
}

// Whether a state of this vehicle that has just come is older than what the player did there.
bool older_than_ours(const void* vehicle)
{
    std::lock_guard<std::mutex> l(g_mu);
    if (g_left.empty() && !g_keys.waits() && g_clicks.idle()) return false;
    const uint8_t* entry = vehicle_entry(0, vehicle);
    const uint32_t id = entry ? u32(entry + 4) : 0;
    if (!id) return false;
    const uint64_t now = GetTickCount64();
    const bool waits = (g_seat && id == g_seat_vehicle && g_keys.waits()) || g_clicks.waits(id);
    size_t i = 0;
    while (i < g_left.size() && g_left[i].vehicle != id) ++i;
    if (waits && i == g_left.size()) g_left.push_back({id, now});
    const bool ours = g_seat && id == g_seat_vehicle;
    const bool settling = waits && ((ours && g_keys.waits(own_actions::kSettled)) || g_clicks.waits(id, own_actions::kSettled));
    const bool pending = waits && ((ours && g_keys.pending()) || g_clicks.pending(id));
    const bool out = waits && own_actions::leave_out(now - g_left[i].since, waits, settling, pending);
    if (!out && i < g_left.size()) g_left.erase(g_left.begin() + ptrdiff_t(i));
    if (waits) (out ? g_left_out : g_let_in).fetch_add(1, std::memory_order_relaxed);
    return out;
}

// Every vehicle state passes here (the game's reader, vehicle_state.cpp). Those the tick-message handler reads come over
// what the player did.
using State_t = void(__fastcall*)(void* vehicle, const void* context, void* archive, void* element);
State_t g_state = nullptr;
void __fastcall state_detour(void* vehicle, const void* context, void* archive, void* element)
{
    const auto* a = static_cast<const uint8_t*>(archive);
    const auto* c = static_cast<const uint8_t*>(context);
    if (tl_messages && a && u32(a + 0x20) == 1 && !a[0x24] && c && u32(c + 0x10) & 4 && older_than_ours(vehicle)) return;
    g_state(vehicle, context, archive, element);
}

uint64_t __fastcall push_detour(void* queue, void* item)
{
    if (item && g_ctx && g_keys_request[0] && is_client()) {
        const uintptr_t vt = *static_cast<uintptr_t*>(item);
        if (vt == g_keys_request[0] || vt == g_keys_request[1]) {
            std::lock_guard<std::mutex> l(g_mu);
            bool ours = false; // made in own_actions_step and leaving the player's queue now, after the game's own requests
            for (size_t i = 0; i < g_own_items.size() && !ours; ++i)
                if (g_own_items[i] == item) ours = true, g_own_items.erase(g_own_items.begin() + ptrdiff_t(i));
            if (ours) {
                const own_actions::Keys k = g_keys.leaving();
                trace_keys('R', k);
                memcpy(static_cast<uint8_t*>(item) + 0x10, k.w, sizeof k.w);
            } else {
                if (vt == g_keys_request[0]) g_keys_type = static_cast<uint64_t*>(item)[1];
                const own_actions::Keys k = g_keys.send(keys_at(static_cast<uint8_t*>(item) + 0x10));
                trace_keys('S', k);
                memcpy(static_cast<uint8_t*>(item) + 0x10, k.w, sizeof k.w);
            }
        }
    }
    if (item && g_ctx && queue == g_ctx + g_ctx_queue && is_client()) {
        uintptr_t vt = *static_cast<uintptr_t*>(item);
        for (int k = 0; k < kKinds; k++)
            if (vt == g_vt[k] && g_on[k]) {
                if (is_click(k)) {
                    Request r{Kind(k), {}};
                    memcpy(r.d, static_cast<uint8_t*>(item) + 0x10, kLen[k]);
                    if (k == kButton) g_button_type = static_cast<uint64_t*>(item)[1];
                    const own_actions::Part kind = k == kButton ? part_kind(r.d) : own_actions::Part::other;
                    std::lock_guard<std::mutex> l(g_mu);
                    g_clicks.sent(click_of(Kind(k), r.d), kind, r);
                    break;
                }
                Action a{Kind(k), {}, GetTickCount64(), {}};
                memcpy(a.d, static_cast<uint8_t*>(item) + 0x10, kLen[k]);
                if (k == kSfx && !name_key(a.d, static_cast<uint8_t*>(item) + 0x18, a.name, sizeof a.name)) break;
                std::lock_guard<std::mutex> l(g_mu);
                g_pending.push_back(a);
                break;
            }
    }
    return g_push(queue, item);
}

void apply(const Action& a)
{
    const uint8_t* d = a.d;
    void* w = world_sub();
    void* gx = g_game + g_game_x;
    uint32_t peer = local_peer();
    switch (a.kind) {
    case kAttach: reinterpret_cast<Attach_t>(g_fn[kAttach])(w, g_ctx, peer, u32(d), u32(d + 4), u32(d + 8), d + 0xc, gx); break;
    case kDetach: reinterpret_cast<Detach_t>(g_fn[kDetach])(w, g_ctx, peer, u32(d), gx); break;
    case kSfx: {
        GameString name{a.name, u32(d + 0x10), u32(d + 0x10) + 1};
        reinterpret_cast<Sfx_t>(g_fn[kSfx])(w, g_ctx, u32(d), u32(d + 4), &name, d[0x18], f32(d + 0x1c), f32(d + 0x20));
        break;
    }
    case kInteract: reinterpret_cast<Interact_t>(g_fn[kInteract])(w, g_ctx, peer, u32(d), d[4]); break;
    case kButton:
        reinterpret_cast<Button_t>(g_fn[kButton])(w, g_ctx, peer, u32(d), u32(d + 4), d + 8, d + 0x18, d[0x14], d[0x24]);
        break;
    case kFloat:
        reinterpret_cast<Float_t>(g_fn[kFloat])(w, g_ctx, gx, peer, u32(d), u32(d + 4), d + 8, f32(d + 0x14), u32(d + 0x18));
        break;
    case kLadderOn:
        reinterpret_cast<LadderOn_t>(g_fn[kLadderOn])(w, g_ctx, peer, u32(d), u32(d + 4), u32(d + 8), d + 0xc, u32(d + 0x18));
        break;
    case kLadderOff: reinterpret_cast<LadderOff_t>(g_fn[kLadderOff])(w, g_ctx, peer, u32(d), d + 4); break;
    case kScopeOn: reinterpret_cast<ScopeOn_t>(g_fn[kScopeOn])(w, g_ctx, peer, u32(d), u32(d + 4), d + 8); break;
    case kScopeOff: reinterpret_cast<ScopeOff_t>(g_fn[kScopeOff])(w, g_ctx, peer); break;
    case kDoor:
        reinterpret_cast<Door_t>(g_fn[kDoor])(w, g_ctx, g_game + g_game_door, gx, peer, u32(d), u32(d + 4), d + 8, d[0x14], d[0x15]);
        break;
    case kAnim: {
        uint8_t* player = reinterpret_cast<Lookup_t>(g_fn[kAnim])(g_ctx, peer);
        uint8_t* obj = player ? *reinterpret_cast<uint8_t**>(player + g_player_obj) : nullptr;
        uint8_t* h = obj ? g_deref(obj + kObjHandle) : nullptr;
        uint8_t* ch = h ? g_deref(h) : nullptr;
        if (!ch) return;
        uint32_t a16 = uint16_t(u32(d + 2)), b16 = uint16_t(u32(d));
        g_set_a(ch + g_char_anim, &a16);
        g_set_b(ch + g_char_anim, &b16);
        g_set_c(ch + g_char_anim, d[7]);
        g_set_d(ch + g_char_anim, d[4]);
        g_set_e(ch + g_char_anim, d[5]);
        ch[g_char_anim_byte] = d[6];
        g_anim_local = true;
        break;
    }
    default: break;
    }
    g_applied[a.kind].fetch_add(1, std::memory_order_relaxed);
}

// Equal as the handlers see them (padding bytes aren't compared).
bool same(Kind kind, const uint8_t* x, const uint8_t* y)
{
    switch (kind) {
    case kSfx: return !memcmp(x, y, 0x18) && x[0x18] == y[0x18] && !memcmp(x + 0x1c, y + 0x1c, 8);
    case kButton: return !memcmp(x, y, 0x14) && x[0x14] == y[0x14] && !memcmp(x + 0x18, y + 0x18, 12) && x[0x24] == y[0x24];
    default: return !memcmp(x, y, kLen[kind]);
    }
}

void maybe_log()
{
    uint64_t now = GetTickCount64(), last = g_last_log.load(std::memory_order_relaxed);
    if (!last) {
        g_last_log.compare_exchange_strong(last, now);
        return;
    }
    if (now - last < 30000 || !g_last_log.compare_exchange_strong(last, now)) return;
    char line[768] = "";
    int n = 0;
    uint64_t total = 0;
    for (int k = 0; k < kKinds; k++) {
        uint64_t a = g_applied[k].exchange(0), s = g_skipped[k].exchange(0), m = g_mismatch[k].exchange(0);
        total += a + m;
        if (a || m)
            n += snprintf(line + n, sizeof line - n, "%s%s %llu (%llu echoes skipped, %llu not matching)", n ? ", " : "",
                          kNames[k], (unsigned long long)a, (unsigned long long)s, (unsigned long long)m);
    }
    uint64_t aged = g_aged.exchange(0), left = g_left_out.exchange(0), let = g_let_in.exchange(0), repeated = g_repeated.exchange(0);
    if (const uint64_t lost = g_lost_seats.exchange(0))
        swlog("local first 30s: %llu seats taken whose vehicle wasn't found: older states of it are read over their keys", (unsigned long long)lost);
    if (total || aged || left || let || repeated)
        swlog("local first 30s: done locally: %s; %llu waiting copies dropped (120 s / 512 limit); clicks and seat keys: %llu vehicle "
              "states older than them left out (%llu read all the same after 15 s without one), %llu sent again as the host missed them, %llu key changes the game hadn't sent",
              n ? line : "-", (unsigned long long)aged, (unsigned long long)left, (unsigned long long)let,
              (unsigned long long)repeated, (unsigned long long)g_unsent.exchange(0));
}

uint64_t __fastcall messages_detour(void* game, void* a2, void* ctx, void* a4, void* a5, void* a6)
{
    if (game != g_game || ctx != g_ctx) {
        std::lock_guard<std::mutex> l(g_mu);
        g_pending.clear();
        g_waiting.clear();
        g_clicks.reset();
        g_keys.reset();
        g_own_items.clear();
        g_left.clear();
        g_seat = nullptr;
        g_seat_vehicle = 0;
        g_anim_local = false; // a new session: the host's state first, until we animate ourselves
        g_game = static_cast<uint8_t*>(game);
        g_ctx = static_cast<uint8_t*>(ctx);
    }
    std::deque<Action> todo;
    {
        std::lock_guard<std::mutex> l(g_mu);
        todo.swap(g_pending);
        ULONGLONG now = GetTickCount64();
        // The echo always comes (reliable stream) but can take as long as the client's backlog: after a join that's
        // 20-30 s of queued ticks. Dropping a copy early would apply the echo a second time (a toggle flipping back),
        // so the limits are only a safety net.
        while (!g_waiting.empty() && now - g_waiting.front().at > 120000) {
            g_waiting.pop_front();
            g_aged.fetch_add(1, std::memory_order_relaxed);
        }
    }
    if (is_client())
        for (const Action& a : todo) {
            apply(a);
            std::lock_guard<std::mutex> l(g_mu);
            if (a.kind == kAnim) continue; // animation: every own echo is skipped (anim_site)
            const size_t limit = a.kind == kSfx ? 1024 : 128;
            size_t same_kind = 0;
            for (const Action& w : g_waiting) same_kind += w.kind == a.kind;
            if (same_kind >= limit)
                for (auto it = g_waiting.begin(); it != g_waiting.end(); ++it)
                    if (it->kind == a.kind) {
                        g_waiting.erase(it);
                        g_aged.fetch_add(1, std::memory_order_relaxed);
                        break;
                    }
            g_waiting.push_back(a);
        }
    maybe_log();
    if (!is_client()) return g_messages(game, a2, ctx, a4, a5, a6);
    if (a5) own_keys_back(static_cast<const uint8_t*>(a5));
    tl_messages = true;
    const uint64_t r = g_messages(game, a2, ctx, a4, a5, a6);
    tl_messages = false;
    own_actions_step();
    return r;
}

// The host's copy of a click of ours: done here already, or about to be.
bool own_click(Kind kind, const uint8_t* fields)
{
    if (!g_on[kind]) return false;
    std::lock_guard<std::mutex> l(g_mu);
    const bool ours = g_clicks.echo(click_of(kind, fields), [&](const Request& r) { return r.kind == kind && same(kind, r.d, fields); });
    (ours ? g_skipped : g_mismatch)[kind].fetch_add(1, std::memory_order_relaxed);
    return ours;
}

// An event of `kind` with these request-ordered fields arrived; `ours` = it came from this player. true = already
// done here: skip it.
bool own_echo(Kind kind, const uint8_t* fields, bool ours)
{
    if (!ours || !g_on[kind]) return false;
    std::lock_guard<std::mutex> l(g_mu);
    size_t match = g_waiting.size();
    for (size_t i = 0; i < g_waiting.size(); ++i)
        if (g_waiting[i].kind == kind && same(kind, g_waiting[i].d, fields)) {
            match = i;
            break;
        }
    if (match < g_waiting.size()) {
        g_waiting.erase(g_waiting.begin() + ptrdiff_t(match));
        bool stale = false;
        for (size_t i = match; i-- > 0;) // older ones, back to front (erasing doesn't move those before)
            if (g_waiting[i].kind == kind) {
                g_waiting.erase(g_waiting.begin() + ptrdiff_t(i));
                stale = true;
            }
        if (stale) g_mismatch[kind].fetch_add(1, std::memory_order_relaxed);
        g_skipped[kind].fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    // No copy of ours matches (aged out, or the host changed it): the host's order wins, ours of the kind are stale.
    bool had = false;
    for (auto it = g_waiting.begin(); it != g_waiting.end();)
        if (it->kind == kind || (kGroup[kind] && kGroup[it->kind] == kGroup[kind])) { // the host's order wins: ours are stale
            it = g_waiting.erase(it);
            had = true;
        } else {
            ++it;
        }
    if (had) g_mismatch[kind].fetch_add(1, std::memory_order_relaxed);
    return false;
}

bool mine(void* ctx, uint32_t peer) { return is_client() && ctx == g_ctx && (peer & 0xffff) == local_peer(); }

uint64_t __fastcall attach_site(void* w, void* ctx, uint32_t peer, uint32_t player, uint32_t vehicle, uint32_t body,
                                const void* voxel, void* game_x)
{
    if (mine(ctx, peer)) {
        uint8_t f[0x18];
        memcpy(f, &player, 4), memcpy(f + 4, &vehicle, 4), memcpy(f + 8, &body, 4), memcpy(f + 0xc, voxel, 12);
        if (own_echo(kAttach, f, true)) return 0;
    }
    return reinterpret_cast<Attach_t>(g_fn[kAttach])(w, ctx, peer, player, vehicle, body, voxel, game_x);
}

uint64_t __fastcall detach_site(void* w, void* ctx, uint32_t peer, uint32_t player, void* game_x)
{
    if (mine(ctx, peer) && own_echo(kDetach, reinterpret_cast<const uint8_t*>(&player), true)) return 0;
    return reinterpret_cast<Detach_t>(g_fn[kDetach])(w, ctx, peer, player, game_x);
}

uint64_t __fastcall sfx_site(void* w, void* ctx, uint32_t a, uint32_t b, const void* name, uint32_t c, float f1, float f2)
{
    if (is_client() && ctx == g_ctx) {
        uint8_t f[0x24] = {};
        memcpy(f, &a, 4), memcpy(f + 4, &b, 4);
        f[0x18] = uint8_t(c);
        memcpy(f + 0x1c, &f1, 4), memcpy(f + 0x20, &f2, 4);
        // a sound event carries no peer: only an exact copy of one we played counts as ours
        bool ours = false;
        if (name_key(f, name, nullptr, sizeof(Action::name))) {
            std::lock_guard<std::mutex> l(g_mu);
            for (const Action& x : g_waiting)
                if (x.kind == kSfx && same(kSfx, x.d, f)) {
                    ours = true;
                    break;
                }
        }
        if (ours && own_echo(kSfx, f, true)) return 0;
    }
    return reinterpret_cast<Sfx_t>(g_fn[kSfx])(w, ctx, a, b, name, c, f1, f2);
}

uint64_t __fastcall interact_site(void* w, void* ctx, uint32_t peer, uint32_t id, uint32_t flag)
{
    if (mine(ctx, peer)) {
        uint8_t f[5];
        memcpy(f, &id, 4);
        f[4] = uint8_t(flag);
        if (own_echo(kInteract, f, true)) return 0;
    }
    return reinterpret_cast<Interact_t>(g_fn[kInteract])(w, ctx, peer, id, flag);
}

uint64_t __fastcall button_site(void* w, void* ctx, uint32_t peer, uint32_t a, uint32_t b, const void* v1, const void* v2,
                                uint32_t c, uint32_t d)
{
    if (mine(ctx, peer)) {
        uint8_t f[0x28] = {};
        memcpy(f, &a, 4), memcpy(f + 4, &b, 4), memcpy(f + 8, v1, 12);
        f[0x14] = uint8_t(c);
        memcpy(f + 0x18, v2, 12);
        f[0x24] = uint8_t(d);
        if (own_click(kButton, f)) return 0;
    }
    return reinterpret_cast<Button_t>(g_fn[kButton])(w, ctx, peer, a, b, v1, v2, c, d);
}

uint64_t __fastcall float_site(void* w, void* ctx, void* game_x, uint32_t peer, uint32_t a, uint32_t b, const void* v, float fv,
                               uint32_t e)
{
    if (mine(ctx, peer)) {
        uint8_t f[0x1c];
        memcpy(f, &a, 4), memcpy(f + 4, &b, 4), memcpy(f + 8, v, 12), memcpy(f + 0x14, &fv, 4), memcpy(f + 0x18, &e, 4);
        if (own_click(kFloat, f)) return 0;
    }
    return reinterpret_cast<Float_t>(g_fn[kFloat])(w, ctx, game_x, peer, a, b, v, fv, e);
}

uint64_t __fastcall ladder_on_site(void* w, void* ctx, uint32_t peer, uint32_t a, uint32_t b, uint32_t c, const void* v,
                                   uint32_t dd)
{
    if (mine(ctx, peer)) {
        uint8_t f[0x1c];
        memcpy(f, &a, 4), memcpy(f + 4, &b, 4), memcpy(f + 8, &c, 4), memcpy(f + 0xc, v, 12), memcpy(f + 0x18, &dd, 4);
        if (own_echo(kLadderOn, f, true)) return 0;
    }
    return reinterpret_cast<LadderOn_t>(g_fn[kLadderOn])(w, ctx, peer, a, b, c, v, dd);
}

uint64_t __fastcall ladder_off_site(void* w, void* ctx, uint32_t peer, uint32_t a, const void* v)
{
    if (mine(ctx, peer)) {
        uint8_t f[0x10];
        memcpy(f, &a, 4), memcpy(f + 4, v, 12);
        if (own_echo(kLadderOff, f, true)) return 0;
    }
    return reinterpret_cast<LadderOff_t>(g_fn[kLadderOff])(w, ctx, peer, a, v);
}

uint64_t __fastcall scope_on_site(void* w, void* ctx, uint32_t peer, uint32_t a, uint32_t b, const void* v)
{
    if (mine(ctx, peer)) {
        uint8_t f[0x14];
        memcpy(f, &a, 4), memcpy(f + 4, &b, 4), memcpy(f + 8, v, 12);
        if (own_echo(kScopeOn, f, true)) return 0;
    }
    return reinterpret_cast<ScopeOn_t>(g_fn[kScopeOn])(w, ctx, peer, a, b, v);
}

uint64_t __fastcall scope_off_site(void* w, void* ctx, uint32_t peer)
{
    uint8_t none = 0;
    if (mine(ctx, peer) && own_echo(kScopeOff, &none, true)) return 0;
    return reinterpret_cast<ScopeOff_t>(g_fn[kScopeOff])(w, ctx, peer);
}

uint64_t __fastcall door_site(void* w, void* ctx, void* gx1, void* gx2, uint32_t peer, uint32_t a, uint32_t b, const void* v,
                              uint32_t c, uint32_t dd)
{
    if (mine(ctx, peer)) {
        uint8_t f[0x16];
        memcpy(f, &a, 4), memcpy(f + 4, &b, 4), memcpy(f + 8, v, 12);
        f[0x14] = uint8_t(c), f[0x15] = uint8_t(dd);
        if (own_click(kDoor, f)) return 0;
    }
    return reinterpret_cast<Door_t>(g_fn[kDoor])(w, ctx, gx1, gx2, peer, a, b, v, c, dd);
}

// case 0xc's player lookup: the own player's animation echo is stale once we animate it ourselves
uint8_t* __fastcall anim_site(void* ctx, uint32_t peer)
{
    if (g_anim_local && is_client() && ctx == g_ctx && (peer & 0xffff) == local_peer()) {
        g_skipped[kAnim].fetch_add(1, std::memory_order_relaxed);
        return nullptr; // the case leaves without touching the character
    }
    return reinterpret_cast<Lookup_t>(g_fn[kAnim])(ctx, peer);
}

uint8_t* alloc_near(uintptr_t target, size_t size)
{
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    uintptr_t gran = si.dwAllocationGranularity;
    for (uintptr_t d = gran; d < 0x70000000; d += gran)
        for (uintptr_t a : {target - d, target + d}) {
            a &= ~(gran - 1);
            if (void* m = VirtualAlloc(reinterpret_cast<void*>(a), size, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE))
                return static_cast<uint8_t*>(m);
        }
    return nullptr;
}

constexpr uint16_t W = 0x100, G0 = 0x101, G1 = 0x102, G2 = 0x103, G3 = 0x104, P0 = 0x105, P1 = 0x106, P2 = 0x107, P3 = 0x108;
const uint16_t kAttachDetach[] = {
    0x41, 0x8B, 0x44, 0x24, 0x1C, 0x89, 0x44, 0x24, 0x28, 0x41, 0x8B, 0x44, 0x24, 0x18, 0x89, 0x44, 0x24, 0x20,
    0x45, 0x8B, 0x4C, 0x24, 0x14, 0x45, 0x0F, 0xB7, 0x44, 0x24, 0x10, 0x49, 0x8B, 0xD7,
    0xE8, W, W, W, W,                                                                                           // call attach
    0xE9, W, W, W, W,                                                                                           // jmp out
    0x49, 0x8D, 0x85, W, W, W, W,
    0x49, 0x8B, 0x8D, G0, G1, G2, G3, 0x48, 0x83, 0xC1, 0x38, 0x48, 0x89, 0x44, 0x24, 0x20,
    0x45, 0x8B, 0x4C, 0x24, 0x14, 0x45, 0x0F, 0xB7, 0x44, 0x24, 0x10, 0x49, 0x8B, 0xD7,
    0xE8, W, W, W, W}; // call detach
const uint16_t kSfxCall[] = {
    0xF3, 0x0F, 0x10, 0x40, 0x30, 0xF3, 0x0F, 0x11, 0x44, 0x24, 0x38, 0xF3, 0x0F, 0x10, 0x48, 0x2C, 0xF3, 0x0F, 0x11,
    0x4C, 0x24, 0x30, 0x0F, 0xB6, 0x40, 0x28, 0x88, 0x44, 0x24, 0x28, 0x48, 0x89, 0x54, 0x24, 0x20, 0x45, 0x8B, 0x4C,
    0x24, 0x14, 0x45, 0x8B, 0x44, 0x24, 0x10, 0x49, 0x8B, 0xD7, 0xE8, W, W, W, W};
const uint16_t kInteractCall[] = {
    0x49, 0x8B, 0x8D, G0, G1, G2, G3, 0x48, 0x83, 0xC1, 0x38, 0x0F, 0xB6, 0x40, 0x18, 0x88, 0x44, 0x24, 0x20,
    0x45, 0x8B, 0x4C, 0x24, 0x14, 0x45, 0x0F, 0xB7, 0x44, 0x24, 0x10, 0x49, 0x8B, 0xD7, 0xE8, W, W, W, W};
const uint16_t kButtonCall[] = {
    0xF2, 0x0F, 0x10, 0x40, 0x2C, 0xF2, 0x0F, 0x11, 0x85, W, W, W, W, 0x8B, 0x40, 0x34, 0x89, 0x85, W, W, W, W,
    0xF2, 0x41, 0x0F, 0x10, 0x44, 0x24, 0x1C, 0xF2, 0x0F, 0x11, 0x85, W, W, W, W, 0x41, 0x8B, 0x44, 0x24, 0x24, 0x89,
    0x85, W, W, W, W, 0x49, 0x8B, 0x8D, G0, G1, G2, G3, 0x48, 0x83, 0xC1, 0x38, 0x41, 0x0F, 0xB6, 0x44, 0x24,
    0x38, 0x88, 0x44, 0x24, 0x40, 0x41, 0x0F, 0xB6, 0x44, 0x24, 0x28, 0x88, 0x44, 0x24, 0x38, 0x48, 0x8D, 0x85, W, W,
    W, W, 0x48, 0x89, 0x44, 0x24, 0x30, 0x48, 0x8D, 0x85, W, W, W, W, 0x48, 0x89, 0x44, 0x24, 0x28, 0x41, 0x8B, 0x44,
    0x24, 0x18, 0x89, 0x44, 0x24, 0x20, 0x45, 0x8B, 0x4C, 0x24, 0x14, 0x45, 0x0F, 0xB7, 0x44, 0x24, 0x10, 0x49, 0x8B,
    0xD7, 0xE8, W, W, W, W};
const uint16_t kFloatCall[] = {
    0xF2, 0x0F, 0x10, 0x40, 0x1C, 0xF2, 0x0F, 0x11, 0x85, W, W, W, W, 0x8B, 0x40, 0x24, 0x89, 0x85, W, W, W, W,
    0x4D, 0x8D, 0x85, W, W, W, W, 0x49, 0x8B, 0x8D, G0, G1, G2, G3, 0x48, 0x83, 0xC1, 0x38, 0x41, 0x8B, 0x44,
    0x24, 0x2C, 0x89, 0x44, 0x24, 0x40, 0xF3, 0x41, 0x0F, 0x10, 0x44, 0x24, 0x28, 0xF3, 0x0F, 0x11, 0x44, 0x24, 0x38,
    0x48, 0x8D, 0x85, W, W, W, W, 0x48, 0x89, 0x44, 0x24, 0x30, 0x41, 0x8B, 0x44, 0x24, 0x18, 0x89, 0x44, 0x24, 0x28,
    0x41, 0x8B, 0x44, 0x24, 0x14, 0x89, 0x44, 0x24, 0x20, 0x45, 0x0F, 0xB7, 0x4C, 0x24, 0x10, 0x49, 0x8B, 0xD7, 0xE8,
    W, W, W, W};

const uint16_t kLadderOnCall[] = {
    0xF2, 0x0F, 0x10, 0x40, 0x20, 0xF2, 0x0F, 0x11, 0x85, W, W, W, W, 0x8B, 0x40, 0x28, 0x89, 0x85, W, W, W, W,
    0x49, 0x8B, 0x8D, G0, G1, G2, G3, 0x48, 0x83, 0xC1, 0x38, 0x41, 0x8B, 0x44, 0x24, 0x2C, 0x89, 0x44, 0x24,
    0x38, 0x48, 0x8D, 0x85, W, W, W, W, 0x48, 0x89, 0x44, 0x24, 0x30, 0x41, 0x8B, 0x44, 0x24, 0x1C, 0x89, 0x44, 0x24,
    0x28, 0x41, 0x8B, 0x44, 0x24, 0x18, 0x89, 0x44, 0x24, 0x20, 0x45, 0x8B, 0x4C, 0x24, 0x14, 0x45, 0x0F, 0xB7, 0x44,
    0x24, 0x10, 0x49, 0x8B, 0xD7, 0xE8, W, W, W, W};
const uint16_t kLadderOffCall[] = {
    0xF2, 0x0F, 0x10, 0x40, 0x18, 0xF2, 0x0F, 0x11, 0x85, W, W, W, W, 0x8B, 0x40, 0x20, 0x89, 0x85, W, W, W, W,
    0x49, 0x8B, 0x8D, G0, G1, G2, G3, 0x48, 0x83, 0xC1, 0x38, 0x48, 0x8D, 0x85, W, W, W, W, 0x48, 0x89, 0x44,
    0x24, 0x20, 0x45, 0x8B, 0x4C, 0x24, 0x14, 0x45, 0x0F, 0xB7, 0x44, 0x24, 0x10, 0x49, 0x8B, 0xD7, 0xE8, W, W, W, W};
const uint16_t kScopeOnCall[] = {
    0xF2, 0x0F, 0x10, 0x40, 0x1C, 0xF2, 0x0F, 0x11, 0x85, W, W, W, W, 0x8B, 0x40, 0x24, 0x89, 0x85, W, W, W, W,
    0x49, 0x8B, 0x8D, G0, G1, G2, G3, 0x48, 0x83, 0xC1, 0x38, 0x48, 0x8D, 0x85, W, W, W, W, 0x48, 0x89, 0x44,
    0x24, 0x28, 0x41, 0x8B, 0x44, 0x24, 0x18, 0x89, 0x44, 0x24, 0x20, 0x45, 0x8B, 0x4C, 0x24, 0x14, 0x45, 0x0F, 0xB7,
    0x44, 0x24, 0x10, 0x49, 0x8B, 0xD7, 0xE8, W, W, W, W};
const uint16_t kScopeOffCall[] = {
    0x45, 0x8B, 0x4C, 0x24, 0x14, 0x45, 0x0F, 0xB7, 0x44, 0x24, 0x10, 0x49, 0x8B, 0xD7, 0xE8, W, W, W, W, // scope raise
    0xE9, W, W, W, W,                                                                                 // jmp out
    0x49, 0x8B, 0x8D, G0, G1, G2, G3, 0x48, 0x83, 0xC1, 0x38, 0x44, 0x0F, 0xB7, 0x40, 0x10, 0x49, 0x8B, 0xD7,
    0xE8, W, W, W, W};
const uint16_t kDoorCall[] = {
    0xF2, 0x0F, 0x10, 0x40, 0x1C, 0xF2, 0x0F, 0x11, 0x85, W, W, W, W, 0x8B, 0x40, 0x24, 0x89, 0x85, W, W, W, W,
    0x4D, 0x8D, 0x8D, W, W, W, W, 0x4D, 0x8D, 0x85, W, W, W, W, 0x49, 0x8B, 0x8D, G0, G1, G2, G3, 0x48, 0x83,
    0xC1, 0x38, 0x41, 0x0F, 0xB6, 0x44, 0x24, 0x29, 0x88, 0x44, 0x24, 0x48, 0x41, 0x0F, 0xB6, 0x44, 0x24, 0x28, 0x88,
    0x44, 0x24, 0x40, 0x48, 0x8D, 0x85, W, W, W, W, 0x48, 0x89, 0x44, 0x24, 0x38, 0x41, 0x8B, 0x44, 0x24, 0x18, 0x89,
    0x44, 0x24, 0x30, 0x41, 0x8B, 0x44, 0x24, 0x14, 0x89, 0x44, 0x24, 0x28, 0x41, 0x0F, 0xB7, 0x44, 0x24, 0x10, 0x66,
    0x89, 0x44, 0x24, 0x20, 0x49, 0x8B, 0xD7, 0xE8, W, W, W, W};

const uint16_t kAnimCase[] = {
    0x0F, 0xB7, 0x50, 0x10, 0x49, 0x8B, 0xCF, 0xE8, W, W, W, W, 0x48, 0x8B, 0xD8, 0x48, 0x85, 0xC0, 0x0F, 0x84, W, W, W, W,
    0x48, 0x8B, 0x88, P0, P1, P2, P3, 0x48, 0x85, 0xC9, 0x0F, 0x84, W, W, W, W, 0x48, 0x81, 0xC1, 0x90, 0x00, 0x00,
    0x00, 0xE8, W, W, W, W, 0x48, 0x85, 0xC0, 0x0F, 0x84, W, W, W, W, 0x48, 0x8B, 0x8B, P0, P1, P2, P3, 0x48, 0x81,
    0xC1, 0x90, 0x00, 0x00, 0x00, 0xE8, W, W, W, W, 0x48, 0x8B, 0xC8, 0xE8, W, W, W, W, 0x48, 0x85, 0xC0, 0x0F, 0x84, W,
    W, W, W, 0x48, 0x8B, 0x8B, P0, P1, P2, P3, 0x48, 0x81, 0xC1, 0x90, 0x00, 0x00, 0x00, 0xE8, W, W, W, W, 0x48,
    0x8B, 0xC8, 0xE8, W, W, W, W, 0x48, 0x8B, 0xF0, 0x41, 0x0F, 0xB7, 0x4C, 0x24, 0x14, 0x89, 0x4D, 0x78, 0x48, 0x8D, 0x55,
    0x78, 0x48, 0x8D, 0x88, 0x90, 0x02, 0x00, 0x00, 0xE8, W, W, W, W, 0x41, 0x0F, 0xB7, 0x54, 0x24, 0x12, 0x89, 0x55, 0x7C,
    0x48, 0x8D, 0x55, 0x7C, 0x48, 0x8D, 0x8E, 0x90, 0x02, 0x00, 0x00, 0xE8, W, W, W, W, 0x41, 0x0F, 0xB6, 0x54, 0x24, 0x19,
    0x48, 0x8D, 0x8E, 0x90, 0x02, 0x00, 0x00, 0xE8, W, W, W, W, 0x41, 0x0F, 0xB6, 0x54, 0x24, 0x16, 0x48, 0x8D, 0x8E, 0x90,
    0x02, 0x00, 0x00, 0xE8, W, W, W, W, 0x41, 0x0F, 0xB6, 0x54, 0x24, 0x17, 0x48, 0x8D, 0x8E, 0x90, 0x02, 0x00, 0x00, 0xE8,
    W, W, W, W, 0x41, 0x0F, 0xB6, 0x44, 0x24, 0x18, 0x88, 0x86, 0x3D, 0x04, 0x00, 0x00};

const uint16_t kAttachDetach2[] = {
    0x41, 0x8B, 0x45, 0x1C, 0x89, 0x44, 0x24, 0x28, 0x41, 0x8B, 0x45, 0x18, 0x89, 0x44, 0x24, 0x20, 0x45, 0x8B, 0x4D,
    0x14, 0x45, 0x0F, 0xB7, 0x45, 0x10, 0x49, 0x8B, 0xD6, 0xE8, W, W, W, W, 0xE9, W, W, W, W, 0x49, 0x8D, 0x84, 0x24, W,
    W, W, W, 0x49, 0x8B, 0x8C, 0x24, G0, G1, G2, G3, 0x48, 0x83, 0xC1, 0x38, 0x48, 0x89, 0x44, 0x24, 0x20, 0x45, 0x8B,
    0x4D, 0x14, 0x45, 0x0F, 0xB7, 0x45, 0x10, 0x49, 0x8B, 0xD6, 0xE8, W, W, W, W};
const uint16_t kSfxCall2[] = {
    0xF3, 0x0F, 0x10, 0x40, 0x30, 0xF3, 0x0F, 0x11, 0x44, 0x24, 0x38, 0xF3, 0x0F, 0x10, 0x48, 0x2C, 0xF3, 0x0F, 0x11,
    0x4C, 0x24, 0x30, 0x0F, 0xB6, 0x40, 0x28, 0x88, 0x44, 0x24, 0x28, 0x48, 0x89, 0x54, 0x24, 0x20, 0x45, 0x8B, 0x4D,
    0x14, 0x45, 0x8B, 0x45, 0x10, 0x49, 0x8B, 0xD6, 0xE8, W, W, W, W};
const uint16_t kInteractCall2[] = {
    0x49, 0x8B, 0x8C, 0x24, G0, G1, G2, G3, 0x48, 0x83, 0xC1, 0x38, 0x0F, 0xB6, 0x40, 0x18, 0x88, 0x44, 0x24, 0x20,
    0x45, 0x8B, 0x4D, 0x14, 0x45, 0x0F, 0xB7, 0x45, 0x10, 0x49, 0x8B, 0xD6, 0xE8, W, W, W, W};
const uint16_t kButtonCall2[] = {
    0xF2, 0x0F, 0x10, 0x40, 0x2C, 0xF2, 0x0F, 0x11, 0x85, W, W, W, W, 0x8B, 0x40, 0x34, 0x89, 0x85, W, W, W, W, 0xF2,
    0x41, 0x0F, 0x10, 0x45, 0x1C, 0xF2, 0x0F, 0x11, 0x85, W, W, W, W, 0x41, 0x8B, 0x45, 0x24, 0x89, 0x85, W, W, W, W,
    0x49, 0x8B, 0x8C, 0x24, G0, G1, G2, G3, 0x48, 0x83, 0xC1, 0x38, 0x41, 0x0F, 0xB6, 0x45, 0x38, 0x88, 0x44, 0x24,
    0x40, 0x41, 0x0F, 0xB6, 0x45, 0x28, 0x88, 0x44, 0x24, 0x38, 0x48, 0x8D, 0x85, W, W, W, W, 0x48, 0x89, 0x44, 0x24,
    0x30, 0x48, 0x8D, 0x85, W, W, W, W, 0x48, 0x89, 0x44, 0x24, 0x28, 0x41, 0x8B, 0x45, 0x18, 0x89, 0x44, 0x24, 0x20,
    0x45, 0x8B, 0x4D, 0x14, 0x45, 0x0F, 0xB7, 0x45, 0x10, 0x49, 0x8B, 0xD6, 0xE8, W, W, W, W};
const uint16_t kFloatCall2[] = {
    0xF2, 0x0F, 0x10, 0x40, 0x1C, 0xF2, 0x0F, 0x11, 0x85, W, W, W, W, 0x8B, 0x40, 0x24, 0x89, 0x85, W, W, W, W, 0x4D,
    0x8D, 0x84, 0x24, W, W, W, W, 0x49, 0x8B, 0x8C, 0x24, G0, G1, G2, G3, 0x48, 0x83, 0xC1, 0x38, 0x41, 0x8B, 0x45,
    0x2C, 0x89, 0x44, 0x24, 0x40, 0xF3, 0x41, 0x0F, 0x10, 0x45, 0x28, 0xF3, 0x0F, 0x11, 0x44, 0x24, 0x38, 0x48, 0x8D,
    0x85, W, W, W, W, 0x48, 0x89, 0x44, 0x24, 0x30, 0x41, 0x8B, 0x45, 0x18, 0x89, 0x44, 0x24, 0x28, 0x41, 0x8B, 0x45,
    0x14, 0x89, 0x44, 0x24, 0x20, 0x45, 0x0F, 0xB7, 0x4D, 0x10, 0x49, 0x8B, 0xD6, 0xE8, W, W, W, W};
const uint16_t kLadderOnCall2[] = {
    0xF2, 0x0F, 0x10, 0x40, 0x20, 0xF2, 0x0F, 0x11, 0x85, W, W, W, W, 0x8B, 0x40, 0x28, 0x89, 0x85, W, W, W, W, 0x49,
    0x8B, 0x8C, 0x24, G0, G1, G2, G3, 0x48, 0x83, 0xC1, 0x38, 0x41, 0x8B, 0x45, 0x2C, 0x89, 0x44, 0x24, 0x38, 0x48,
    0x8D, 0x85, W, W, W, W, 0x48, 0x89, 0x44, 0x24, 0x30, 0x41, 0x8B, 0x45, 0x1C, 0x89, 0x44, 0x24, 0x28, 0x41, 0x8B,
    0x45, 0x18, 0x89, 0x44, 0x24, 0x20, 0x45, 0x8B, 0x4D, 0x14, 0x45, 0x0F, 0xB7, 0x45, 0x10, 0x49, 0x8B, 0xD6, 0xE8, W,
    W, W, W};
const uint16_t kLadderOffCall2[] = {
    0xF2, 0x0F, 0x10, 0x40, 0x18, 0xF2, 0x0F, 0x11, 0x85, W, W, W, W, 0x8B, 0x40, 0x20, 0x89, 0x85, W, W, W, W, 0x49,
    0x8B, 0x8C, 0x24, G0, G1, G2, G3, 0x48, 0x83, 0xC1, 0x38, 0x48, 0x8D, 0x85, W, W, W, W, 0x48, 0x89, 0x44, 0x24,
    0x20, 0x45, 0x8B, 0x4D, 0x14, 0x45, 0x0F, 0xB7, 0x45, 0x10, 0x49, 0x8B, 0xD6, 0xE8, W, W, W, W};
const uint16_t kScopeOnCall2[] = {
    0xF2, 0x0F, 0x10, 0x40, 0x1C, 0xF2, 0x0F, 0x11, 0x85, W, W, W, W, 0x8B, 0x40, 0x24, 0x89, 0x85, W, W, W, W, 0x49,
    0x8B, 0x8C, 0x24, G0, G1, G2, G3, 0x48, 0x83, 0xC1, 0x38, 0x48, 0x8D, 0x85, W, W, W, W, 0x48, 0x89, 0x44, 0x24,
    0x28, 0x41, 0x8B, 0x45, 0x18, 0x89, 0x44, 0x24, 0x20, 0x45, 0x8B, 0x4D, 0x14, 0x45, 0x0F, 0xB7, 0x45, 0x10, 0x49,
    0x8B, 0xD6, 0xE8, W, W, W, W};
const uint16_t kScopeOffCall2[] = {
    0x45, 0x8B, 0x4D, 0x14, 0x45, 0x0F, 0xB7, 0x45, 0x10, 0x49, 0x8B, 0xD6, 0xE8, W, W, W, W, 0xE9, W, W, W, W, 0x49,
    0x8B, 0x8C, 0x24, G0, G1, G2, G3, 0x48, 0x83, 0xC1, 0x38, 0x44, 0x0F, 0xB7, 0x40, 0x10, 0x49, 0x8B, 0xD6, 0xE8, W,
    W, W, W};
const uint16_t kDoorCall2[] = {
    0xF2, 0x0F, 0x10, 0x40, 0x1C, 0xF2, 0x0F, 0x11, 0x85, W, W, W, W, 0x8B, 0x40, 0x24, 0x89, 0x85, W, W, W, W, 0x4D,
    0x8D, 0x8C, 0x24, W, W, W, W, 0x4D, 0x8D, 0x84, 0x24, W, W, W, W, 0x49, 0x8B, 0x8C, 0x24, G0, G1, G2, G3, 0x48,
    0x83, 0xC1, 0x38, 0x41, 0x0F, 0xB6, 0x45, 0x29, 0x88, 0x44, 0x24, 0x48, 0x41, 0x0F, 0xB6, 0x45, 0x28, 0x88, 0x44,
    0x24, 0x40, 0x48, 0x8D, 0x85, W, W, W, W, 0x48, 0x89, 0x44, 0x24, 0x38, 0x41, 0x8B, 0x45, 0x18, 0x89, 0x44, 0x24,
    0x30, 0x41, 0x8B, 0x45, 0x14, 0x89, 0x44, 0x24, 0x28, 0x41, 0x0F, 0xB7, 0x45, 0x10, 0x66, 0x89, 0x44, 0x24, 0x20,
    0x49, 0x8B, 0xD6, 0xE8, W, W, W, W};
const uint16_t kAnimCase2[] = {
    0x0F, 0xB7, 0x50, 0x10, 0x49, 0x8B, 0xCE, 0xE8, W, W, W, W, 0x48, 0x8B, 0xD8, 0x48, 0x85, 0xC0, 0x0F, 0x84, W, W, W,
    W, 0x48, 0x8B, 0x88, P0, P1, P2, P3, 0x48, 0x85, 0xC9, 0x0F, 0x84, W, W, W, W, 0x48, 0x81, 0xC1, 0x90, 0x00, 0x00,
    0x00, 0xE8, W, W, W, W, 0x48, 0x85, 0xC0, 0x0F, 0x84, W, W, W, W, 0x48, 0x8B, 0x8B, P0, P1, P2, P3, 0x48, 0x81,
    0xC1, 0x90, 0x00, 0x00, 0x00, 0xE8, W, W, W, W, 0x48, 0x8B, 0xC8, 0xE8, W, W, W, W, 0x48, 0x85, 0xC0, 0x0F, 0x84, W,
    W, W, W, 0x48, 0x8B, 0x8B, P0, P1, P2, P3, 0x48, 0x81, 0xC1, 0x90, 0x00, 0x00, 0x00, 0xE8, W, W, W, W, 0x48, 0x8B,
    0xC8, 0xE8, W, W, W, W, 0x48, 0x8B, 0xF8, 0x41, 0x0F, 0xB7, 0x4D, 0x14, 0x89, 0x4D, W, 0x48, 0x8D, 0x55, W, 0x48,
    0x8D, 0x88, 0x90, 0x02, 0x00, 0x00, 0xE8, W, W, W, W, 0x41, 0x0F, 0xB7, 0x55, 0x12, 0x89, 0x55, W, 0x48, 0x8D, 0x55,
    W, 0x48, 0x8D, 0x8F, 0x90, 0x02, 0x00, 0x00, 0xE8, W, W, W, W, 0x41, 0x0F, 0xB6, 0x55, 0x19, 0x48, 0x8D, 0x8F, 0x90,
    0x02, 0x00, 0x00, 0xE8, W, W, W, W, 0x41, 0x0F, 0xB6, 0x55, 0x16, 0x48, 0x8D, 0x8F, 0x90, 0x02, 0x00, 0x00, 0xE8, W,
    W, W, W, 0x41, 0x0F, 0xB6, 0x55, 0x17, 0x48, 0x8D, 0x8F, 0x90, 0x02, 0x00, 0x00, 0xE8, W, W, W, W, 0x41, 0x0F, 0xB6,
    0x45, 0x18, 0x88, 0x87, 0x3D, 0x04, 0x00, 0x00};

struct Pattern {
    const uint16_t* p;
    size_t n;
};
template <size_t A, size_t B> constexpr std::array<Pattern, 2> forms(const uint16_t (&a)[A], const uint16_t (&b)[B])
{
    return {Pattern{a, A}, Pattern{b, B}};
}

bool matches(const uint8_t* p, const Pattern& pat)
{
    const uint32_t world = uint32_t(g_game_world), obj = uint32_t(g_player_obj);
    for (size_t i = 0; i < pat.n; i++) {
        const uint16_t t = pat.p[i];
        if (t == W) continue;
        const uint8_t want = t < 0x100 ? uint8_t(t) : t <= G3 ? uint8_t(world >> (8 * (t - G0))) : uint8_t(obj >> (8 * (t - P0)));
        if (p[i] != want) return false;
    }
    return true;
}

// Every place the pattern matches (at most max + 1 are counted).
int find_all(uint8_t* from, uint8_t* end, const Pattern& pat, uint8_t** found, int max)
{
    int n = 0;
    for (uint8_t* p = from; p + pat.n <= end && n <= max; p++)
        if (matches(p, pat)) {
            if (n < max) found[n] = p;
            n++;
        }
    return n;
}

// The one place one of the forms matches (that form in *form), or null.
uint8_t* find_unique(uint8_t* from, uint8_t* end, const std::array<Pattern, 2>& pats, int* form = nullptr)
{
    for (int f = 0; f < 2; f++) {
        uint8_t* hit = nullptr;
        const int n = find_all(from, end, pats[f], &hit, 1);
        if (n == 1) {
            if (form) *form = f;
            return hit;
        }
        if (n > 1) return nullptr;
    }
    return nullptr;
}
uint8_t* find_first_of_two(uint8_t* from, uint8_t* end, const std::array<Pattern, 2>& pats)
{
    for (const Pattern& pat : pats) {
        uint8_t* found[2] = {};
        const int n = find_all(from, end, pat, found, 2);
        if (n == 2) return found[0];
        if (n > 2) return nullptr;
    }
    return nullptr;
}
uint8_t* call_at_end(uint8_t* match, const std::array<Pattern, 2>& pats)
{
    if (!match) return nullptr;
    for (const Pattern& pat : pats)
        if (matches(match, pat)) return match + pat.n - 5;
    return nullptr;
}

uint8_t* target_of(uint8_t* call);
// Start of the game function an address is in (a split function's later pieces lead back to its first one). 0: none.
uintptr_t function_start(uintptr_t at)
{
    DWORD64 image = 0;
    const auto* fn = RtlLookupFunctionEntry(at, &image, nullptr);
    for (int i = 0; fn && i < 32; ++i) {
        const auto* info = reinterpret_cast<const uint8_t*>(image + fn->UnwindData);
        if (!((info[0] >> 3) & UNW_FLAG_CHAININFO)) return static_cast<uintptr_t>(image + fn->BeginAddress);
        fn = reinterpret_cast<const RUNTIME_FUNCTION*>(info + 4 + ((info[2] + 1u) & ~1u) * 2);
    }
    return 0;
}
bool read_button_code()
{
    g_button_vt = native_find_vtable("c_scene_vehicle_component_button");
    auto* handler = static_cast<uint8_t*>(g_fn[kButton]);
    DWORD64 image = 0;
    const auto* fn = handler ? RtlLookupFunctionEntry(reinterpret_cast<DWORD64>(handler), &image, nullptr) : nullptr;
    if (!g_button_vt || !fn || image + fn->BeginAddress != reinterpret_cast<DWORD64>(handler)) return false;
    uint8_t* end = reinterpret_cast<uint8_t*>(image + fn->EndAddress);
    // a split function's later pieces follow it, their unwind records lead back to it
    for (int i = 0; i < 32; ++i) {
        const auto* next = RtlLookupFunctionEntry(reinterpret_cast<DWORD64>(end), &image, nullptr);
        if (!next || function_start(reinterpret_cast<uintptr_t>(end)) != reinterpret_cast<uintptr_t>(handler)) break;
        end = reinterpret_cast<uint8_t*>(image + next->EndAddress);
    }
    uint8_t* search = nullptr;
    uint32_t slot = 0;
    int searches = 0, presses = 0;
    for (uint8_t* p = handler; p + 7 <= end; ++p) {
        if (*p == 0xE8) {
            const auto target = reinterpret_cast<DWORD64>(target_of(p));
            DWORD64 base = 0;
            const auto* f = target > image && target < image + 0x10000000 ? RtlLookupFunctionEntry(target, &base, nullptr) : nullptr;
            if (f && base + f->BeginAddress == target) search = reinterpret_cast<uint8_t*>(target), ++searches;
        } else if (p[0] == 0x41 && p[1] == 0xFF && p[2] == 0x91) {
            memcpy(&slot, p + 3, 4);
            ++presses;
        }
    }
    if (searches != 1 || presses != 1 || slot % 8 || slot > 0x1000) return false;
    const auto* press = *reinterpret_cast<const uint8_t* const*>(g_button_vt + slot);
    if (press[0] != 0x4C || press[1] != 0x8B || press[2] != 0x49 || press[4] != 0x45 || press[5] != 0x8B || press[6] != 0x91 ||
        press[11] != 0x45 || press[12] != 0x85 || press[13] != 0xD2)
        return false;
    g_part_definition = press[3];
    g_button_kind = u32(press + 7);
    g_part_at = reinterpret_cast<Part_t>(search);
    return true;
}

bool read_button_code_guarded()
{
    __try {
        return read_button_code();
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

uint8_t* target_of(uint8_t* call)
{
    int32_t rel;
    memcpy(&rel, call + 1, 4);
    return call + 5 + rel;
}

bool patch_call(uint8_t* call, uint8_t* stub)
{
    int64_t rel = stub - (call + 5);
    if (rel != int32_t(rel)) return false;
    int32_t r32 = int32_t(rel);
    DWORD old;
    if (!VirtualProtect(call + 1, 4, PAGE_EXECUTE_READWRITE, &old)) return false;
    memcpy(call + 1, &r32, 4); // mod init: before the game's loop runs
    VirtualProtect(call + 1, 4, old, &old);
    FlushInstructionCache(GetCurrentProcess(), call, 5);
    return true;
}

bool install()
{
    const wchar_t* ini = settings_ini();
    bool seats = GetPrivateProfileIntW(L"input", L"local_seats", 1, ini) != 0;
    bool sounds = GetPrivateProfileIntW(L"input", L"local_tool_sounds", 1, ini) != 0;
    bool buttons = GetPrivateProfileIntW(L"input", L"local_buttons", 1, ini) != 0;
    bool ladders = GetPrivateProfileIntW(L"input", L"local_ladders", 1, ini) != 0;
    bool scopes = GetPrivateProfileIntW(L"input", L"local_scopes", 1, ini) != 0;
    bool doors = GetPrivateProfileIntW(L"input", L"local_doors", 1, ini) != 0;
    bool anims = GetPrivateProfileIntW(L"input", L"local_animations", 1, ini) != 0;
    if (!seats && !sounds && !buttons && !ladders && !scopes && !doors && !anims) {
        swlog("local first: off in settings.ini");
        return true;
    }
    g_ctx_queue = game_field("session", kCtxQueue);
    g_ctx_peer = game_field("session", kCtxLocalPeer);
    g_game_world = game_field("game", kGameWorld);
    if (!g_ctx_queue || !g_ctx_peer || !g_game_world) {
        swlog("local first: off (a session or game field it uses isn't known on this build)");
        return false;
    }
    auto* fn = reinterpret_cast<uint8_t*>(game_live(kTickMessages));
    g_is_host = game_ptr<const volatile uint8_t*>(kIsHost);
    if (!fn || !g_is_host) return false;
    for (int k = 0; k < kKinds; k++)
        if (!(g_vt[k] = game_live(kVt[k]))) return false;
    g_player_obj = game_field("player", kPlayerObj);
    if (!g_player_obj) {
        swlog("local first: off (the player record's layout isn't known on this build)");
        return false;
    }
    static const auto attach_detach = forms(kAttachDetach, kAttachDetach2), sfx = forms(kSfxCall, kSfxCall2),
                      interact = forms(kInteractCall, kInteractCall2), button = forms(kButtonCall, kButtonCall2),
                      dial = forms(kFloatCall, kFloatCall2), ladder_on = forms(kLadderOnCall, kLadderOnCall2),
                      ladder_off = forms(kLadderOffCall, kLadderOffCall2), scope_on = forms(kScopeOnCall, kScopeOnCall2),
                      scope_off = forms(kScopeOffCall, kScopeOffCall2), door_call = forms(kDoorCall, kDoorCall2),
                      anim_case = forms(kAnimCase, kAnimCase2);
    uint8_t* end = fn + kScanBytes;
    int ad_form = 0;
    uint8_t* ad = find_unique(fn, end, attach_detach, &ad_form);
    constexpr size_t kAttachCall[2] = {32, 28}, kGameX[2] = {45, 42};
    uint8_t* calls[kKinds] = {ad ? ad + kAttachCall[ad_form] : nullptr, call_at_end(ad, attach_detach),
                              call_at_end(find_unique(fn, end, sfx), sfx), call_at_end(find_unique(fn, end, interact), interact),
                              call_at_end(find_unique(fn, end, button), button),
                              call_at_end(find_first_of_two(fn, end, dial), dial),
                              call_at_end(find_unique(fn, end, ladder_on), ladder_on),
                              call_at_end(find_unique(fn, end, ladder_off), ladder_off),
                              call_at_end(find_unique(fn, end, scope_on), scope_on),
                              call_at_end(find_unique(fn, end, scope_off), scope_off),
                              call_at_end(find_unique(fn, end, door_call), door_call), nullptr};
    bool world_checked = false; // a pattern with the game's own world + 0x38 matched (above)
    for (int k = 0; k < kAnim; k++) world_checked |= k != kSfx && calls[k] != nullptr;
    if (!world_checked) calls[kSfx] = nullptr;
    g_char_anim = game_field("character", kCharAnim);
    g_char_anim_byte = game_field("character", kCharAnimByte);
    if (anims && (!g_char_anim || !g_char_anim_byte)) {
        swlog("local first: own animation off (the character's animation fields aren't known on this build)");
        anims = false;
    }
    bool want[kKinds] = {seats, seats, sounds, buttons, buttons, buttons, ladders, ladders, scopes, scopes, doors, anims};
    int anim_form = 0;
    if (uint8_t* ac = find_unique(fn, end, anim_case, &anim_form)) { // its 11 calls: lookup, 5 derefs (one function), 5 setters
        const Pattern& pat = anim_case[anim_form];
        uint8_t* call[11];
        int n = 0;
        for (size_t i = 0; i + 4 < pat.n && n < 11; i++)
            if (pat.p[i] == 0xE8 && pat.p[i + 1] == W) call[n++] = ac + i;
        bool ok = n == 11;
        for (int i = 2; ok && i <= 5; i++) ok = target_of(call[i]) == target_of(call[1]);
        if (ok) {
            calls[kAnim] = call[0];
            g_deref = reinterpret_cast<Deref_t>(target_of(call[1]));
            g_set_a = reinterpret_cast<SetWord_t>(target_of(call[6]));
            g_set_b = reinterpret_cast<SetWord_t>(target_of(call[7]));
            g_set_c = reinterpret_cast<SetByte_t>(target_of(call[8]));
            g_set_d = reinterpret_cast<SetByte_t>(target_of(call[9]));
            g_set_e = reinterpret_cast<SetByte_t>(target_of(call[10]));
        }
    }
    if (ad) {
        int32_t gx;
        memcpy(&gx, ad + kGameX[ad_form], 4);
        g_game_x = size_t(gx);
    }
    int door_form = 0;
    if (uint8_t* door = find_unique(fn, end, door_call, &door_form)) {
        constexpr size_t kR9[2] = {25, 26}, kR8[2] = {32, 34};
        int32_t x1, x2;
        memcpy(&x2, door + kR9[door_form], 4), memcpy(&x1, door + kR8[door_form], 4);
        g_game_door = size_t(x1);
        if (!g_game_x || size_t(x2) != g_game_x) want[kDoor] = false; // must agree with the seat calls' offset
    }
    uint8_t* stubs = alloc_near(reinterpret_cast<uintptr_t>(fn), 4096);
    if (!stubs) {
        swlog("local first: no memory within 2 GB of the game; off");
        return true;
    }
    void* detours[kKinds] = {reinterpret_cast<void*>(&attach_site), reinterpret_cast<void*>(&detach_site),
                             reinterpret_cast<void*>(&sfx_site), reinterpret_cast<void*>(&interact_site),
                             reinterpret_cast<void*>(&button_site), reinterpret_cast<void*>(&float_site),
                             reinterpret_cast<void*>(&ladder_on_site), reinterpret_cast<void*>(&ladder_off_site),
                             reinterpret_cast<void*>(&scope_on_site), reinterpret_cast<void*>(&scope_off_site),
                             reinterpret_cast<void*>(&door_site), reinterpret_cast<void*>(&anim_site)};
    for (int k = 0; k < kKinds; k++) {
        const uint8_t jmp[] = {0xFF, 0x25, 0, 0, 0, 0};
        memcpy(stubs + k * 16, jmp, 6);
        memcpy(stubs + k * 16 + 6, &detours[k], 8);
    }
    FlushInstructionCache(GetCurrentProcess(), stubs, kKinds * 16);
    if (!hook_game(kQueuePush, reinterpret_cast<void*>(&push_detour), reinterpret_cast<void**>(&g_push)) ||
        !hook_game(kTickMessages, reinterpret_cast<void*>(&messages_detour), reinterpret_cast<void**>(&g_messages)))
        return false;
    char missing[256] = "";
    int n = 0;
    for (int k = 0; k < kKinds; k++) {
        if (!want[k]) continue;
        // an on / off pair goes together: one without the other would leave the player half attached
        bool pair_missing = false;
        for (int o = 0; o < kKinds; o++)
            if (kGroup[k] && kGroup[o] == kGroup[k] && !calls[o]) pair_missing = true;
        if (!calls[k] || pair_missing) {
            n += snprintf(missing + n, sizeof missing - n, "%s%s", n ? ", " : "", kNames[k]);
            continue;
        }
        g_fn[k] = target_of(calls[k]);
        if (!patch_call(calls[k], stubs + k * 16)) {
            n += snprintf(missing + n, sizeof missing - n, "%s%s (patch failed)", n ? ", " : "", kNames[k]);
            g_fn[k] = nullptr;
            continue;
        }
        g_on[k] = true;
    }
    // Clicks and keys: their parts are optional, each says what is missing.
    g_world_vehicles = game_field("world", 0x4ca8);
    g_new = game_ptr<New_t>(0x140958c28);
    g_aligned_new = game_ptr<AlignedNew_t>(0x1409b2d6c);
    const bool state = g_world_vehicles && hook_game_wrap(0x1404c5030, reinterpret_cast<void*>(&state_detour), reinterpret_cast<void**>(&g_state));
    const bool button_code = g_world_vehicles && read_button_code_guarded();
    if (!button_code) g_part_at = nullptr;
    g_repeats = GetPrivateProfileIntW(L"input", L"repeat_missed_presses", 1, ini) != 0 && g_new && g_aligned_new;
    g_trace_keys = GetPrivateProfileIntW(L"input", L"trace_keys", 0, ini) != 0;
    {
        std::lock_guard<std::mutex> l(g_mu);
        g_clicks = Clicks(g_repeats);
        g_keys = own_actions::SeatKeys(true, g_repeats);
    }
    const uintptr_t request[2] = {native_find_vtable("c_client_to_server_request_set_input_buttons"),
                                  native_find_vtable("c_client_to_server_request_set_input")};
    const uintptr_t event[2] = {native_find_vtable("c_server_to_client_event_set_input_buttons"),
                                native_find_vtable("c_server_to_client_event_set_input")};
    if (request[0] && request[1] && event[0] && event[1]) {
        memcpy(g_keys_event, event, sizeof event);
        memcpy(g_keys_request, request, sizeof request);
        net_seat_keys_elsewhere(true);
    }
    swlog("local first: clicks on vehicles and seat keys: vehicle states older than them left out %s; sent again when the host "
          "missed them %s (push and toggle buttons %s, seat keys %s)",
          state ? "on" : "OFF (its reader isn't known on this build)", g_repeats ? "on" : "off", button_code ? "on" : "OFF",
          g_keys_request[0] ? "on" : "OFF: as they are held");
    swlog("local first: on for clients (own seats, ladders, scopes, doors, buttons, dials, interactables, tool sounds and "
          "animation at once; own echoes skipped; game+%#zx)%s%s; \"local first 30s\" lines",
          g_game_x, n ? "; not found, so as vanilla: " : "", missing);
    return true;
}

HookRegistrar reg{{"local first", /*needs_known_build=*/true, &install, HookSide::client}};

} // namespace
