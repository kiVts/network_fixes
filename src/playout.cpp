
#include "hooks.h"
#include "log.h"
#include "game.h"
#include "net_shared.h"
#include "ride_through.h"
#include "sdk.h"
#include "sim_priority.h"

#include <windows.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <mutex>
#include <vector>

uint8_t* loop_spin_find(void (*loop_begin)(void*), const char** why); // loop_spin.cpp

namespace {

constexpr uintptr_t kCatchUp = 0x1408686c0, kClientSend = 0x14023e590, kClockMs = 0x140174f60;
constexpr uint32_t kLastTick = 0xce490, kQueueCount = 0xce300, kServerStep = 0xce3b0;
constexpr uint32_t kTargetField = 0xce3d0, kGameTarget = 4;
uint32_t g_off_target = 0; // 0: the constant form (nothing to check)
uint32_t g_off_last_tick = kLastTick, g_off_queue = kQueueCount, g_off_step = kServerStep;
constexpr uint32_t kBacklogTicks = 14; // above this the game's own fast catch-up plays
constexpr double kBehindTicks = 2;     // this far above the target: catching up (a tick every loop, shorter loops)
constexpr double kTwoAboveTicks = 6;   // two ticks in one update only this far above the target (two-tick lock)
constexpr double kGameTickMs = 16.0;   // a host that isn't lagging makes one tick per 16 ms
constexpr double kStalePaceTicks = 4;
constexpr double kShortFreezeMs = 150; // a freeze this short is one a slightly deeper queue would have covered
constexpr double kFloorRaiseMs = 5000; // two short freezes within this raise the floor by one tick
constexpr double kFloorHoldMs = 30000; // the floor drops one tick after this long without a short freeze
constexpr int64_t kStallGapUs = 250000; // a gap this long is the host stalling, not jitter: the window starts after it

using U = uint64_t;
using CatchUp_t = void(__fastcall*)(U, U, U, U, U);
using ClientSend_t = void(__fastcall*)(U, U, U, U);
using Clock_t = uint32_t(__fastcall*)();
CatchUp_t g_orig_catchup = nullptr;
ClientSend_t g_orig_send = nullptr;
Clock_t g_clock = nullptr;

int g_mode = 1; // 0 observe, 1 while redundant copies arrive, 2 always
bool g_on = false;
int g_min_ticks = 1;
double g_max_ms = 50;
int g_max_per_update = 2; // ticks one update may play (the queue keeps the rest)

int g_catch_spin_ms = 13;      // [net] catchup_spin_ms (0 = off)
uint8_t* g_spin_imm = nullptr;
int g_spin_ms = 16;            // as it is now
DWORD g_spin_wanted_at = 0;    // last decide() that wanted it short (GetTickCount)
int g_want_spin = 0;           // this decide(): the spin it wants (0 = the game's 16)
uint64_t g_short_updates = 0;  // updates played with the short spin (log window)
// Slow host: the loop stretched to when the next tick is due (header, "slow host"). [net] pace_slow_host.
bool g_pace_slow = true;
constexpr int kMaxPaceSpinMs = 40; // a host under 25 ticks/s: loops of 40 ms, the rest as before
uint64_t g_paced_updates = 0;      // updates played with a stretched spin (log window)
uint8_t* g_cap_imm = nullptr;
int g_cap = 10;                  // as it is now
int g_catch_max_ticks = 1;       // [net] catchup_max_ticks (10 = the game's)
int g_elastic_ticks = 2;         // [net] elastic_ticks (1 = never more than the rules above)
using ElasticFn = uint32_t(__cdecl*)();
std::atomic<ElasticFn> g_elastic_fn{nullptr}; // looked up from the update and network threads
std::atomic<DWORD> g_elastic_looked{0};
uint64_t g_elastic_updates = 0, g_elastic_ticks_played = 0;
std::atomic<uint32_t> g_update_ticks{0}; // the ticks this update plays when playout steers it (0: unknown / the game's)
bool g_elastic_update = false;            // elastic_now() once per update (decide()): the plan and the cap agree
// While this PC batches (an elastic update of 2+ ticks within the last 2 s) the render thread runs one priority step up
// ([net] elastic_render_boost, default 1): on 2 logical processors a batch's longer update otherwise starves it (the
// render thread never waits for the update thread: it redraws the last state, but it has to get the CPU).
std::atomic<uint64_t> g_elastic_last_ms{0};
bool g_elastic_boost = true;
bool g_elastic_slack = true; // [net] elastic_report_slack: the backlog report leaves out what batching absorbs
int g_elastic_fps = 90;      // [net] elastic_fps_cap (0 = no cap; 60 gave the same world speed with rougher frames)
bool g_el_boosted = false;   // render thread
int g_el_prio_before = THREAD_PRIORITY_NORMAL;
int64_t g_el_last_us = 0;
HANDLE g_el_timer = nullptr;
LARGE_INTEGER g_el_freq{};
void elastic_hold_frame()
{
    if (g_elastic_fps <= 0) return;
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    const int64_t now = int64_t(double(c.QuadPart) * 1e6 / double(g_el_freq.QuadPart));
    const int64_t w = sim_priority::wait_us(now, g_el_last_us, 1000000 / g_elastic_fps);
    if (w <= 0) return;
    LARGE_INTEGER due;
    due.QuadPart = -w * 10;
    if (g_el_timer && SetWaitableTimer(g_el_timer, &due, 0, nullptr, nullptr, FALSE)) WaitForSingleObject(g_el_timer, DWORD(w / 1000 + 50));
    else Sleep(DWORD((w + 999) / 1000));
}
void elastic_on_present(void*, void*)
{
    const uint64_t last = g_elastic_last_ms.load(std::memory_order_relaxed);
    const bool want = last && GetTickCount64() - last < 2000;
    if (want && g_el_boosted) elastic_hold_frame();
    if (!want) g_el_last_us = 0;
    if (want == g_el_boosted) return;
    HANDLE self = GetCurrentThread(); // only from the thread's own priority, and back to it: never over another choice
    if (want) {
        g_el_prio_before = GetThreadPriority(self);
        if (g_el_prio_before == THREAD_PRIORITY_NORMAL && SetThreadPriority(self, THREAD_PRIORITY_ABOVE_NORMAL)) g_el_boosted = true;
    } else {
        if (GetThreadPriority(self) == THREAD_PRIORITY_ABOVE_NORMAL) SetThreadPriority(self, g_el_prio_before);
        g_el_boosted = false;
    }
}
bool elastic_now()
{
    if (g_elastic_ticks <= 1) return false;
    ElasticFn fn = g_elastic_fn.load(std::memory_order_acquire);
    if (!fn) {
        const DWORD now = GetTickCount(), looked = g_elastic_looked.load(std::memory_order_relaxed);
        if (looked && now - looked < 5000) return false;
        g_elastic_looked.store(now, std::memory_order_relaxed);
        if (HMODULE m = GetModuleHandleW(L"physics_fixes.dll"))
            fn = reinterpret_cast<ElasticFn>(GetProcAddress(m, "swml_elastic_v1"));
        if (!fn) return false;
        g_elastic_fn.store(fn, std::memory_order_release);
    }
    return fn() != 0;
}
DWORD g_update_tid = 0;          // the update loop's thread (loop-begin event)
uint64_t g_capped_updates = 0;   // game catch-up updates with the cap lowered (log window)

uint8_t* resolve_cap(); // below, beside install_cap
bool cap_imm_valid(const uint8_t* imm)
{
    if (!imm) return false;
    __try {
        return imm[-2] == 0x41 && imm[-1] == 0xBF && imm[0] >= 1 && imm[0] <= 10 && imm[1] == 0 && imm[2] == 0 && imm[3] == 0 &&
               ((imm[4] == 0x41 && imm[5] == 0x3B && imm[6] == 0xCF) || (imm[4] == 0x75 && imm[5] == 0x07));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void set_cap(int k)
{
    if (k == g_cap) return;
    g_cap = k;
    if (!g_cap_imm) return;
    if (!cap_imm_valid(g_cap_imm)) { // the code changed under us: never write again
        g_cap_imm = nullptr;
        g_catch_max_ticks = 10;
        return;
    }
    DWORD old;
    if (!VirtualProtect(g_cap_imm, 1, PAGE_EXECUTE_READWRITE, &old)) return;
    *g_cap_imm = uint8_t(k); // the low byte of the imm32 (its other bytes are 0 for 1..10): one byte, read whole
    VirtualProtect(g_cap_imm, 1, old, &old);
    FlushInstructionCache(GetCurrentProcess(), g_cap_imm, 1);
}

bool spin_imm_valid(const uint8_t* imm)
{
    if (!imm) return false;
    __try {
        return imm[-2] == 0x83 && imm[-1] == 0xF8 && imm[0] >= 1 && imm[0] <= 64 && imm[1] == 0x72;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void set_spin(int ms)
{
    if (ms == g_spin_ms) return;
    g_spin_ms = ms;
    if (!g_spin_imm) return;
    if (!spin_imm_valid(g_spin_imm)) { // the code changed under us: never write again
        g_spin_imm = nullptr;
        return;
    }
    DWORD old;
    if (!VirtualProtect(g_spin_imm, 1, PAGE_EXECUTE_READWRITE, &old)) return;
    *g_spin_imm = uint8_t(ms); // one byte: the loop reads either value, both are valid
    VirtualProtect(g_spin_imm, 1, old, &old);
    FlushInstructionCache(GetCurrentProcess(), g_spin_imm, 1);
}

void spin_loop_begin(void*)
{
    g_update_tid = GetCurrentThreadId();
    if (GetTickCount() - g_spin_wanted_at > 200) { // no client decision lately: the game's values
        if (g_spin_ms != 16) set_spin(16);
        if (g_cap != 10) set_cap(10);
    }
}

// --- arrivals (network thread -> update thread) --------------------------------------------
constexpr size_t kWindow = 600;
std::mutex g_arr_mu;
std::vector<int64_t> g_arrivals; // ring, guarded by g_arr_mu
size_t g_arr_next = 0;
uint64_t g_arr_total = 0;

// --- update thread only ------------------------------------------------------------------
thread_local uint8_t* g_game = nullptr;
thread_local bool g_in_catchup = false;
LARGE_INTEGER g_freq{};
LONGLONG g_prev_qpc = 0;
double g_credit = 0;     // ticks owed to the playback
double g_depth_s = -1;   // smoothed queue depth
double g_target = 4;     // ticks
double g_jitter_ms = 0, g_period_ms = 16.67;
LONGLONG g_target_lowered = 0;
uint64_t g_seen_total = 0;
// Freeze feedback: the floor under the target, raised by repeated short freezes.
int g_floor = 0;              // extra ticks over min_ticks
LONGLONG g_freeze_start = 0;  // the queue ran dry with a tick due here (0 = playing)
LONGLONG g_last_short = 0;    // the last short freeze ended here (the floor's hold)
LONGLONG g_pending_short = 0; // a short freeze waiting for a second one (0 = none)
LONGLONG g_floor_changed = 0;
uint64_t g_short_freezes = 0; // for the log window
uint64_t g_stall_gaps = 0;    // host stalls seen in the arrival window (for the log)
int64_t g_last_stall_at = 0;  // receive time of the arrival after the last stall counted

// stats for the 10 s log line
LONGLONG g_win_start = 0;
uint64_t g_calls = 0, g_starved = 0, g_vanilla = 0;
double g_starved_ms = 0, g_depth_sum = 0, g_rate_min = 9, g_rate_max = 0;
uint32_t g_depth_min = UINT32_MAX, g_depth_max = 0;

// For host pacing: ticks queued beyond the playout target, read by the network thread (pacing report).
std::atomic<int> g_report_depth{-1};
std::atomic<DWORD> g_report_at{0};

double qpc_ms(LONGLONG a, LONGLONG b) { return double(b - a) * 1000.0 / double(g_freq.QuadPart); }

constexpr uintptr_t kApply = 0x14085aeb0, kPop = 0x140898b30, kNew = 0x140958c28, kAlignedMalloc = 0x1409b2d6c,
                    kIsHostByte = 0x140ceb6ff;
constexpr uint32_t kTickNo = 0x33c;
uint32_t g_off_tick_no = kTickNo;                         // on the running build (game_field "session", install_ride)
constexpr uint32_t kEntryTick = 0x10, kEntryEvents = 0x18, kEntrySize = 0x30;
constexpr uint32_t kRingCap = 0x8, kRingHead = 0xc, kRingCount = 0x10; // the queue ring: data +0
constexpr uint32_t kRideMinReal = 120;                    // real ticks played before the first borrow (just joined)
using Apply_t = void(__fastcall*)(U, U, U, U, U, U);
using Pop_t = void(__fastcall*)(U);
using New_t = void*(__cdecl*)(size_t);
using AlignedMalloc_t = void*(__cdecl*)(size_t, size_t);
Apply_t g_orig_apply = nullptr, g_apply_top = nullptr;
Pop_t g_pop = nullptr;
New_t g_new = nullptr;
AlignedMalloc_t g_amalloc = nullptr;
const volatile uint8_t* g_is_host_byte = nullptr;
bool g_ride = false;        // [net] ride_through and everything it needs bound
int g_ride_max_ms = 2000, g_ride_alone_ms = 150;
uintptr_t g_ring_off = 0;
thread_local U tl_p2 = 0, tl_p3 = 0, tl_p4 = 0; // the running catch-up's arguments
U g_apply_a4 = 0;
                            // build): an offset, so a game object from an earlier session is never passed on
uint8_t g_entry_head[kEntryEvents]{};
bool g_have_head = false;
bool g_ticks_valid = false;
uint32_t g_real = 0, g_sim = 0; // newest host tick applied, newest tick simulated (ahead of g_real while riding)
std::atomic<uint32_t> g_host_tick_seen{0}; // newest real host tick applied, for any thread (sim_priority.cpp)
uint64_t g_real_count = 0;
LONGLONG g_last_real_qpc = 0, g_last_call_qpc = 0;
U g_synthetic[16]{};        // borrowed updates made in this call
int g_synthetic_n = 0;
thread_local bool tl_applying = false;
thread_local uint32_t tl_apply_tick = 0;
// stats (10 s window) and the current episode
uint64_t g_rides = 0, g_borrowed = 0, g_late = 0;
uint32_t g_ride_most = 0, g_ride_most_win = 0;
double g_ride_ms = 0;
LONGLONG g_ride_start = 0;
uint64_t g_ride_cutoffs = 0;
constexpr double kSilentMs = 100;      // the host's catch-up counts a gap over 100 ms (catchup_stall_ms)
constexpr double kNoProgressMs = 1000; // updates flowing again, debt not shrinking for this long: no burst is coming
constexpr double kBacklogQuietMs = 3000; // no borrowing this soon after the game's own catch-up (joining)
constexpr uint32_t kMaxOwnTicks = 30;     // most lead without a burst coming (0.5 s)
constexpr double kOwnLeadPace = 0.5;      // borrowed ticks per host tick while that lead is paid back
uint32_t g_expect = 0;                  // part of the debt a burst should pay
uint32_t g_borrowed_since_real = 0;     // ticks played on borrow since the last real update
bool g_silence_counted = false;         // the current silence's borrowed ticks are in g_expect
LONGLONG g_flow_since = 0;              // updates flowing again after a silence
LONGLONG g_progress_qpc = 0;            // the debt last shrank to a new low here
uint32_t g_debt_low = 0;
LONGLONG g_last_backlog_qpc = 0;
uint64_t g_expect_dropped = 0;          // bursts that didn't come (stats)

uint8_t* ring_ptr() { return g_game + g_ring_off; }
uint32_t& ring_count() { return *reinterpret_cast<uint32_t*>(ring_ptr() + kRingCount); }
U ring_head_entry()
{
    uint8_t* r = ring_ptr();
    uint32_t cap = *reinterpret_cast<uint32_t*>(r + kRingCap);
    if (!cap || !ring_count()) return 0;
    U* data = *reinterpret_cast<U**>(r);
    return data[*reinterpret_cast<uint32_t*>(r + kRingHead) % cap];
}
bool is_synthetic(U entry)
{
    for (int i = 0; i < g_synthetic_n; i++)
        if (g_synthetic[i] == entry) return true;
    return false;
}

void ride_reset(const char* why)
{
    if (g_ticks_valid && why) swlog("ride-through: tick state reset (%s)", why);
    g_ticks_valid = false;
    g_real = g_sim = 0;
    g_real_count = 0;
    g_ride_start = 0;
    g_expect = g_borrowed_since_real = g_debt_low = 0;
    g_silence_counted = false;
    g_flow_since = g_progress_qpc = 0;
    ride_clear_samples();
}

// An update was applied (the game's loop, or a late one here).
void note_applied(uint32_t t, bool synthetic, LONGLONG now)
{
    if (synthetic) {
        g_sim = t;
        return;
    }
    g_host_tick_seen.store(t, std::memory_order_relaxed);
    if (!g_ticks_valid || t + 1000 < g_real || t > g_sim + 100000) {
        if (g_ticks_valid) ride_reset("tick numbers jumped");
        g_ticks_valid = true;
        g_real = g_sim = t;
        g_real_count = 0;
    }
    if (g_last_real_qpc && qpc_ms(g_last_real_qpc, now) > kSilentMs) g_flow_since = now; // flowing again after a silence
    g_borrowed_since_real = 0;
    g_silence_counted = false;
    if (t > g_real) g_real = t;
    if (t > g_sim) g_sim = t;
    g_expect = std::min(g_expect, g_sim - g_real);
    g_real_count++;
    g_last_real_qpc = now;
    if (g_ride_start && g_real >= g_sim) { // the debt is paid
        g_ride_ms += qpc_ms(g_ride_start, now);
        g_ride_start = 0;
        if (g_ride_most >= 5) {
            // The updates that paid it came in a burst (the host making up its stall): no measure of the network's
            // jitter. Measuring starts over, as after the game's own catch-up below.
            std::lock_guard lock(g_arr_mu);
            g_arrivals.clear();
            g_arr_next = 0;
            g_jitter_ms = 0;
            g_period_ms = kGameTickMs;
        }
        g_ride_most = 0;
    }
}

// Apply the queued updates whose ticks this client already simulated (borrowed), without simulating them again.
void apply_late()
{
    if (!g_ticks_valid || g_sim <= g_real || !g_apply_a4 || !tl_p4) return;
    bool any = false;
    while (ring_count() > 0) {
        U e = ring_head_entry();
        if (!e) break;
        uint32_t t = *reinterpret_cast<const uint32_t*>(e + kEntryTick);
        if (!(t > g_real && t <= g_sim)) break;
        *reinterpret_cast<uint32_t*>(tl_p4 + g_off_tick_no) = t;
        g_apply_top(U(g_game), tl_p2, tl_p4, U(g_game) + g_apply_a4, e + kEntryEvents, tl_p3); // through every mod's apply hook
        g_pop(U(ring_ptr()));
        g_late++;
        any = true;
    }
    if (any) *reinterpret_cast<uint32_t*>(tl_p4 + g_off_tick_no) = g_sim;
}

// Queue `k` borrowed (empty) updates for the next ticks. Returns how many were queued.
int queue_borrowed(int k)
{
    uint8_t* r = ring_ptr();
    uint32_t& cap = *reinterpret_cast<uint32_t*>(r + kRingCap);
    uint32_t& head = *reinterpret_cast<uint32_t*>(r + kRingHead);
    uint32_t& count = *reinterpret_cast<uint32_t*>(r + kRingCount);
    U*& data = *reinterpret_cast<U**>(r);
    if (count != 0) return 0;
    if (cap < uint32_t(k)) {
        if (data || cap) return 0; // an empty ring keeps no storage (the pop frees it); anything else isn't ours to touch
        void* d = g_amalloc(size_t(16) * sizeof(U), 16); // as the game's own ring growth: _aligned_malloc(n * 8, 16)
        if (!d) return 0;
        data = static_cast<U*>(d);
        cap = 16;
        head = 0;
    }
    int made = 0;
    for (int i = 0; i < k && g_synthetic_n < int(std::size(g_synthetic)); i++) {
        uint8_t* e = static_cast<uint8_t*>(g_new(kEntrySize));
        if (!e) break;
        memcpy(e, g_entry_head, kEntryEvents);
        *reinterpret_cast<uint32_t*>(e + kEntryTick) = g_sim + 1 + uint32_t(i);
        memset(e + kEntryEvents, 0, kEntrySize - kEntryEvents); // empty event ring: data, capacity, first, count
        data[(head + count) % cap] = U(e);
        count++;
        g_synthetic[g_synthetic_n++] = U(e);
        made++;
    }
    return made;
}

// After the game's loop: borrowed updates it didn't play go (they would be stale next time).
void drop_unplayed()
{
    while (g_synthetic_n && ring_count() > 0 && is_synthetic(ring_head_entry())) g_pop(U(ring_ptr()));
    g_synthetic_n = 0;
}

// Judged as of the moment the host went silent (ride_through.cpp: a silence carries no flags either).
double ride_limit_ms(LONGLONG now)
{
    const double silent = g_last_real_qpc ? std::max(0.0, qpc_ms(g_last_real_qpc, now)) : 0.0;
    return ride_host_catches_up_before(DWORD(std::min(silent, 600000.0))) ? g_ride_max_ms : g_ride_alone_ms;
}

// Jitter from Steam's receive times: lateness of each message against the earliest-arrival line.
void update_jitter()
{
    std::vector<int64_t> a;
    {
        std::lock_guard lock(g_arr_mu);
        if (g_arr_total == g_seen_total) return;
        g_seen_total = g_arr_total;
        size_t n = g_arrivals.size();
        a.reserve(n);
        for (size_t i = 0; i < n; i++) a.push_back(g_arrivals[(g_arr_next + i) % n]); // oldest first
    }
    if (a.size() < 60) return;
    size_t first = 0;
    for (size_t i = 1; i < a.size(); i++) {
        if (a[i] - a[i - 1] > kStallGapUs) {
            first = i;
            if (a[i] > g_last_stall_at) {
                g_last_stall_at = a[i];
                g_stall_gaps++;
            }
        }
    }
    size_t n = a.size() - first;
    if (n < 60) return;
    double period = double(a.back() - a[first]) / double(n - 1);
    if (period <= 0) return;
    std::vector<double> late(n);
    double base = 1e300;
    for (size_t i = 0; i < n; i++) {
        late[i] = double(a[first + i] - a[first]) - double(i) * period;
        base = std::min(base, late[i]);
    }
    for (double& l : late) l -= base;
    std::nth_element(late.begin(), late.begin() + (n * 80) / 100, late.end());
    g_jitter_ms = late[(n * 80) / 100] / 1000.0;
    g_period_ms = period / 1000.0;
}

void update_target(LONGLONG now)
{
    double tick_ms = std::clamp(g_period_ms, 8.0, 100.0);
    double cap = std::max(double(g_min_ticks), std::floor(g_max_ms / tick_ms));
    // Freeze feedback: the floor comes down a tick after kFloorHoldMs without a short freeze.
    if (g_floor > 0 && qpc_ms(g_floor_changed, now) > kFloorHoldMs && qpc_ms(g_last_short, now) > kFloorHoldMs) {
        g_floor--;
        g_floor_changed = now;
    }
    double want = std::max(std::ceil(g_jitter_ms / tick_ms) + 1, double(g_min_ticks + g_floor));
    want = std::clamp(want, double(g_min_ticks), cap);
    if (want >= g_target) {
        g_target = want;
        g_target_lowered = now;
    } else if (qpc_ms(g_target_lowered, now) > 2000) {
        g_target -= 1;
        g_target_lowered = now;
    }
}

uint32_t game_ticks(uint32_t e, uint32_t n)
{
    e = std::min(e, 100u);
    if (n > kGameTarget) e = ((n - kGameTarget) * (n - kGameTarget) + 20) * e / 20;
    return std::min(e / 16, 10u);
}

int elapsed_for(uint32_t k, uint32_t n, uint32_t* played)
{
    int lo = -1, hi = -1;
    for (int e = 0; e <= 100; e++) {
        if (game_ticks(e, n) == k) {
            if (lo < 0) lo = e;
            hi = e;
        } else if (lo >= 0) {
            break;
        }
    }
    if (lo >= 0 && (hi - lo >= 2 || hi == 100)) {
        *played = k;
        return (lo + hi) / 2;
    }
    for (int e = 99; e >= 0; e--) {
        if (game_ticks(e + 1, n) <= k) {
            *played = game_ticks(e, n);
            return e;
        }
    }
    return -1;
}

void log_window(LONGLONG now)
{
    double span = qpc_ms(g_win_start, now);
    if (span < 10000) return;
    if (g_elastic_updates) {
        swlog("playout elastic 10s: %llu updates played 2+ ticks (%.1f ticks each, at most %d)%s",
              static_cast<unsigned long long>(g_elastic_updates), double(g_elastic_ticks_played) / double(g_elastic_updates),
              g_elastic_ticks, g_el_boosted ? "; render thread raised" : "");
        g_elastic_updates = g_elastic_ticks_played = 0;
    }
    if (g_calls > 0) {
        swlog("playout 10s (%s): target %.0f ticks (jitter p80 %.1f ms, server tick %.1f ms)  depth avg %.1f min %u max %u  "
              "frozen %llu times / %.0f ms (%llu short)  speed %.2f..%.2f  game catch-up %llu calls  floor +%d  host stalls %llu  catching up by shorter loops %llu updates (spin %d ms)  paced to a slow host %llu updates  game catch-up capped at %d tick(s) %llu updates",
              g_on ? "on" : "observe only", g_target, g_jitter_ms, g_period_ms, g_depth_sum / double(g_calls),
              g_depth_min == UINT32_MAX ? 0 : g_depth_min, g_depth_max, static_cast<unsigned long long>(g_starved),
              g_starved_ms, static_cast<unsigned long long>(g_short_freezes), g_rate_min > 8 ? 1.0 : g_rate_min,
              g_rate_max < 0.01 ? 1.0 : g_rate_max, static_cast<unsigned long long>(g_vanilla), g_floor,
              static_cast<unsigned long long>(g_stall_gaps), static_cast<unsigned long long>(g_short_updates),
              g_catch_spin_ms, static_cast<unsigned long long>(g_paced_updates), g_catch_max_ticks,
              static_cast<unsigned long long>(g_capped_updates));
        g_short_updates = g_paced_updates = g_capped_updates = 0;
        if (g_rides || g_borrowed || g_late || g_ride_cutoffs || g_expect_dropped)
            swlog("ride-through 10s: rode %llu gaps (%.0f ms), %llu ticks played on borrow (most %u ahead), %llu late updates "
                  "applied without simulating, stopped at the limit %llu times (%.0f ms: host %s), now %u ahead (%u awaiting a burst), "
                  "%llu bursts that didn't come",
                  static_cast<unsigned long long>(g_rides), g_ride_ms + (g_ride_start ? qpc_ms(g_ride_start, now) : 0.0),
                  static_cast<unsigned long long>(g_borrowed), g_ride_most_win, static_cast<unsigned long long>(g_late),
                  static_cast<unsigned long long>(g_ride_cutoffs), ride_limit_ms(now),
                  ride_limit_ms(now) >= g_ride_max_ms ? "makes up its stalls" : "doesn't make up stalls",
                  g_ticks_valid && g_sim > g_real ? g_sim - g_real : 0u, g_expect, static_cast<unsigned long long>(g_expect_dropped));
    }
    g_rides = g_borrowed = g_late = g_ride_cutoffs = g_expect_dropped = 0;
    g_ride_most_win = 0;
    g_ride_ms = 0;
    if (g_ride_start) g_ride_start = now; // an episode still running: the rest of it counts in the next window
    g_win_start = now;
    g_short_freezes = g_stall_gaps = 0;
    g_calls = g_starved = g_vanilla = 0;
    g_starved_ms = g_depth_sum = 0;
    g_rate_min = 9;
    g_rate_max = 0;
    g_depth_min = UINT32_MAX;
    g_depth_max = 0;
}

// Nothing queued: play the ticks due on borrow (empty updates for the next tick numbers, through the game's own loop).
// False = can't (just joined, the host gone for longer than any borrow covers, the debt at its limit): the game's way.
bool ride_borrow(LONGLONG now, double dt, double tick_ms, uint32_t debt)
{
    if (!g_ticks_valid || !g_have_head || !g_apply_a4 || g_real_count < kRideMinReal) return false;
    if (g_is_host_byte && *g_is_host_byte) return false;
    if (g_last_backlog_qpc && qpc_ms(g_last_backlog_qpc, now) < kBacklogQuietMs) return false; // joining / catching up
    const double limit = ride_limit_ms(now);
    if (qpc_ms(g_last_real_qpc, now) > limit + 250) return false;
    // Lead no burst will pay (updates flowing) stays small: past kMaxOwnTicks, waiting beats carrying everything further on.
    const uint32_t own = debt > g_expect ? debt - g_expect : 0;
    if (own >= kMaxOwnTicks && qpc_ms(g_last_real_qpc, now) < kSilentMs) {
        g_ride_cutoffs++;
        return false;
    }
    const uint32_t max_debt = uint32_t(limit / tick_ms);
    if (debt >= max_debt) {
        if (debt) g_ride_cutoffs++;
        return false;
    }
    // Never faster than real time while ahead of the host; slower while the debt is the host's to make up only by waiting.
    double rate = std::clamp(1.0 + 0.06 * (g_depth_s - g_target), 0.8, 1.0);
    if (own && qpc_ms(g_last_real_qpc, now) < kSilentMs)
        rate = std::min(rate, kOwnLeadPace * std::min(1.0, kGameTickMs / tick_ms));
    // One borrowed tick per update (the two-tick lock above): a ride never needs to outrun real time.
    g_credit = std::min(g_credit + dt / tick_ms * rate, 1.999);
    uint32_t k = std::min<uint32_t>(static_cast<uint32_t>(g_credit), std::min<uint32_t>(1u, max_debt - debt));
    if (k == 0) return true; // nothing due yet
    int made = queue_borrowed(int(k));
    if (made <= 0) return false;
    uint32_t played = 0;
    int e = elapsed_for(uint32_t(made), uint32_t(made), &played);
    if (e < 0 || played == 0) {
        drop_unplayed();
        return false;
    }
    g_credit -= played;
    uint32_t now_ms = g_clock();
    *reinterpret_cast<float*>(g_game + g_off_step) = 16.0f;
    *reinterpret_cast<uint32_t*>(g_game + g_off_last_tick) = now_ms - static_cast<uint32_t>(e);
    if (!debt) {
        g_rides++;
        g_ride_start = now;
    }
    if (!g_freeze_start) g_freeze_start = now; // for the buffer's floor this is the freeze it replaced
    g_borrowed += played;
    g_borrowed_since_real += played;
    if (qpc_ms(g_last_real_qpc, now) > kSilentMs) { // the host is silent: a burst should pay these back
        if (!g_silence_counted) {
            // A new silence settles the last one: what its burst didn't pay by now is lead of our own. Kept, updates that
            // come in clumps over 100 ms apart from a host a little under 60 ticks/s would count every clump's shortfall as
            // still to come, and the lead would climb to the limit (2 s) and stay there. The debt's low starts over too.
            g_expect = g_borrowed_since_real;
            g_debt_low = 0;
            g_silence_counted = true;
        } else {
            g_expect += played;
        }
    }
    g_ride_most = std::max(g_ride_most, debt + played);
    g_ride_most_win = std::max(g_ride_most_win, debt + played);
    return true;
}

void decide_inner();
void decide()
{
    g_update_ticks.store(0, std::memory_order_relaxed); // every path: an update playout doesn't plan says nothing
    g_elastic_update = false;
    if (!g_game) return;
    if (g_off_target && *reinterpret_cast<const uint32_t*>(g_game + g_off_target) != kGameTarget) {
        static bool logged = false;
        if (!logged) {
            logged = true;
            swlog("playout: the game's catch-up keeps %u ticks queued, not %u: left to the game",
                  *reinterpret_cast<const uint32_t*>(g_game + g_off_target), kGameTarget);
        }
        set_spin(16);
        set_cap(10);
        return;
    }
    g_want_spin = 0;
    g_elastic_update = elastic_now();
    decide_inner();
    const int ms = g_want_spin ? g_want_spin : 16; // both wants are off when the spin wasn't found
    // The game's catch-up cap: lowered only for the update loop while playout steers (the render thread simulates
    // during a full-screen map or the loading screen and keeps the game's 10).
    if (g_catch_max_ticks < 10 && !g_cap_imm) {
        static DWORD tried = 0;
        if (GetTickCount() - tried > 5000) { // resolved where the code is now (map_catchup patches the same mov)
            tried = GetTickCount();
            g_cap_imm = resolve_cap();
        }
    }
    const int capped = g_elastic_update ? std::max(g_catch_max_ticks, g_elastic_ticks) : g_catch_max_ticks;
    const int cap = g_on && g_catch_max_ticks < 10 && g_cap_imm && GetCurrentThreadId() == g_update_tid ? capped : 10;
    if (ms != 16 || cap != 10) g_spin_wanted_at = GetTickCount();
    if (ms < 16) g_short_updates++;
    if (ms > 16) g_paced_updates++;
    set_spin(ms);
    set_cap(cap);
}

void decide_inner()
{
    g_on = g_mode == 2 || (g_mode == 1 && redundancy_active());
    LARGE_INTEGER q;
    QueryPerformanceCounter(&q);
    LONGLONG now = q.QuadPart;
    double dt = g_prev_qpc ? std::min(qpc_ms(g_prev_qpc, now), 250.0) : 0;
    g_prev_qpc = now;
    if (!g_win_start) g_win_start = now;

    if (g_ride) {
        apply_late(); // updates for ticks played on borrow: their events, without simulating them again
        if (U e = ring_head_entry()) {
            memcpy(g_entry_head, reinterpret_cast<const void*>(e), kEntryEvents);
            g_have_head = true;
        }
    }

    uint32_t n0 = *reinterpret_cast<uint32_t*>(g_game + g_off_queue);
    if (n0 <= kBacklogTicks) { // during a backlog the window and the estimates are being reset (below)
        update_jitter();
        update_target(now);
    }

    uint32_t n = *reinterpret_cast<uint32_t*>(g_game + g_off_queue);
    if (n > kBacklogTicks) {
        // The game's own catch-up: what arrived during it says nothing about the network's jitter. The estimates go too:
        // kept, they would set the pace until 60 new arrivals fit between two backlogs, which they may never do.
        std::lock_guard lock(g_arr_mu);
        g_arrivals.clear();
        g_arr_next = 0;
        g_jitter_ms = 0;
        g_period_ms = kGameTickMs;
    }
    // Riding (simulating ahead of the host's updates): the debt is negative depth, so the playback slows down to pay it,
    // unless the host makes up its stall (its late updates then come in a burst and pay it): the speed stays at 1x.
    const uint32_t debt = g_ride && g_ticks_valid && g_sim > g_real ? g_sim - g_real : 0;
    if (n > kBacklogTicks) g_last_backlog_qpc = now;
    if (!debt) {
        g_expect = 0;
        g_debt_low = 0;
    } else {
        if (!g_debt_low || debt < g_debt_low) {
            g_debt_low = debt;
            g_progress_qpc = now;
        }
        // Updates flow again but the debt doesn't shrink: the burst isn't coming (the host doesn't make this one up).
        const bool flowing = qpc_ms(g_last_real_qpc, now) < kSilentMs;
        if (g_expect && flowing && g_flow_since && qpc_ms(g_flow_since, now) > kNoProgressMs &&
            qpc_ms(g_progress_qpc, now) > kNoProgressMs) {
            g_expect = 0;
            g_expect_dropped++;
        }
    }
    const uint32_t own = debt > g_expect ? debt - g_expect : 0; // lead only slowing down pays
    double sample = debt ? g_target - double(own) : double(n);
    g_depth_s = g_depth_s < 0 ? sample : g_depth_s + 0.1 * (sample - g_depth_s);
    g_calls++;
    g_depth_sum += n;
    g_depth_min = std::min(g_depth_min, n);
    g_depth_max = std::max(g_depth_max, n);

    // For host pacing: ticks queued beyond the buffer this playout wants anyway (its target covers jitter).
    g_report_depth.store(int(std::clamp(double(n) - g_target, 0.0, double(1 << 20))), std::memory_order_relaxed);
    g_report_at.store(GetTickCount(), std::memory_order_relaxed);
    double tick_ms = std::clamp(g_period_ms, 8.0, 100.0);
    if (n == 0) {
        if (g_ride && g_on && ride_borrow(now, dt, tick_ms, debt)) {
            log_window(now);
            return;
        }
        // Nothing to play: a freeze if a tick was due.
        if (g_credit + dt / tick_ms >= 1) {
            g_starved++;
            g_starved_ms += dt;
            if (!g_freeze_start) g_freeze_start = now;
        }
        g_credit = 0;
        log_window(now);
        return; // the game resets its own clock here
    }
    if (g_freeze_start) {
        // A freeze just ended. A short one is a tick that came a little late: two of them close together raise the
        // floor a tick (a long one is the host stalling, which no buffer covers).
        if (qpc_ms(g_freeze_start, now) < kShortFreezeMs) {
            g_short_freezes++;
            int cap_floor = std::max(0, int(std::floor(g_max_ms / tick_ms)) - g_min_ticks);
            if (g_pending_short && qpc_ms(g_pending_short, now) < kFloorRaiseMs && g_floor < cap_floor) {
                g_floor++;
                g_floor_changed = now;
                g_pending_short = 0; // the next raise needs two new freezes
            } else {
                g_pending_short = now;
            }
            g_last_short = now;
        }
        g_freeze_start = 0;
    }
    if (n > kBacklogTicks) {
        g_vanilla++;
        if (g_on && g_catch_max_ticks < 10) g_capped_updates++;
        g_credit = 0;
        if (g_on && g_catch_spin_ms) g_want_spin = g_catch_spin_ms; // a tick every loop, and short loops (below)
        log_window(now);
        return; // big backlog: the game's own catch-up (its formula can't be steered exactly past 14), capped in decide()
    }
    double rate = std::clamp(1.0 + 0.06 * (g_depth_s - g_target), 0.8, 1.5);
    g_rate_min = std::min(g_rate_min, rate);
    g_rate_max = std::max(g_rate_max, rate);
    double stale = std::clamp((g_depth_s - g_target) / kStalePaceTicks, 0.0, 1.0);
    double pace_ms = tick_ms + (std::min(tick_ms, kGameTickMs) - tick_ms) * stale;
    // Credit past what this update may play (a slow frame here) is dropped, not played at once: the queue keeps those
    // ticks. Two ticks in one update only while the queue is kTwoAboveTicks over the target: see "two-tick lock" above.
    const bool elastic = g_elastic_update;
    const uint32_t two = double(n) >= g_target + kTwoAboveTicks ? uint32_t(g_max_per_update) : 1u;
    const uint32_t cap = elastic && double(n) >= g_target + kBehindTicks ? std::max(uint32_t(g_elastic_ticks), two) : two;
    g_credit = std::min(g_credit + dt / pace_ms * rate, double(cap) + 0.999);
    const bool behind = g_on && double(n) >= g_target + kBehindTicks && g_catch_spin_ms;
    if (behind) { // catching up: a tick every loop, and the loop's spin shorter (above)
        g_credit = std::max(g_credit, 1.0);
        g_want_spin = g_catch_spin_ms;
    }
    uint32_t k = std::min<uint32_t>(static_cast<uint32_t>(g_credit), std::min(n, cap));
    log_window(now);
    if (!g_on) return;
    uint32_t played = 0;
    int e = elapsed_for(k, n, &played);
    if (e < 0) return; // can't be expressed: leave this call to the game
    g_credit -= played;
    g_update_ticks.store(played, std::memory_order_relaxed);
    if (elastic && played >= 2) {
        g_elastic_updates++, g_elastic_ticks_played += played;
        if (g_period_ms > 1000.0 / 58.0) g_elastic_last_ms.store(GetTickCount64(), std::memory_order_relaxed);
    }
    // Slow host: this loop lasts until the next tick is due, so the next loop has one to play. +1 ms: the spin counts
    // whole milliseconds from a start read in whole milliseconds, so a loop can end up to 1 ms short of it. The credit
    // carries what a loop's length was off by, so the loops average the host's period exactly.
    const double per_tick = pace_ms / rate;
    if (g_pace_slow && !behind && pace_ms > kGameTickMs + 0.5) { // the host is slow (not: this client a little ahead)
        const double until_due = std::max(0.0, 1.0 - g_credit) * per_tick;
        g_want_spin = std::clamp(static_cast<int>(std::ceil(until_due)) + 1, 16, kMaxPaceSpinMs);
    }
    uint32_t now_ms = g_clock();
    *reinterpret_cast<float*>(g_game + g_off_step) = 16.0f;
    *reinterpret_cast<uint32_t*>(g_game + g_off_last_tick) = now_ms - static_cast<uint32_t>(e);
}

void __fastcall catchup_detour(U g, U p2, U p3, U p4, U p5)
{
    g_game = reinterpret_cast<uint8_t*>(g);
    tl_p2 = p2;
    tl_p3 = p3;
    tl_p4 = p4;
    if (g_ride) {
        LARGE_INTEGER q;
        QueryPerformanceCounter(&q);
        if (g_last_call_qpc && qpc_ms(g_last_call_qpc, q.QuadPart) > 2000) ride_reset("the game's catch-up paused for 2 s");
        g_last_call_qpc = q.QuadPart;
    }
    g_in_catchup = true;
    g_orig_catchup(g, p2, p3, p4, p5);
    g_in_catchup = false;
    if (g_ride) drop_unplayed();
    g_game = nullptr;
}

// Client apply of one queued update (the game's loop, or apply_late): which tick, and whether it was a borrowed one.
void __fastcall apply_detour(U g, U p2, U p4, U a4, U events, U p3)
{
    if (!g_in_catchup || !g_game || g != U(g_game) || (g_is_host_byte && *g_is_host_byte)) {
        g_orig_apply(g, p2, p4, a4, events, p3);
        return;
    }
    g_apply_a4 = a4 - g;
    const U entry = events - kEntryEvents;
    const uint32_t t = *reinterpret_cast<const uint32_t*>(entry + kEntryTick);
    const bool synthetic = is_synthetic(entry);
    tl_applying = true;
    tl_apply_tick = t;
    g_orig_apply(g, p2, p4, a4, events, p3);
    tl_applying = false;
    LARGE_INTEGER q;
    QueryPerformanceCounter(&q);
    note_applied(t, synthetic, q.QuadPart);
}

// Client message send: last call before the catch-up formula reads the clock.
void __fastcall client_send_detour(U a1, U a2, U a3, U a4)
{
    g_orig_send(a1, a2, a3, a4);
    if (g_in_catchup && g_game) decide();
}

// The update loop's spin and a loop-begin event to put it back (loop_spin.cpp).
void install_spin()
{
    const char* why = "";
    g_spin_imm = loop_spin_find(&spin_loop_begin, &why);
    if (!g_spin_imm) {
        g_catch_spin_ms = 0;
        g_pace_slow = false;
        swlog("playout: catch-up by shorter loops and slow-host pacing off (%s)", why);
    }
}

uint8_t* resolve_cap()
{
    static const uint8_t kBefore[] = {0x41, 0xF7, 0xF1, 0x41, 0x8B, 0xCE, 0x85, 0xC0, 0x0F, 0x45, 0xC8};
    static const uint8_t kBefore2[] = {0x41, 0xF7, 0xF0, 0x8B, 0xCF, 0x85, 0xC0, 0x0F, 0x45, 0xC8};
    static const uint8_t kAfter[] = {0x41, 0x3B, 0xCF, 0x44, 0x0F, 0x42, 0xF9};
    uint8_t* f = reinterpret_cast<uint8_t*>(game_live_if_mapped(kCatchUp));
    uint8_t* found = nullptr;
    int hits = 0;
    for (size_t i = 0; f && i + sizeof kBefore + 6 + sizeof kAfter <= 0x800; i++) {
        uint8_t* at = f + i;
        if (!memcmp(at, kBefore2, sizeof kBefore2)) at -= sizeof kBefore - sizeof kBefore2; // the site at the same place
        else if (memcmp(at, kBefore, sizeof kBefore)) continue;
        if (memcmp(at + sizeof kBefore + 6, kAfter, sizeof kAfter)) continue;
        uint8_t* site = at + sizeof kBefore;
        uint8_t* imm = nullptr;
        if (site[0] == 0x41 && site[1] == 0xBF) {
            imm = site + 2; // the game's own mov
        } else if (site[0] == 0xE9 && site[5] == 0x90) { // map_catchup's jump: its stub's update-thread mov
            int32_t rel;
            memcpy(&rel, site + 1, 4);
            uint8_t* stub = site + 5 + rel;
            imm = stub + 19;
        }
        if (cap_imm_valid(imm)) {
            found = imm;
            hits++;
        }
    }
    return hits == 1 ? found : nullptr;
}

bool resolve_target()
{
    const uint8_t* f = reinterpret_cast<const uint8_t*>(game_live_if_mapped(kCatchUp));
    if (!f) return false;
    int constant = 0, field = 0;
    uint32_t off = 0;
    for (size_t i = 0; i + 16 <= 0x800; i++) {
        const uint8_t* p = f + i;
        uint32_t count;
        memcpy(&count, p + 3, 4);
        if (p[0] != 0x44 || p[1] != 0x8B || count != g_off_queue) continue;
        if (p[2] == 0x9E && p[7] == 0x41 && p[8] == 0x83 && p[9] == 0xFB && p[10] == kGameTarget) {
            constant++;
        } else if (p[2] == 0x8E && p[7] == 0x8B && p[8] == 0x8E && p[13] == 0x44 && p[14] == 0x3B && p[15] == 0xC9) {
            memcpy(&off, p + 9, 4);
            field++;
        }
    }
    if (constant == 1 && !field) {
        g_off_target = 0;
        return true;
    }
    if (field == 1 && !constant && off && off == game_field("game", kTargetField)) {
        g_off_target = off;
        return true;
    }
    return false;
}

void install_cap()
{
    if (!g_catch_spin_ms || !resolve_cap()) {
        g_catch_max_ticks = 10;
        swlog("playout: the game's catch-up keeps its 10 ticks per update (%s)",
              g_catch_spin_ms ? "its cap isn't the code this was written for" : "no short loops to drain a backlog with");
    }
}

// Ride-through: every game function it calls, the queue's place in the game object, and the apply hook.
void install_ride(const wchar_t* ini)
{
    if (!GetPrivateProfileIntW(L"net", L"ride_through", 1, ini)) {
        swlog("ride-through: off in settings.ini");
        return;
    }
    // Game 1.15.28 plays every vehicle's motion from its own buffer, sampled a delay behind each tick with its own fade:
    // ticks played on borrow would run that clock ahead of the host's poses. The host's stalls are the game's again.
    if (game_build() >= kGameBuild_1_15_28) {
        swlog("ride-through: retired on this game build (the game buffers vehicle motion itself)");
        return;
    }
    // The host makes up at most catchup_max_ms (2000) of a stall: riding further would leave the client ahead for good.
    g_ride_max_ms = std::clamp(static_cast<int>(GetPrivateProfileIntW(L"net", L"ride_max_ms", 2000, ini)), 100, 10000);
    g_ride_alone_ms = std::clamp(static_cast<int>(GetPrivateProfileIntW(L"net", L"ride_alone_max_ms", 150, ini)), 0, 2000);
    g_off_tick_no = uint32_t(game_field("session", kTickNo));
    if (!g_off_tick_no) {
        swlog("ride-through: off (the tick number's place in the session isn't known on this build)");
        return;
    }
    const size_t count = game_field("game", kQueueCount);
    g_ring_off = count >= kRingCount ? count - kRingCount : 0;
    for (uintptr_t a : {kApply, kPop, kNew, kAlignedMalloc, kIsHostByte})
        if (!game_live_if_mapped(a)) {
            swlog("ride-through: off (game address %#llx isn't mapped on this build)", static_cast<unsigned long long>(a));
            return;
        }
    if (!g_ring_off) {
        swlog("ride-through: off (the update queue's place in the game object isn't known on this build)");
        return;
    }
    g_apply_top = game_ptr<Apply_t>(kApply);
    g_pop = game_ptr<Pop_t>(kPop);
    g_new = game_ptr<New_t>(kNew);
    g_amalloc = game_ptr<AlignedMalloc_t>(kAlignedMalloc);
    g_is_host_byte = game_ptr<const volatile uint8_t*>(kIsHostByte);
    if (!hook_game(kApply, reinterpret_cast<void*>(&apply_detour), reinterpret_cast<void**>(&g_orig_apply))) {
        swlog("ride-through: off (apply hook failed)");
        return;
    }
    g_ride = true;
    swlog("ride-through: on (a host gap is played on borrow: up to %d ms while the host makes up its stalls, %d ms otherwise)",
          g_ride_max_ms, g_ride_alone_ms);
}

bool install()
{
    const wchar_t* ini = settings_ini();
    int mode = static_cast<int>(GetPrivateProfileIntW(L"net", L"playout", 1, ini));
    if (mode < 0) return true;
    g_mode = std::min(mode, 2);
    g_off_last_tick = uint32_t(game_field("game", kLastTick));
    g_off_queue = uint32_t(game_field("game", kQueueCount));
    g_off_step = uint32_t(game_field("game", kServerStep));
    if (!g_off_last_tick || !g_off_queue || !g_off_step) {
        swlog("playout: off (the game object's update queue or catch-up clock isn't known on this build)");
        return false;
    }
    if (!resolve_target()) {
        game_code_missing("playout: the game's catch-up formula isn't the known one on this build");
        return false;
    }
    g_min_ticks = std::clamp(static_cast<int>(GetPrivateProfileIntW(L"net", L"playout_min_ticks", 1, ini)), 1, 8);
    int max_ms = static_cast<int>(GetPrivateProfileIntW(L"net", L"playout_max_ms", 50, ini));
    // 20 was the default from 1.6.1 to 1.11.12 and every settings.ini written then has it: a 1 tick cap that freezes
    // the world on every slightly late update. Read as the new default; any other value is the player's own choice.
    bool old_default = max_ms == 20;
    if (old_default) max_ms = 50;
    g_max_ms = std::clamp(max_ms, 16, 1000);
    g_max_per_update = std::clamp(static_cast<int>(GetPrivateProfileIntW(L"net", L"playout_max_per_update", 2, ini)), 1, 10);
    g_catch_spin_ms = static_cast<int>(GetPrivateProfileIntW(L"net", L"catchup_spin_ms", 13, ini));
    g_catch_spin_ms = g_catch_spin_ms <= 0 || g_catch_spin_ms >= 16 ? 0 : std::max(g_catch_spin_ms, 8);
    g_pace_slow = GetPrivateProfileIntW(L"net", L"pace_slow_host", 1, ini) != 0;
    if (g_catch_spin_ms || g_pace_slow) install_spin();
    g_catch_max_ticks = std::clamp(static_cast<int>(GetPrivateProfileIntW(L"net", L"catchup_max_ticks", 1, ini)), 1, 10);
    g_elastic_ticks = std::clamp(static_cast<int>(GetPrivateProfileIntW(L"net", L"elastic_ticks", 2, ini)), 1, 8);
    g_elastic_boost = GetPrivateProfileIntW(L"net", L"elastic_render_boost", 1, ini) != 0;
    g_elastic_fps = std::clamp(static_cast<int>(GetPrivateProfileIntW(L"net", L"elastic_fps_cap", 90, ini)), 0, 240);
    g_elastic_slack = GetPrivateProfileIntW(L"net", L"elastic_report_slack", 1, ini) != 0;
    QueryPerformanceFrequency(&g_el_freq);
    g_el_timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (!g_el_timer) g_el_timer = CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_ALL_ACCESS);
    if (g_elastic_ticks > 1 && g_elastic_boost) swml()->on_present(swml_self(), &elastic_on_present, nullptr);
    if (g_catch_max_ticks < 10) install_cap();
    QueryPerformanceFrequency(&g_freq);
    g_arrivals.reserve(kWindow);
    g_clock = game_ptr<Clock_t>(kClockMs);
    bool ok = hook_game(kCatchUp, reinterpret_cast<void*>(&catchup_detour), reinterpret_cast<void**>(&g_orig_catchup)) &&
              hook_game(kClientSend, reinterpret_cast<void*>(&client_send_detour), reinterpret_cast<void**>(&g_orig_send));
    if (ok) install_ride(ini);
    static const char* kModes[] = {"observe only", "on while redundant copies arrive", "always on"};
    swlog("playout: %s (min %d ticks, max %.0f ms, at most %d ticks per update%s; repeated short freezes raise the buffer a tick, one tick back after "
          "%.0f s without)",
          ok ? kModes[g_mode] : "FAILED", g_min_ticks, g_max_ms, g_max_per_update,
          old_default ? ", settings.ini's playout_max_ms=20 is the old default and is read as 50 (21 keeps 1 tick)" : "",
          kFloorHoldMs / 1000.0);
    return ok;
}

HookRegistrar reg{{"client playout buffer", /*needs_known_build=*/true, &install, HookSide::client}};

} // namespace

bool playout_wants_arrivals() { return g_clock != nullptr; }

bool playout_ride_ready() { return g_ride; }

bool playout_host_tick(uint32_t& tick)
{
    tick = g_host_tick_seen.load(std::memory_order_relaxed);
    return tick != 0;
}

bool playout_ride_ticks(uint32_t& newest_real, uint32_t& last_simulated)
{
    if (!g_ride || !g_ticks_valid) return false;
    newest_real = g_real;
    last_simulated = g_sim;
    return true;
}

bool playout_applying_tick(uint32_t& tick)
{
    if (!tl_applying) return false;
    tick = tl_apply_tick;
    return true;
}

bool playout_client_depth(int& depth)
{
    DWORD at = g_report_at.load(std::memory_order_relaxed);
    if (!at || GetTickCount() - at > 1000) return false;
    depth = g_report_depth.load(std::memory_order_relaxed);
    return depth >= 0;
}

int playout_elastic_slack()
{
    return g_elastic_slack && elastic_now() ? int(kBehindTicks) * (g_elastic_ticks - 1) : 0;
}

// For mp_watch.cpp: host updates handed to the game since the last call, and the longest gap between two (Steam's
// receive times, so the network's own gaps, not this PC's).
uint64_t g_take_n = 0;
int64_t g_take_last = 0, g_take_gap = 0;
void playout_take_arrivals(uint64_t& n, double& longest_gap_ms)
{
    std::lock_guard lock(g_arr_mu);
    n = g_take_n;
    longest_gap_ms = g_take_gap / 1000.0;
    g_take_n = 0;
    g_take_gap = 0;
}

void playout_on_arrival(int64_t usec)
{
    std::lock_guard lock(g_arr_mu);
    g_take_n++;
    if (g_take_last && usec > g_take_last) g_take_gap = std::max(g_take_gap, usec - g_take_last);
    g_take_last = usec;
    if (g_arrivals.size() < kWindow) {
        g_arrivals.push_back(usec);
    } else {
        g_arrivals[g_arr_next] = usec;
        g_arr_next = (g_arr_next + 1) % kWindow;
    }
    g_arr_total++;
}

// Physics Fixes (catchup_skip.cpp, elastic client): how many host ticks the update now running plays, when playout
// steers it (0 when the game's own catch-up decides). Read on the update thread inside that update.
extern "C" __declspec(dllexport) uint32_t __cdecl swml_playout_update_ticks_v1()
{
    return g_update_ticks.load(std::memory_order_relaxed);
}
