
#include "game.h"
#include "hooks.h"
#include "log.h"

#include <windows.h>
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <unordered_map>
#include <vector>

namespace {

constexpr uintptr_t kStateRequests = 0x140549160; // (vehicle manager, game): state 2 + task done -> 4, request 0x29
constexpr uintptr_t kApply = 0x14085aeb0;
constexpr uintptr_t kTaskDone = 0x14017d240;      // (mm_thread_task) -> finished
constexpr uintptr_t kIsHost = 0x140ceb6ff;        // byte: 1 host / single player, 0 client
constexpr uintptr_t kSendRequests = 0x140863ea0, kQueuePush = 0x140234890;
constexpr uintptr_t kVehicleDataRequest = 0x140234a80, kSizedDelete = 0x14095881c;
constexpr uint32_t kHidden = 0x7f02;              // state shown to the game for a held entry during its call
constexpr double kSlowMs = 500;

using StateRequests_t = void(__fastcall*)(uint8_t* mgr, uint8_t* game);
using TaskDone_t = bool(__fastcall*)(void* task);
using Apply_t = void(__fastcall*)(uint8_t* game, uintptr_t, uintptr_t, uintptr_t, const uint8_t* events, uintptr_t);
StateRequests_t g_orig = nullptr;
TaskDone_t g_task_done = nullptr;
Apply_t g_orig_apply = nullptr;
using Sender_t = void(__fastcall*)(uint8_t* game, uintptr_t frame, void* outgoing);
using Push_t = void(__fastcall*)(void* queue, void* request);
using Delete_t = void(__fastcall*)(void*, size_t);
struct VehicleDataRequest {
    uintptr_t vtable;
    uint64_t kind;
    uint32_t vehicle;
};
static_assert(sizeof(VehicleDataRequest) == 0x18 && offsetof(VehicleDataRequest, vehicle) == 0x10);
Sender_t g_orig_sender = nullptr;
Push_t g_orig_push = nullptr;
Delete_t g_delete = nullptr;
uintptr_t g_data_request_type = 0;
uintptr_t g_announcement_constructor = 0;
struct RequestTransfer {
    const uint8_t* manager;
    void* outgoing;
};
thread_local RequestTransfer tl_transfer{};

// The ring and entry layout, read from the live function (its own instructions; checked at install).
uint32_t g_ring_data = 0, g_ring_cap = 0, g_ring_head = 0, g_ring_count = 0;
constexpr uint32_t kEntryId = 4, kEntryState = 0x10, kEntryTask = 0x18;
uint32_t g_vehicle_mgr = 0;
uint32_t g_add_vehicle = 0; // the add_vehicle event's type (0x2b), read from the tick-message switch at install
int g_hold_ms = 2500;
LARGE_INTEGER g_freq{};

struct Group;
struct Track {
    uint32_t id;
    Group* group;
    Track* next;
    LONGLONG data = 0, loaded = 0, asked = 0, world = 0; // first seen in that stage (QPC)
};
struct Group {
    LONGLONG announced;
    bool from_tick = false;
    bool snapshot = false;
    bool released = false; // the hold ended (all ready or timed out)
    bool timed_out = false;
    bool held = false;     // a ready member was actually hidden at least once
    unsigned live_members = 0;
    bool waiting = false;
    Track* members = nullptr; // map nodes stay stable across rehashes and are owned until the group ends
    LONGLONG first_loaded = 0;
};
// Simulation lane, including when the game moves it to the render thread.
std::unordered_map<uint32_t, Track> g_tracks;
std::unordered_map<uint32_t, Group> g_groups;
uint32_t g_next_group = 1;
struct Announcement {
    uint32_t group;
    LONGLONG time;
};
std::unordered_map<uint32_t, Announcement> g_announced;
const uint8_t* g_announcement_mgr = nullptr;
const uint8_t* g_last_mgr = nullptr;
bool g_table_was_empty = true;
const volatile uint8_t* g_is_host = nullptr;

// 30 s totals
uint64_t g_n_groups = 0, g_n_vehicles = 0, g_n_world_groups = 0, g_n_held = 0, g_n_timeouts = 0;
uint64_t g_data_forwarded = 0, g_data_obsolete = 0;
double g_sum_world_ms = 0, g_max_world_ms = 0, g_sum_hold_ms = 0;
DWORD g_report = 0;

double ms(LONGLONG a, LONGLONG b) { return double(b - a) * 1000.0 / double(g_freq.QuadPart); }

bool vehicle_gone(const uint8_t* manager, uint32_t id)
{
    __try {
        const auto count = *reinterpret_cast<const uint32_t*>(manager + g_ring_count);
        if (!count) return true;
        const auto* data = *reinterpret_cast<const uint8_t* const* const*>(manager + g_ring_data);
        const auto cap = *reinterpret_cast<const uint32_t*>(manager + g_ring_cap);
        auto index = *reinterpret_cast<const uint32_t*>(manager + g_ring_head);
        if (!data || index >= cap || count > cap) return false;
        for (uint32_t i = 0; i < count; ++i) {
            const auto* entry = data[index];
            if (!entry || *reinterpret_cast<const uint32_t*>(entry + kEntryId) == id) return false;
            if (++index == cap) index = 0;
        }
        return true;
    } __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        return false;
    }
}

