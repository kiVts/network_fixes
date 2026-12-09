

#include "game.h"
#include "hooks.h"
#include "log.h"
#include "native_patch.h"
#include "net_shared.h"
#include "sdk.h"

#include <windows.h>
#include <algorithm>
#include <cstring>
#include <unordered_map>
#include <vector>

namespace {

constexpr uintptr_t kIntervalAdd = 0x14074745a; // add eax, 5 ; mov ecx, 0x2d0 (the 720-tick cap)
constexpr uint8_t kIntervalBytes[] = {0x83, 0xC0, 0x05, 0xB9, 0xD0, 0x02, 0x00, 0x00};
constexpr DWORD kStepMs = 250, kCalmMs = 3000, kMaxCalmMs = 60000, kBounceMs = 10000;

constexpr uintptr_t kMovedEnough = 0x1407468f0;
using MovedEnough_t = uint64_t(__fastcall*)(void*, const double*, const double*, uint32_t);
MovedEnough_t g_orig_moved = nullptr;
uint32_t g_tolerance_ticks = 2;
uint64_t g_tightened = 0; // calls answered with a smaller interval than the game's (update thread only)

uint8_t* g_site = nullptr;
int g_min = 1, g_max = 10, g_queue_ms = 100;
int g_n = 5; // the byte as it is now (the game's 5 until install sets it)
constexpr int kGameFarTicks = 720;
int g_far = 180;
int g_far_now = kGameFarTicks; // the cap as it is now

void set_far(int ticks)
{
    if (!g_site || ticks == g_far_now) return;
    DWORD old;
    if (!VirtualProtect(g_site + 4, 4, PAGE_EXECUTE_READWRITE, &old)) return;
    uint32_t v = uint32_t(ticks);
    memcpy(g_site + 4, &v, 4); // only the two low bytes change; any mix of them is a valid cap (60..720)
    VirtualProtect(g_site + 4, 4, old, &old);
    FlushInstructionCache(GetCurrentProcess(), g_site + 4, 4);
    g_far_now = ticks;
}
DWORD g_last_step = 0, g_calm_since = 0;
DWORD g_calm_needed = kCalmMs, g_last_down = 0, g_last_over = 0;
int g_worst_queue = 0; // since the last change, for its log line

void set_n(int n, int queue_ms)
{
    if (g_far > 0) set_far(n <= g_min ? g_far : kGameFarTicks);
    if (n == g_n) return;
    DWORD old;
    if (!VirtualProtect(g_site + 2, 1, PAGE_EXECUTE_READWRITE, &old)) return;
    g_site[2] = static_cast<uint8_t>(n); // the imm8 of `add eax, n`: one byte, read by the host tick's next pass
    VirtualProtect(g_site + 2, 1, old, &old);
    FlushInstructionCache(GetCurrentProcess(), g_site + 2, 1);
    swlog("vehicle corrections: nearby vehicles every %d tick(s) (was %d; largest send queue %d ms, worst %d ms since the last "
          "change)",
          n, g_n, queue_ms, g_worst_queue);
    g_n = n;
    g_worst_queue = 0;
}

// One step of the controller: q = the largest send queue now (ms, -1 nobody connected).
void step(DWORD now, int q)
{
    if (q < 0) { // nobody connected
        g_calm_since = now;
        g_worst_queue = 0;
        if (g_n != g_min) set_n(g_min, q);
        return;
    }
    g_worst_queue = std::max(g_worst_queue, q);
    if (q > g_queue_ms) {
        if (g_last_down && now - g_last_down < kBounceMs) g_calm_needed = std::min(kMaxCalmMs, g_calm_needed * 2);
        g_last_down = 0;
        g_last_over = g_calm_since = now;
        set_n(std::min(g_max, g_n + (q > 4 * g_queue_ms ? 2 : 1)), q);
    } else if (q > g_queue_ms / 4) {
        g_calm_since = now;
    } else {
        if (now - g_last_over >= kMaxCalmMs) g_calm_needed = kCalmMs;
        if (now - g_calm_since >= g_calm_needed && g_n > g_min) {
            g_last_down = g_calm_since = now;
            set_n(g_n - 1, q);
        }
    }
}

uint64_t __fastcall moved_detour(void* a, const double* last, const double* now, uint32_t interval)
{
    const uint32_t limit = std::max(g_tolerance_ticks, static_cast<uint32_t>(g_n));
    if (interval > limit) {
        interval = limit;
        g_tightened++;
    }
    return g_orig_moved(a, last, now, interval);
}

// Update thread, at the start of each loop pass (the host tick that reads the byte runs there too).
void on_begin(void*)
{
    DWORD now = GetTickCount();
    if (now - g_last_step < kStepMs) return;
    g_last_step = now;
    step(now, net_send_queue_ms());
}

// ---------- linked vehicles on their carrier's schedule ----------
constexpr uintptr_t kPreStep = 0x1405ec4b0;

using PreStep_t = void(__fastcall*)(uint8_t* world, uint32_t tick);
PreStep_t g_orig_pre = nullptr;
const uint8_t* g_world = nullptr; // update thread only, like everything below
size_t g_world_vehicles = 0;
constexpr size_t kEntryId = 4, kEntryBodies = 8, kEntryState = 0x10, kBodyScene = 0x718, kSceneBt = 0xb8,
                 kBtConstraintCount = 0x4f4, kBtConstraints = 0x500, kConstraintA = 0x28, kConstraintB = 0x30,
                 kRecordPlayer = 0x80, kHostTick = 0x33c;
constexpr uint32_t kRebuildTicks = 30, kFreshTicks = 720;

std::unordered_map<int, int> g_group_of;   // vehicle id -> group, only vehicles linked to another vehicle
std::vector<std::vector<int>> g_members;   // group -> its vehicle ids
struct Seen { uint32_t tick, interval; };
std::unordered_map<uint64_t, Seen> g_seen; // (vehicle id, player id) -> smallest body interval at its last evaluation
struct Due { uint32_t tick, due; };
std::unordered_map<uint64_t, Due> g_due; // (vehicle id, player id) -> its smallest body next-send tick, when seen
uint64_t g_pulled = 0;
uint32_t g_rebuilt_tick = 0;
uint32_t g_groups_gen = 0; // bumped on every rebuild_groups()
bool g_rebuilt = false;
uint64_t g_lowered = 0, g_link_calls = 0, g_bad_reads = 0;
bool g_phase_lock = false; // the due-check hook is in (link_due below)
uint32_t g_lowered_from = 0, g_lowered_to = 0; // the largest lowering since the last report
DWORD g_link_report = 0;
bool g_first_group_logged = false;

void link_report(DWORD now);
void __fastcall pre_step_detour(uint8_t* world, uint32_t tick)
{
    g_world = world;
    g_orig_pre(world, tick);
    link_report(GetTickCount());
}

bool read_u64(const void* p, uint64_t& out)
{
    __try {
        out = *static_cast<const volatile uint64_t*>(p);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
bool read_u32(const void* p, uint32_t& out)
{
    __try {
        out = *static_cast<const volatile uint32_t*>(p);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
const uint8_t* ptr_at(const void* base, size_t offset)
{
    uint64_t v = 0;
    if (!base || !read_u64(static_cast<const uint8_t*>(base) + offset, v)) {
        if (base) g_bad_reads++;
        return nullptr;
    }
    return reinterpret_cast<const uint8_t*>(v);
}

template <typename F> void for_ring(const uint8_t* ring, F&& f)
{
    uint32_t cap = 0, first = 0, count = 0;
    const uint8_t* data = ptr_at(ring, 0);
    if (!data || !read_u32(ring + 8, cap) || !read_u32(ring + 0xc, first) || !read_u32(ring + 0x10, count)) return;
    if (!cap || count > cap || cap > 1000000) return;
    for (uint32_t i = 0; i < count; ++i)
        if (const uint8_t* e = ptr_at(data, size_t((first + i) % cap) * 8)) f(e);
}

int find_root(std::vector<int>& parent, int i)
{
    while (parent[i] != i) i = parent[i] = parent[parent[i]];
    return i;
}

void rebuild_groups()
{
    g_group_of.clear();
    g_members.clear();
    if (!g_world || !g_world_vehicles) return;
    std::vector<int> ids;
    std::unordered_map<const uint8_t*, int> owner; // btRigidBody -> index into ids
    std::vector<const uint8_t*> bts;
    for_ring(g_world + g_world_vehicles, [&](const uint8_t* v) {
        uint32_t state = 0, id = 0;
        uint64_t flag = 0;
        if (!read_u32(v + kEntryState, state) || state != 5 || !read_u32(v + kEntryId, id) || !read_u64(v, flag) ||
            (flag & 0xff))
            return;
        const int index = static_cast<int>(ids.size());
        ids.push_back(static_cast<int>(id));
        for_ring(ptr_at(v, kEntryBodies), [&](const uint8_t* body) {
            if (const uint8_t* bt = ptr_at(ptr_at(body, kBodyScene), kSceneBt)) {
                owner.emplace(bt, index);
                bts.push_back(bt);
            }
        });
    });
    std::vector<int> parent(ids.size());
    for (size_t i = 0; i < parent.size(); ++i) parent[i] = static_cast<int>(i);
    bool any = false;
    for (const uint8_t* bt : bts) {
        uint32_t n = 0;
        const uint8_t* refs = ptr_at(bt, kBtConstraints);
        if (!read_u32(bt + kBtConstraintCount, n) || !refs || n > 4096) continue;
        const int self = owner[bt];
        for (uint32_t k = 0; k < n; ++k) {
            const uint8_t* c = ptr_at(refs, size_t(k) * 8);
            const uint8_t *a = ptr_at(c, kConstraintA), *b = ptr_at(c, kConstraintB);
            const uint8_t* other = a == bt ? b : a;
            auto it = other ? owner.find(other) : owner.end();
            if (it == owner.end() || it->second == self) continue;
            const int ra = find_root(parent, self), rb = find_root(parent, it->second);
            if (ra != rb) {
                parent[ra] = rb;
                any = true;
            }
        }
    }
    if (!any) return;
    std::unordered_map<int, int> group_of_root;
    std::vector<int> size(ids.size(), 0);
    for (size_t i = 0; i < ids.size(); ++i) size[find_root(parent, static_cast<int>(i))]++;
    for (size_t i = 0; i < ids.size(); ++i) {
        const int root = find_root(parent, static_cast<int>(i));
        if (size[root] < 2) continue;
        auto [it, added] = group_of_root.emplace(root, static_cast<int>(g_members.size()));
        if (added) g_members.emplace_back();
        g_members[it->second].push_back(ids[i]);
        g_group_of[ids[i]] = it->second;
    }
}

uint64_t seen_key(int vehicle, uint16_t player) { return (uint64_t(uint32_t(vehicle)) << 16) | player; }

// Right after the game computed one body's capped interval for one player (ecx); see the comment at the top.
void link_interval(swml4::patch::Registers& r)
{
    uint32_t tick = 0, id = 0;
    uint64_t player_word = 0;
    if (!read_u32(reinterpret_cast<const uint8_t*>(r.r15) + kHostTick, tick)) return;
    if (!g_rebuilt || tick - g_rebuilt_tick >= kRebuildTicks || tick < g_rebuilt_tick) {
        g_rebuilt = true;
        g_rebuilt_tick = tick;
        rebuild_groups();
        g_groups_gen++; // link_due's per-vehicle cache holds group indexes of the old numbering
        for (auto it = g_due.begin(); it != g_due.end();)
            it = tick - it->second.tick > 2 || !g_group_of.count(int(it->first >> 16)) ? g_due.erase(it) : std::next(it);
        for (auto it = g_seen.begin(); it != g_seen.end();)
            it = tick - it->second.tick > 2 * kFreshTicks || !g_group_of.count(int(it->first >> 16)) ? g_seen.erase(it)
                                                                                                    : std::next(it);
    }
    if (g_group_of.empty()) return;
    if (!read_u32(reinterpret_cast<const uint8_t*>(r.r14 - 8) + kEntryId, id)) return;
    auto group = g_group_of.find(static_cast<int>(id));
    if (group == g_group_of.end()) return;
    if (!read_u64(reinterpret_cast<const uint8_t*>(r.rbx) + kRecordPlayer, player_word)) return;
    const uint16_t player = static_cast<uint16_t>(player_word);
    const uint32_t own = static_cast<uint32_t>(r.rcx);
    g_link_calls++;
    Seen& s = g_seen[seen_key(static_cast<int>(id), player)];
    if (s.tick != tick) s = {tick, own};
    else s.interval = std::min(s.interval, own);
    uint32_t best = own;
    for (int m : g_members[group->second]) {
        if (m == static_cast<int>(id)) continue;
        auto f = g_seen.find(seen_key(m, player));
        if (f != g_seen.end() && tick - f->second.tick <= kFreshTicks) best = std::min(best, f->second.interval);
    }
    if (best >= own) return;
    r.rcx = best;
    g_lowered++;
    if (own - best > g_lowered_from - g_lowered_to) {
        g_lowered_from = own;
        g_lowered_to = best;
    }
    if (!g_first_group_logged) {
        g_first_group_logged = true;
        swlog("vehicle corrections: linked vehicle %u corrected on its group's schedule for player %u: every %u tick(s) "
              "instead of %u (%zu vehicles in its group)",
              id, player, best, own, g_members[group->second].size());
    }
}

// Phase: equal intervals still left a carrier and its missiles corrected on different ticks (each its own next-send
// tick), so at a distance (every 120-180 ticks) each was blended to a host pose of a different moment and they drifted
// apart between corrections (live 22:19: lags 180 / 180, missiles 1-11 m off their turret at 2 km). Here, right where
// the game asks whether a body is due for a player (`mov eax, [r15 + 0x33c]` before `cmp [rbx + 0x84], eax`), a linked
// vehicle's next-send tick is pulled forward to its group's earliest, so the whole group is evaluated, and sent, on the
// same tick. A member's next-send tick is known from this tick, or from the last one if it wasn't due then (if it was,
// it may just have been sent and moved on). Only ever earlier: a vehicle is never held back.

void link_due(swml4::patch::Registers& r)
{
    if (g_group_of.empty()) return;
    const uint32_t tick = static_cast<uint32_t>(r.rax); // the mov just loaded it
    // every body of every vehicle comes through here for every player: one lookup per vehicle and tick
    static uint64_t last_r14 = 0;
    static uint32_t last_tick = 0, last_id = 0, last_gen = 0;
    static int last_group = -1;
    if (r.r14 != last_r14 || tick != last_tick || last_gen != g_groups_gen) {
        uint32_t vid = 0;
        if (!read_u32(reinterpret_cast<const uint8_t*>(r.r14 - 8) + kEntryId, vid)) return;
        auto g = g_group_of.find(static_cast<int>(vid));
        last_r14 = r.r14;
        last_tick = tick;
        last_gen = g_groups_gen;
        last_id = vid;
        last_group = g == g_group_of.end() ? -1 : g->second;
    }
    if (last_group < 0 || last_group >= static_cast<int>(g_members.size())) return;
    const uint32_t id = last_id;
    uint32_t due = 0;
    uint64_t player_word = 0;
    uint8_t* rec = reinterpret_cast<uint8_t*>(r.rbx);
    if (!read_u32(rec + 0x84, due) || !read_u64(rec + kRecordPlayer, player_word)) return;
    const uint16_t player = static_cast<uint16_t>(player_word);
    Due& d = g_due[seen_key(static_cast<int>(id), player)];
    if (d.tick != tick) d = {tick, due};
    else d.due = std::min(d.due, due);
    uint32_t best = due;
    for (int m : g_members[last_group]) {
        if (m == static_cast<int>(id)) continue;
        auto f = g_due.find(seen_key(m, player));
        if (f == g_due.end()) continue;
        const Due& o = f->second;
        if (o.tick == tick || (o.tick + 1 == tick && o.due > o.tick)) best = std::min(best, o.due);
    }
    if (best >= due) return;
    *reinterpret_cast<uint32_t*>(rec + 0x84) = best; // the game's own record, on its own thread
    g_pulled++;
}

void link_report(DWORD now)
{
    if (now - g_link_report < 60000) return;
    g_link_report = now;
    if (!g_link_calls && g_group_of.empty()) return;
    size_t vehicles = 0;
    for (const auto& m : g_members) vehicles += m.size();
    swlog("vehicle corrections 60s: %zu linked groups (%zu vehicles); %llu linked-body intervals, %llu lowered to their "
          "group's (largest %u -> %u ticks); %llu next-send ticks pulled to their group's%s",
          g_members.size(), vehicles, static_cast<unsigned long long>(g_link_calls), static_cast<unsigned long long>(g_lowered),
          g_lowered_from, g_lowered_to, static_cast<unsigned long long>(g_pulled), g_bad_reads ? " (some reads failed)" : "");
    g_link_calls = g_lowered = g_pulled = 0;
    g_lowered_from = g_lowered_to = 0;
}

bool install_link_groups(uint8_t* interval_site)
{
    static const uint8_t kAround[] = {0x83, 0xC0, 0x00, 0xB9, 0x00, 0x00, 0x00, 0x00, 0x3B, 0xC1, 0x0F, 0x42, 0xC8,
                                      0x8B, 0x83, 0x88, 0x00, 0x00, 0x00, 0x8D, 0x34, 0x40, 0xC1, 0xEE, 0x02};
    static const bool kMasked[sizeof kAround] = {false, false, true, false, true, true, true, true};
    if (!interval_site) return false;
    for (size_t i = 0; i < sizeof kAround; ++i)
        if (!kMasked[i] && interval_site[i] != kAround[i]) return false;
    // Searched back from the site (the function starts 0x7fa before it in the original, the client and the server).
    const uint8_t* fn = interval_site - 0x1000;
    static const uint8_t kTick[] = {0x41, 0x8B, 0x87, 0x3C, 0x03, 0x00, 0x00, 0x39, 0x83, 0x84, 0x00, 0x00, 0x00};
    static const uint8_t kEntry[] = {0x4C, 0x8D, 0x71, 0x08, 0x49, 0x8B, 0x06, 0x8B, 0x40, 0x10};
    auto has = [&](const uint8_t* pattern, size_t n) {
        for (const uint8_t* p = fn; p + n <= interval_site; ++p)
            if (!memcmp(p, pattern, n)) return true;
        return false;
    };
    if (!has(kTick, sizeof kTick) || !has(kEntry, sizeof kEntry)) return false;
    // The due check: the one kTick in the window (0xd6 before the site in the original, the client and the server).
    // Two of them: not the code this was written for, so only the same-tick sending stays off.
    uint8_t* due_site = nullptr;
    int due_sites = 0;
    for (uint8_t* p = interval_site - 0x1000; p + sizeof kTick <= interval_site; ++p)
        if (!memcmp(p, kTick, sizeof kTick)) {
            due_sites++;
            due_site = p;
        }
    if (due_sites != 1) due_site = nullptr;
    g_world_vehicles = game_field("world", 0x4ca8);
    if (!g_world_vehicles) return false;
    if (!hook_game(kPreStep, reinterpret_cast<void*>(&pre_step_detour), reinterpret_cast<void**>(&g_orig_pre)))
        return false;
    if (!swml4::patch::mid_hook(interval_site + 13, kAround + 13, 6, &link_interval)) return false;
    g_phase_lock = swml4::patch::mid_hook(due_site, kTick, 7, &link_due); // mov eax, [r15 + 0x33c]
    return true;
}

bool install()
{
    // Game 1.15.28 replaced the vehicle corrections this tunes (no more per-body motion-state events on an interval: every
    // vehicle's pose goes out in a compact stream each tick, buffered and faded by the client itself). Nothing is left.
    if (game_build() >= kGameBuild_1_15_28) {
        swlog("net: vehicle correction rate: retired on this game build (the game streams vehicle motion itself)");
        return true;
    }
    const wchar_t* ini = settings_ini();
    g_min = std::clamp(static_cast<int>(GetPrivateProfileIntW(L"net", L"correction_min_ticks", 1, ini)), 1, 5);
    g_max = std::clamp(static_cast<int>(GetPrivateProfileIntW(L"net", L"correction_max_ticks", 10, ini)), g_min, 30);
    g_queue_ms = std::max(10, static_cast<int>(GetPrivateProfileIntW(L"net", L"correction_queue_ms", 100, ini)));
    // Independent of the interval patch below: the game's own 5 ticks next to a body are kept as the floor when that
    // patch is off (g_n stays 5).
    g_tolerance_ticks = std::clamp(static_cast<int>(GetPrivateProfileIntW(L"net", L"correction_tolerance_ticks", 2, ini)), 0, 720);
    g_far = static_cast<int>(GetPrivateProfileIntW(L"net", L"correction_far_ticks", 180, ini));
    g_far = g_far <= 0 ? 0 : std::clamp(g_far, 60, kGameFarTicks);
    if (!g_tolerance_ticks)
        swlog("net: vehicle correction tolerance: the game's (grows with the player's distance; correction_tolerance_ticks=0)");
    else if (game_live_if_mapped(kMovedEnough) &&
             hook_game(kMovedEnough, &moved_detour, reinterpret_cast<void**>(&g_orig_moved)))
        swlog("net: vehicle correction tolerance: at most %u tick(s)' worth (%.2f degrees, %u mm) at any distance instead of "
              "growing with it; how often a far body is sent is unchanged (only matters while hosting)",
              g_tolerance_ticks, g_tolerance_ticks * 0.0573, g_tolerance_ticks * 2);
    else
        swlog("net: vehicle correction tolerance left as the game's (comparison function not found on this build)");
    if (GetPrivateProfileIntW(L"net", L"correction_link_groups", 1, ini) == 0)
        swlog("net: linked vehicles corrected on their own schedules (the game's; correction_link_groups=0)");
    else if (install_link_groups(reinterpret_cast<uint8_t*>(game_live_if_mapped(kIntervalAdd))))
        swlog("net: linked vehicles (missiles on hardpoints, anything on a connector) corrected on their group's schedule: "
              "the smallest interval of the group for each player%s (only matters while hosting)",
              g_phase_lock ? ", sent on the same tick as the rest of the group" : " (same-tick sending off: due check not found)");
    else
        swlog("net: linked vehicles corrected on their own schedules (the code around the interval doesn't match this build)");
    if (g_min == 5 && g_max == 5) {
        swlog("net: vehicle corrections at the game's rate (correction_min_ticks=5, correction_max_ticks=5)");
        return true;
    }
    g_site = reinterpret_cast<uint8_t*>(game_live_if_mapped(kIntervalAdd));
    if (!g_site || memcmp(g_site, kIntervalBytes, sizeof kIntervalBytes) != 0) {
        swlog("net: vehicle correction interval site has unexpected bytes - left at the game's 5 ticks");
        return true;
    }
    if (!swml()->on_loop(swml_self(), &on_begin, nullptr, nullptr, nullptr)) {
        swlog("net: vehicle corrections at the game's rate (the core didn't recognise the game loop)");
        return true;
    }
    set_n(g_min, 0);
    if (g_min == g_n && g_far) set_far(g_far); // set_n returns early when n already was g_min
    swlog("net: vehicle corrections: nearby vehicles every %d tick(s) instead of 5 while the upload keeps up, up to every %d "
          "when a player's send queue passes %d ms (only matters while hosting); far vehicles at least every %d ticks "
          "instead of 720 while the upload keeps up",
          g_min, g_max, g_queue_ms, g_far ? g_far : kGameFarTicks);
    return true;
}

HookRegistrar reg{{"vehicle correction rate", /*needs_known_build=*/true, &install}};

} // namespace