void __fastcall push_request(void* queue, void* request)
{
    if (tl_transfer.manager && queue == tl_transfer.outgoing && request) {
        const auto& item = *static_cast<const VehicleDataRequest*>(request);
        if (item.vtable == g_data_request_type && item.kind == 0x1b) {
            if (vehicle_gone(tl_transfer.manager, item.vehicle)) {
                // The game has already popped this request off the local queue and transferred its ownership.
                g_delete(request, sizeof item);
                ++g_data_obsolete;
                return;
            }
            ++g_data_forwarded;
        }
    }
    g_orig_push(queue, request);
}

void __fastcall send_requests(uint8_t* game, uintptr_t frame, void* outgoing)
{
    const RequestTransfer previous = tl_transfer;
    tl_transfer = game && !*g_is_host ? RequestTransfer{game + g_vehicle_mgr, outgoing} : RequestTransfer{};
    __try {
        g_orig_sender(game, frame, outgoing);
    } __finally {
        tl_transfer = previous;
    }
}

bool collect_announcements(const uint8_t* ring, std::vector<uint32_t>& ids)
{
    __try {
        const auto data = *reinterpret_cast<const uint8_t* const* const*>(ring);
        const auto cap = *reinterpret_cast<const uint32_t*>(ring + 8);
        auto index = *reinterpret_cast<const uint32_t*>(ring + 12);
        const auto count = *reinterpret_cast<const uint32_t*>(ring + 16);
        if (!count) return true;
        if (!data || index >= cap || count > cap || count > 100000) return false;
        for (uint32_t i = 0; i < count; ++i) {
            const uint8_t* event = data[index];
            if (event && *reinterpret_cast<const uint32_t*>(event + 8) == g_add_vehicle)
                ids.push_back(*reinterpret_cast<const uint32_t*>(event + 0xcc));
            if (++index == cap) index = 0;
        }
        return true;
    } __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        return false;
    }
}

void __fastcall apply_detour(uint8_t* game, uintptr_t a2, uintptr_t a3, uintptr_t a4, const uint8_t* ring, uintptr_t a6)
{
    if (game && ring && !*g_is_host) {
        const auto* mgr = game + g_vehicle_mgr;
        if (mgr != g_announcement_mgr || g_announced.size() > 100000) {
            g_announced.clear();
            g_announcement_mgr = mgr;
        }
        static std::vector<uint32_t> ids;
        ids.clear();
        if (collect_announcements(ring, ids) && !ids.empty()) {
            LARGE_INTEGER now;
            QueryPerformanceCounter(&now);
            const Announcement batch{g_next_group++, now.QuadPart};
            for (uint32_t id : ids) g_announced.insert_or_assign(id, batch);
        }
    }
    g_orig_apply(game, a2, a3, a4, ring, a6);
}

void mark_loaded(Track& track, LONGLONG now)
{
    if (track.loaded) return;
    track.loaded = now;
    if (!track.group->first_loaded) track.group->first_loaded = now;
}

// A group whose members have all entered the world (or gone): one line, then forget it.
void finish_group(const Group& g)
{
    double first_data = 1e18, last_data = 0, first_load = 1e18, last_load = 0, first_world = 1e18, last_world = 0;
    double last_request = 0, max_ready_wait = 0, max_reply_wait = 0;
    uint32_t n = 0, arrived = 0;
    auto* member = g.members;
    while (member) {
        const Track& t = *member;
        member = t.next;
        n++;
        if (t.world) arrived++;
        auto span = [&](LONGLONG at, double& lo, double& hi) {
            if (!at) return;
            const double v = ms(g.announced, at);
            lo = std::min(lo, v);
            hi = std::max(hi, v);
        };
        span(t.data, first_data, last_data);
        span(t.loaded, first_load, last_load);
        span(t.world, first_world, last_world);
        if (t.asked) {
            last_request = std::max(last_request, ms(g.announced, t.asked));
            if (t.loaded) max_ready_wait = std::max(max_ready_wait, ms(t.loaded, t.asked));
            if (t.world) max_reply_wait = std::max(max_reply_wait, ms(t.asked, t.world));
        }
        g_tracks.erase(t.id);
    }
    if (!n) return;
    g_n_groups++;
    g_n_vehicles += n;
    if (last_world > 0) {
        g_n_world_groups++;
        g_sum_world_ms += last_world;
        g_max_world_ms = std::max(g_max_world_ms, last_world);
    }
    if (n >= 2 || last_world > kSlowMs)
        swlog("vehicle arrival: %u vehicle(s) %s: data after %.0f..%.0f ms, loaded after %.0f..%.0f ms, in "
              "the world after %.0f..%.0f ms (spread %.0f ms); %u/%u entered, last state request after %.0f ms, "
              "longest ready-to-request %.0f ms and request-to-world %.0f ms%s",
              n, g.snapshot ? "from the join snapshot" : g.from_tick ? "announced in one update" : "first seen together",
              first_data < 1e17 ? first_data : 0, last_data,
              first_load < 1e17 ? first_load : 0, last_load, first_world < 1e17 ? first_world : 0, last_world,
              last_world > 0 ? last_world - first_world : 0, arrived, n, last_request, max_ready_wait, max_reply_wait,
              g.timed_out ? "; the hold timed out, the rest went one by one" : "");
}

void report(DWORD now)
{
    if (now - g_report < 30000) return;
    g_report = now;
    if (g_data_forwarded || g_data_obsolete) {
        swlog("vehicle data requests 30s: %llu forwarded, %llu omitted for vehicles already removed",
              static_cast<unsigned long long>(g_data_forwarded), static_cast<unsigned long long>(g_data_obsolete));
        g_data_forwarded = g_data_obsolete = 0;
    }
    if (!g_n_groups) return;
    swlog("vehicle arrivals 30s: %llu vehicles in %llu groups; a group's last member in the world on average %.0f ms after "
          "the announcement (slowest %.0f ms, %llu groups that arrived); %llu groups held so they enter together (%.0f ms "
          "of holding in all), %llu holds timed out (%d ms)",
          static_cast<unsigned long long>(g_n_vehicles), static_cast<unsigned long long>(g_n_groups),
          g_n_world_groups ? g_sum_world_ms / double(g_n_world_groups) : 0.0, g_max_world_ms,
          static_cast<unsigned long long>(g_n_world_groups), static_cast<unsigned long long>(g_n_held), g_sum_hold_ms,
          static_cast<unsigned long long>(g_n_timeouts), g_hold_ms);
    g_n_groups = g_n_vehicles = g_n_world_groups = g_n_held = g_n_timeouts = 0;
    g_sum_world_ms = g_max_world_ms = g_sum_hold_ms = 0;
}

void __fastcall state_requests_detour(uint8_t* mgr, uint8_t* game)
{
    if (!mgr || (g_is_host && *g_is_host)) { // host / single player: the game's call does nothing there
        g_orig(mgr, game);
        return;
    }
    const uint32_t count = *reinterpret_cast<uint32_t*>(mgr + g_ring_count);
    const uint32_t capacity = *reinterpret_cast<uint32_t*>(mgr + g_ring_cap);
    auto index = *reinterpret_cast<const uint32_t*>(mgr + g_ring_head);
    auto* const data = *reinterpret_cast<uint8_t***>(mgr + g_ring_data);
    if (count && (!data || index >= capacity || count > capacity)) {
        g_orig(mgr, game);
        return;
    }
    LARGE_INTEGER q;
    QueryPerformanceCounter(&q);
    const LONGLONG now = q.QuadPart;
    if (mgr != g_last_mgr || count == 0) { // another session's table, or an empty one: its ids mean nothing now
        g_tracks.clear();
        g_groups.clear();
        g_last_mgr = mgr;
        g_table_was_empty = true;
    }
    for (auto& [id, group] : g_groups) {
        group.live_members = 0;
        group.waiting = false;
    }
    uint32_t fallback_group = 0;
    const bool have_announcements = mgr == g_announcement_mgr;

    // References into the maps survive rehashing. No entries are erased until after the native call.
    struct Live { uint8_t* entry; Track* track; bool ready; };
    static std::vector<Live> live;
    static std::vector<uint8_t*> hidden;
    live.clear();
    hidden.clear();
    for (uint32_t i = 0; i < count; i++) {
        uint8_t* e = data[index];
        if (++index == capacity) index = 0;
        if (!e) continue;
        const uint32_t state = *reinterpret_cast<uint32_t*>(e + kEntryState);
        if (state >= 5 && g_tracks.empty()) continue;
        const uint32_t id = *reinterpret_cast<uint32_t*>(e + kEntryId);
        auto it = g_tracks.find(id);
        if (it == g_tracks.end()) {
            if (state >= 5) continue; // in the world before we looked: not an arrival
            auto announcement = have_announcements && !g_table_was_empty ? g_announced.find(id) : g_announced.end();
            uint32_t group_id = 0;
            if (announcement != g_announced.end()) {
                const Announcement& a = announcement->second;
                group_id = a.group;
                g_groups.try_emplace(group_id, Group{a.time, true});
            } else {
                if (!fallback_group) {
                    fallback_group = g_next_group++;
                    g_groups.emplace(fallback_group, Group{now, false, g_table_was_empty});
                }
                group_id = fallback_group;
            }
            Group& group = g_groups.at(group_id);
            it = g_tracks.emplace(id, Track{id, &group, group.members}).first;
            group.members = &it->second;
        }
        Track& t = it->second;
        Group& group = *t.group;
        bool ready = false;
        if (state >= 2 && !t.data) t.data = now;
        if (state == 2) {
            void* task = *reinterpret_cast<void**>(e + kEntryTask);
            ready = task && g_task_done(task);
            if (ready) mark_loaded(t, now);
        }
        if (state == 4 && !t.asked) {
            t.asked = now;
            mark_loaded(t, now);
        }
        if (state >= 5 && !t.world) t.world = now;
        if (state == 2) live.push_back({e, &t, ready});
        if (!t.world) ++group.live_members;
        if (state < 4 && !(state == 2 && ready)) group.waiting = true;
    }
    if (have_announcements) g_announced.clear();
    g_table_was_empty = count == 0;

    // Release a confirmed group when all its live members are ready, or only one remains. While
    // it holds, every member in state 2 is hidden from the game's call, the ones still loading too: the game checks
    // their tasks again itself, and one finishing in between would otherwise be asked for alone.
    for (const Live& l : live) {
        Group& g = *l.track->group;
        if (g.released) continue;
        if (!g.waiting || g.live_members <= 1 || !g.from_tick || g_hold_ms <= 0) {
            g.released = true;
            if (g.held) {
                g_n_held++;
                g_sum_hold_ms += ms(g.first_loaded, now);
            }
            continue;
        }
        if (ms(g.announced, now) > g_hold_ms) {
            g.released = g.timed_out = true;
            g_n_timeouts++;
            continue;
        }
        *reinterpret_cast<uint32_t*>(l.entry + kEntryState) = kHidden;
        hidden.push_back(l.entry);
        if (l.ready) g.held = true;
    }
    g_orig(mgr, game);
    for (uint8_t* e : hidden) *reinterpret_cast<uint32_t*>(e + kEntryState) = 2;

    // The native loop changes ready entries from 2 to 4 as it enqueues their request.
    for (const Live& l : live) {
        Track& t = *l.track;
        if (*reinterpret_cast<const uint32_t*>(l.entry + kEntryState) == 4 && !t.asked) {
            t.asked = now;
            mark_loaded(t, now);
        }
    }
    // A group ends once all its members are in the world or gone from the table.
    for (auto it = g_groups.begin(); it != g_groups.end();) {
        if (it->second.live_members) {
            ++it;
            continue;
        }
        finish_group(it->second);
        it = g_groups.erase(it);
    }
    report(GetTickCount());
}

bool read_layout(const uint8_t* f)
{
    auto at = [&](size_t off, const char* bytes, size_t n) { return memcmp(f + off, bytes, n) == 0; };
    auto disp = [&](size_t off) { uint32_t v; memcpy(&v, f + off, 4); return v; };
    if (!at(0x22, "\x44\x39\xb9", 3) || !at(0x40, "\x8b\x85", 2) || !at(0x4a, "\xf7\xb5", 2) || !at(0x50, "\x48\x8b\x85", 3) ||
        !at(0x64, "\x83\x7f\x10\x02", 4) || !at(0x6a, "\x48\x8b\x4f\x18", 4) || !at(0x7e, "\x8b\x7f\x04", 3))
        return false;
    g_ring_count = disp(0x25);
    g_ring_head = disp(0x42);
    g_ring_cap = disp(0x4c);
    g_ring_data = disp(0x53);
    return g_ring_count < 0x10000 && g_ring_data + 8 <= g_ring_cap && g_ring_cap + 4 == g_ring_head &&
           g_ring_head + 4 == g_ring_count;
}

uintptr_t relative_target(const uint8_t* displacement)
{
    int32_t relative;
    memcpy(&relative, displacement, sizeof relative);
    return reinterpret_cast<uintptr_t>(displacement + sizeof relative) + relative;
}

// The add-vehicle branch, identified by its event fields and repeated use of the same manager; the manager displacement
// is read from the game's own instructions. Two compiles: the original build's (event in r12, game in r13, the handler's
// 3rd argument in r15) and 1.15.28's (event r13, game r12, 3rd argument r14). Offsets into the match per form.
struct AnnouncementForm {
    const char* add;
    size_t add_n, call1, lea_r8, lea_r8_n, id2, call2, queue, id3, call3;
    const char* lea;
    const char* id;
    size_t id_n;
    const char* queue_lea;
};
const AnnouncementForm kAnnouncementForms[] = {
    {"\x45\x8b\x84\x24\xcc\0\0\0\x41\x8b\x94\x24\xc8\0\0\0\x49\x8d\x8d", 19, 23, 35, 3, 42, 50, 55, 62, 70,
     "\x4d\x8d\x85", "\x41\x8b\x94\x24\xcc\0\0\0", 8, "\x49\x8d\x8f\x40\x03\0\0"},
    {"\x45\x8b\x85\xcc\0\0\0\x41\x8b\x95\xc8\0\0\0\x49\x8d\x8c\x24", 18, 22, 35, 4, 43, 50, 55, 62, 69,
     "\x4d\x8d\x84\x24", "\x41\x8b\x95\xcc\0\0\0", 7, "\x49\x8d\x8e\x40\x03\0\0"},
};

uint32_t read_announcement_layout(const uint8_t* fn, const uint8_t* end, uintptr_t& constructor, const uint8_t*& site)
{
    uint32_t found = 0;
    constructor = 0;
    site = nullptr;
    for (const AnnouncementForm& f : kAnnouncementForms) {
        for (const uint8_t* p = fn; end - p >= ptrdiff_t(f.call3 + 5); ++p) {
            if (memcmp(p, f.add, f.add_n) || p[f.call1] != 0xe8 || memcmp(p + f.lea_r8, f.lea, f.lea_r8_n) ||
                memcmp(p + f.id2, f.id, f.id_n) || p[f.call2] != 0xe8 || memcmp(p + f.queue, f.queue_lea, 7) ||
                memcmp(p + f.id3, f.id, f.id_n) || p[f.call3] != 0xe8)
                continue;
            uint32_t offset, repeated;
            memcpy(&offset, p + f.add_n, sizeof(offset));
            memcpy(&repeated, p + f.lea_r8 + f.lea_r8_n, sizeof(repeated));
            if (found || !offset || offset > 0x40000 || offset != repeated) return 0;
            found = offset;
            constructor = relative_target(p + f.call3 + 1);
            site = p;
        }
        if (found) break;
    }
    return found;
}

uint32_t event_type_at(const uint8_t* image, const uint8_t* fn, const uint8_t* end, const uint8_t* at)
{
    for (const uint8_t* p = fn; p < fn + 0x200 && end - p >= 37; ++p) {
        if (memcmp(p, "\xff\xc9\x81\xf9", 4) || p[8] != 0x0f || p[9] != 0x87 || memcmp(p + 14, "\x48\x63\xc9\x4c\x8d", 5))
            continue;
        const uint8_t reg = p[19]; // 0x0d r9, 0x15 r10
        if ((reg != 0x0d && reg != 0x15) || p[24] != 0x41 || p[25] != 0x8b || p[26] != 0x94 ||
            p[27] != (reg == 0x0d ? 0x89 : 0x8a) || p[32] != 0x49 || p[33] != 0x03 || p[34] != (reg == 0x0d ? 0xd1 : 0xd2) ||
            p[35] != 0xff || p[36] != 0xe2)
            continue;
        int32_t rel;
        uint32_t last, table;
        memcpy(&last, p + 4, 4);
        memcpy(&rel, p + 20, 4);
        memcpy(&table, p + 28, 4);
        if (p + 24 + rel != image || last > 0x400) return 0;
        const auto* starts = reinterpret_cast<const uint32_t*>(image + table);
        uint32_t best = 0;
        const uint8_t* best_at = nullptr;
        for (uint32_t i = 0; i <= last; ++i) {
            const uint8_t* c = image + starts[i];
            if (c >= fn && c <= at && c > best_at) best_at = c, best = i + 1;
        }
        return best;
    }
    return 0;
}

bool install_announcements()
{
    const uintptr_t apply = game_live_wrap(kApply);
    DWORD64 image = 0;
    const auto* fn = apply ? RtlLookupFunctionEntry(apply, &image, nullptr) : nullptr;
    if (!fn || image + fn->BeginAddress != apply) return false;
    const auto* begin = reinterpret_cast<const uint8_t*>(apply);
    const auto* end = reinterpret_cast<const uint8_t*>(image + fn->EndAddress);
    const uint8_t* site = nullptr;
    g_vehicle_mgr = read_announcement_layout(begin, end, g_announcement_constructor, site);
    g_add_vehicle = site ? event_type_at(reinterpret_cast<const uint8_t*>(image), begin, end, site) : 0;
    return g_vehicle_mgr && g_add_vehicle &&
           hook_game_wrap(kApply, reinterpret_cast<void*>(&apply_detour), reinterpret_cast<void**>(&g_orig_apply));
}

uintptr_t data_request_type(uintptr_t sender, uintptr_t constructor, uintptr_t push)
{
    DWORD64 image = 0;
    const auto* fn = sender ? RtlLookupFunctionEntry(sender, &image, nullptr) : nullptr;
    const auto* cfn = constructor ? RtlLookupFunctionEntry(constructor, &image, nullptr) : nullptr;
    if (!push || !fn || image + fn->BeginAddress != sender || !cfn || image + cfn->BeginAddress != constructor ||
        cfn->EndAddress - cfn->BeginAddress != 0x4d)
        return 0;
    const auto* begin = reinterpret_cast<const uint8_t*>(sender);
    const auto* end = reinterpret_cast<const uint8_t*>(image + fn->EndAddress);
    const uint8_t* transfer = nullptr;
    for (const uint8_t* p = begin; end - p >= 20; ++p) {
        if (memcmp(p, "\x49\x8b\xd6\x49\x8b\xcf\xe8", 7) || relative_target(p + 7) != push ||
            memcmp(p + 11, "\x83\xbe\x50\x03\0\0\0\x77\x95", 9))
            continue;
        if (transfer) return 0;
        transfer = p;
    }
    if (!transfer) return 0;
    const auto* ctor = reinterpret_cast<const uint8_t*>(constructor);
    if (memcmp(ctor + 0xf, "\xb9\x18\0\0\0\xe8", 6) ||
        memcmp(ctor + 0x1e, "\x48\xc7\x40\x08\x1b\0\0\0\x33\xd2\x48\x8d\x0d", 13) ||
        memcmp(ctor + 0x2f, "\x48\x89\x08\x89\x50\x10\x89\x58\x10\x48\x8b\xd0\x48\x8b\xcf", 15) ||
        ctor[0x48] != 0xe9 || relative_target(ctor + 0x49) != push)
        return 0;
    return relative_target(ctor + 0x2b);
}

bool install_request_filter()
{
    if (g_announcement_constructor != game_live(kVehicleDataRequest)) return false;
    g_data_request_type = data_request_type(game_live(kSendRequests), g_announcement_constructor, game_live(kQueuePush));
    g_delete = game_ptr<Delete_t>(kSizedDelete);
    return g_data_request_type && g_delete &&
           hook_game(kSendRequests, reinterpret_cast<void*>(&send_requests), reinterpret_cast<void**>(&g_orig_sender)) &&
           hook_game(kQueuePush, reinterpret_cast<void*>(&push_request), reinterpret_cast<void**>(&g_orig_push));
}

bool install()
{
    const wchar_t* ini = settings_ini();
    g_hold_ms = std::clamp(static_cast<int>(GetPrivateProfileIntW(L"net", L"arrival_group_ms", 2500, ini)), 0, 10000);
    QueryPerformanceFrequency(&g_freq);
    const uint8_t* f = reinterpret_cast<const uint8_t*>(game_live(kStateRequests));
    g_task_done = game_ptr<TaskDone_t>(kTaskDone);
    g_is_host = game_ptr<const volatile uint8_t*>(kIsHost);
    if (!f || !g_task_done || !g_is_host || !read_layout(f)) {
        swlog("vehicle arrival: off (the vehicle state request loop isn't the code this was written for)");
        return false;
    }
    if (!hook_game(kStateRequests, reinterpret_cast<void*>(&state_requests_detour), reinterpret_cast<void**>(&g_orig)))
        return false;
    if (!install_announcements()) {
        swlog("vehicle arrival: timed only (vehicle announcement path unavailable)");
        return true;
    }
    if (g_hold_ms)
        swlog("vehicle arrival: vehicles announced in the same host update wait up to %d ms for the group's slowest load",
              g_hold_ms);
    else
        swlog("vehicle arrival: timed only (arrival_group_ms=0)");
    swlog("vehicle data requests: %s", install_request_filter() ? "omit requests for vehicles already removed locally"
                                                                : "native transfer (request layout unavailable)");
    return true;
}

HookRegistrar reg{{"vehicle arrival", /*needs_known_build=*/true, &install, HookSide::client}};

} // namespace
