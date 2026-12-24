// The world's pace while the full-screen map or an editor is in front: catch up instead of falling further behind.
//
// The game normally runs its world on its own thread. With the full-screen map open, or another screen such as the
// vehicle editor in front of the world, it runs the world on the main thread instead, one call per drawn frame. (The
// full-screen map keeps its own thread when Physics Fixes runs; then nothing here acts on it.)
//
// A client must play every tick its host sends. When drawing and the world take turns on one thread, a client that only
// just keeps up in normal play falls behind as soon as the map opens, and often only a rejoin ended that. This calls the
// game's own update again in the same frame while more than 14 ticks are queued, until map_catchup_ms of the frame is
// spent, so the cost of drawing is shared by more ticks. It is the same function on the same thread as the game's call.
// The budget counts from the start of the game's own call, and an extra call runs only if the last call's time still
// fits in what is left, so a slow PC doesn't get even longer frames. Clients only (a host never queues ticks).
//
// Settings (settings.ini, [net]): map_catchup_ms (0 = off). Logs "map open:" when the map opens and closes on a
// client, and "map catch-up 10s:" while it is catching up.
// Editors and other screens in front use editor_catchup_ticks (1 by default, 0 = the game's behaviour) instead: no
// extra calls, and a limit on how many ticks one call may play, the first included, since a time budget can't cut a
// call short. Host ticks stay queued, in order; normal catch-up resumes when the screen closes.

#include "game.h"
#include "hooks.h"
#include "log.h"
#include "resolve.h"
#include "editor_background.h"
#include "editor_budget.h"
#include "host_map_scheduler.h"
#include "host_map_bridge.h"

double host_map_pacing_period_ms();
int host_other_players(); // host_watch.cpp: -1 unknown, 0 nobody else playing

#include <windows.h>
#include <intrin.h>
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>

#pragma intrinsic(_ReturnAddress)

namespace {

constexpr uintptr_t kTick = 0x1408483e0;                       // (game state, ?, ?, ?): one update loop iteration
constexpr uintptr_t kMainLoop = 0x140848ae0; // the per-frame update on the main thread
constexpr uintptr_t kIsHost = 0x140ceb6ff;                     // byte: 1 host / single player, 0 client
constexpr uintptr_t kCatchUp = 0x1408686c0;
constexpr uint32_t kQueueCount = 0xce300;
constexpr uint32_t kFrontState = 0x350, kSimulation = 0xce190;
// On the running build: game_field() at install (the part is off when one isn't known). They start at the original
// build's offsets for the tests, which never install.
uint32_t g_off_queue = kQueueCount, g_off_front = kFrontState, g_off_sim = kSimulation;
constexpr uint32_t kBehind = 14; // above this the game's own catch-up formula runs its full 10 ticks per call

using U = uint64_t;
using Tick_t = void(__fastcall*)(U, U, U, U);
Tick_t g_orig = nullptr;
uintptr_t g_main_lo = 0, g_main_hi = 0;
const volatile uint8_t* g_is_host = nullptr;
int g_budget_ms = 100;
int g_editor_ticks = 1;
int g_editor_replay_ms = 0;
editor_replay::Budget g_editor_budget; // native main thread only
uintptr_t g_editor_budget_game = 0;
uint64_t g_editor_budget_epoch = 0;
DWORD g_editor_budget_last_end = 0;
uint64_t g_editor_coop_ticks = 0, g_editor_coop_overruns = 0;
LONGLONG g_editor_last_frame = 0;           // QPC at the previous editor frame's choose (0 = none since a reset)
uint64_t g_editor_rt_frames = 0;            // frames whose cap included more than one tick of real time
double g_editor_frame_ms_sum = 0;           // for the 10 s line's average frame time
uint64_t g_editor_frame_ms_n = 0;
int g_host_map_budget_ms = host_map::default_budget_ms;
int g_host_map_min_fps = host_map::default_min_fps;
bool g_host_map_editor = true; // [net] host_editor_batch: the workbench (any screen in front of the world) too
bool g_host_map_ready = false;
thread_local host_map::Scheduler g_host_map_schedule;
thread_local U g_host_map_game = 0;
thread_local uintptr_t g_host_map_front = 0;
thread_local uint32_t g_host_map_step = 16;
std::atomic<uint64_t> g_host_map_epoch{1};
thread_local uint64_t g_host_map_epoch_seen = 0;
LARGE_INTEGER g_freq{};

// Editor apply-only. While an editor is in front of a client's world, the game runs a full world step in every editor
// frame, which costs the workbench its frame rate. The world isn't drawn then, and a client's world follows its host's
// updates, so further ticks of the same frame are applied without simulating them. The first tick of each editor frame
// is always simulated: the editor shares the world, and what it changes is only finished by a world step. Full
// simulation resumes when the editor closes.
// [net] editor_apply_only (1 default = that, 0 = simulate every tick in the editor).
constexpr uintptr_t kSimulate = 0x14073f890;
using Simulate_t = void(__fastcall*)(U, U, U, U, U, U, U, U, U, U, U, U);
Simulate_t g_orig_simulate = nullptr;
bool g_editor_apply_only = false;
thread_local bool tl_editor_frame = false;     // inside an editor frame's world call on this thread
thread_local bool tl_editor_simulated = false; // this editor frame's world call has simulated once already
std::atomic<uint64_t> g_editor_skipped{0};
uint64_t g_editor_skipped_logged = 0;
DWORD g_editor_skip_since = 0;

void __fastcall simulate_detour(U a1, U a2, U a3, U a4, U a5, U a6, U a7, U a8, U a9, U a10, U a11, U a12)
{
    if (tl_editor_frame && g_editor_apply_only && g_is_host && !*g_is_host) {
        if (tl_editor_simulated) {
            g_editor_skipped.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        tl_editor_simulated = true; // the frame's first tick: simulated, so the shared world is finished
    }
    g_orig_simulate(a1, a2, a3, a4, a5, a6, a7, a8, a9, a10, a11, a12);
}

// The game's limit of ten ticks per call is one instruction. Only that instruction is redirected, to a small stub that
// gives the editor's limit to one thread and ten to every other; it changes no other register, flag or game data. The
// stub's page is executable and read-only; the thread id and limit it reads are on a separate writable page.
volatile LONG* g_editor_tid = nullptr;
volatile LONG* g_editor_limit = nullptr;

uint8_t* cap_site(uint8_t* fn, size_t size)
{
    constexpr uint8_t pattern[] = {0x41, 0xbf, 10, 0, 0, 0, 0x41, 0x3b, 0xcf, 0x44, 0x0f, 0x42, 0xf9};
    uint8_t* found = nullptr;
    for (size_t i = 0; i + sizeof(pattern) <= size; ++i) {
        if (memcmp(fn + i, pattern, sizeof(pattern))) continue;
        if (found) return nullptr;
        found = fn + i;
    }
    return found;
}

bool install_editor_limit(uint8_t* fn, size_t size, int ticks)
{
    if (!fn || ticks < 1 || ticks > 10) return false;
    uint8_t* site = cap_site(fn, size);
    if (!site) return false;
    SYSTEM_INFO si{};
    GetSystemInfo(&si);
    const uintptr_t target = reinterpret_cast<uintptr_t>(site);
    const size_t page = si.dwPageSize;
    uint8_t* mem = nullptr;
    for (uintptr_t d = si.dwAllocationGranularity; d < 0x70000000 && !mem; d += si.dwAllocationGranularity) {
        for (uintptr_t a : {target - d, target + d}) {
            a &= ~(uintptr_t(si.dwAllocationGranularity) - 1);
            mem = static_cast<uint8_t*>(VirtualAlloc(reinterpret_cast<void*>(a), 2 * page,
                                                    MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
            if (mem) break;
        }
    }
    if (!mem) return false;
    uint8_t code[] = {
        0x9c,                                                 // pushfq
        0x65, 0x44, 0x8b, 0x3c, 0x25, 0x48, 0, 0, 0,
        0x44, 0x3b, 0x3d, 0, 0, 0, 0,
        0x41, 0xbf, 10, 0, 0, 0,
        0x75, 0x07,                                           // jne restore_flags
        0x44, 0x8b, 0x3d, 0, 0, 0, 0,
        0x9d,                                                 // popfq
        0xe9, 0, 0, 0, 0};                                    // jmp site+6
    int32_t tid_rel = static_cast<int32_t>(page - 17);
    int32_t limit_rel = static_cast<int32_t>(page + sizeof(LONG) - 32);
    int32_t back = static_cast<int32_t>(reinterpret_cast<intptr_t>(site + 6) -
                                        reinterpret_cast<intptr_t>(mem + sizeof(code)));
    memcpy(code + 13, &tid_rel, 4);
    memcpy(code + 28, &limit_rel, 4);
    memcpy(code + 34, &back, 4);
    memcpy(mem, code, sizeof(code));
    auto* tid = reinterpret_cast<volatile LONG*>(mem + page);
    *tid = 0;
    auto* limit = tid + 1;
    *limit = ticks;
    DWORD old = 0;
    if (!VirtualProtect(mem, page, PAGE_EXECUTE_READ, &old)) {
        VirtualFree(mem, 0, MEM_RELEASE);
        return false;
    }
    uint8_t jump[] = {0xe9, 0, 0, 0, 0, 0x90};
    int32_t rel = static_cast<int32_t>(reinterpret_cast<intptr_t>(mem) - reinterpret_cast<intptr_t>(site + 5));
    memcpy(jump + 1, &rel, 4);
    if (!VirtualProtect(site, sizeof(jump), PAGE_EXECUTE_READWRITE, &old)) {
        VirtualFree(mem, 0, MEM_RELEASE);
        return false;
    }
    memcpy(site, jump, sizeof(jump)); // installation, before game execution starts
    DWORD ignored;
    VirtualProtect(site, sizeof(jump), old, &ignored);
    FlushInstructionCache(GetCurrentProcess(), mem, sizeof(code));
    FlushInstructionCache(GetCurrentProcess(), site, sizeof(jump));
    g_editor_tid = tid;
    g_editor_limit = limit;
    return true;
}

bool editor_front(U game)
{
    auto front = *reinterpret_cast<const uintptr_t*>(game + g_off_front);
    auto sim = *reinterpret_cast<const uintptr_t*>(game + g_off_sim);
    return front && sim && front != sim;
}

bool simulation_front(U game)
{
    auto front = *reinterpret_cast<const uintptr_t*>(game + g_off_front);
    return front && front == *reinterpret_cast<const uintptr_t*>(game + g_off_sim);
}

std::atomic<bool> g_inline{false}; // written by the main thread, cleared by the update thread when it takes over
// Main thread only.
DWORD g_inline_since = 0, g_win_start = 0;
uint32_t g_backlog_at_open = 0;
uint64_t g_frames = 0, g_extra = 0, g_catchup_frames = 0;
uint64_t g_editor_frames = 0;
uint32_t g_win_max = 0;

double ms_since(LONGLONG t0)
{
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    return double(now.QuadPart - t0) * 1000.0 / double(g_freq.QuadPart);
}

uint32_t queued(U game) { return *reinterpret_cast<const uint32_t*>(game + g_off_queue); }

void note_inline(U game, DWORD now)
{
    if (!g_inline.load(std::memory_order_relaxed)) {
        g_inline.store(true, std::memory_order_relaxed);
        g_inline_since = g_win_start = now;
        g_backlog_at_open = queued(game);
        g_frames = g_extra = g_catchup_frames = 0;
        g_editor_frames = 0;
        g_editor_coop_ticks = g_editor_coop_overruns = 0;
        g_editor_rt_frames = g_editor_frame_ms_n = 0;
        g_editor_frame_ms_sum = 0;
        g_win_max = 0;
        swlog("map open: the game simulates on the render thread now (full-screen map, or a screen such as the editor; backlog %u ticks)", g_backlog_at_open);
    }
}

void __fastcall tick_detour(U game, U a2, U a3, U a4)
{
    uintptr_t ret = reinterpret_cast<uintptr_t>(_ReturnAddress());
    bool client = !*g_is_host;
    bool main = ret >= g_main_lo && ret < g_main_hi;
    if (!main) g_host_map_epoch.fetch_add(1, std::memory_order_relaxed);
    // Native main-loop ownership has already stopped/joined the update worker.
    // All ticks finish before returning to map drawing; never move them onto a
    // concurrent worker. A host's workbench (any screen in front of the world: the game runs the world the same way,
    // one call per frame before the screen's update) batches like the map: with one tick per
    // workbench frame the host's world, and every player's, ran at the workbench's frame rate. Only while other
    // players are in the session (host_watch: their messages arrive), as is the frame-rate floor below: playing alone
    // (the host flag is set in single player too) nobody waits for the world, so the workbench keeps the game's own
    // one tick per frame and the map the fixed budget. Client editors keep their own policy below.
    const uintptr_t host_front = client || !main ? 0 : *reinterpret_cast<const uintptr_t*>(game + g_off_front);
    const bool players = host_front && host_other_players() != 0;
    // The workbench only: the vehicle editor is the screen the paths above are meant for. Any other
    // screen in front of the world (the wardrobe, a loading screen) keeps the game's one tick a frame.
    const bool workbench = g_host_map_editor && players && editor_front(game) &&
                           native_object_is_a(reinterpret_cast<const void*>(host_front), "c_game_state_vehicle_editor");
    if (host_front && g_host_map_ready && (simulation_front(game) || workbench)) {
        const auto simulation = *reinterpret_cast<const uintptr_t*>(game + g_off_sim);
        const bool map = host_front == simulation;
        const auto epoch = g_host_map_epoch.load(std::memory_order_relaxed);
        bool entering = g_host_map_game != game || g_host_map_epoch_seen != epoch || g_host_map_front != host_front;
        if (entering) {
            g_host_map_schedule.reset(); g_host_map_game = game; g_host_map_front = host_front;
            g_host_map_epoch_seen = epoch; g_host_map_step = 16;
        }
        LARGE_INTEGER start; QueryPerformanceCounter(&start);
        const double now = double(start.QuadPart) * 1000.0 / double(g_freq.QuadPart);
        g_host_map_schedule.frame(now, std::max(double(g_host_map_step), host_map_pacing_period_ms()));
        const double budget = g_host_map_schedule.budget(g_host_map_budget_ms, players ? g_host_map_min_fps : 0);
        double last_ms = 0;
        int ticks = 0;
        for (int i = 0; i < host_map::Scheduler::max_ticks; ++i) {
            if (i && (!g_host_map_schedule.due() || ms_since(start.QuadPart) + last_ms > budget)) break;
            host_map::Call call{uintptr_t(game), g_host_map_schedule.due()};
            auto* previous = host_map::active;
            host_map::active = &call;
            LARGE_INTEGER before; QueryPerformanceCounter(&before);
            __try { g_orig(game, a2, a3, a4); }
            __finally { host_map::active = previous; }
            last_ms = ms_since(before.QuadPart);
            if (!call.reached) break; // a transition bypassed the host branch
            g_host_map_step = call.step;
            if (call.allow) { g_host_map_schedule.consumed(); ++ticks; }
            if (!*g_is_host || host_front != *reinterpret_cast<const uintptr_t*>(game + g_off_front) ||
                simulation != *reinterpret_cast<const uintptr_t*>(game + g_off_sim)) {
                g_host_map_schedule.reset(); g_host_map_game = 0; g_host_map_front = 0;
                break; // a tick requested a role/world/foreground transition
            }
        }
        const double frame_sim_ms = ms_since(start.QuadPart);
        if (g_host_map_game) g_host_map_schedule.simulated(frame_sim_ms);
        static thread_local double log_at = 0;
        static thread_local uint64_t frames = 0, total_ticks = 0;
        static thread_local double worst_ms = 0, budget_sum = 0;
        if (entering) { log_at = now; frames = total_ticks = 0; worst_ms = budget_sum = 0; }
        ++frames; total_ticks += ticks; budget_sum += budget;
        worst_ms = std::max(worst_ms, frame_sim_ms);
        if (!log_at) log_at = now;
        if (now - log_at >= 10000) {
            const double tps = total_ticks * 1000.0 / (now - log_at);
            swlog("host map 10s (%s, %s): %.1f frames/s, %.1f ticks/s (the world at %.0f %% of its pace), the screen "
                  "%.1f ms a frame, simulation budget %.0f ms a frame (avg; base %d ms, keeps %d frames/s with players), "
                  "worst frame simulation %.1f ms, batch cap %d",
                map ? "map" : "workbench / screen", players ? "players connected" : "playing alone",
                frames * 1000.0 / (now - log_at), tps,
                100.0 * tps * std::max(double(g_host_map_step), host_map_pacing_period_ms()) / 1000.0,
                g_host_map_schedule.screen_ms(), budget_sum / double(frames), g_host_map_budget_ms, g_host_map_min_fps,
                worst_ms, host_map::Scheduler::max_ticks);
            log_at = now; frames = total_ticks = 0; worst_ms = budget_sum = 0;
        }
        return;
    }
    g_host_map_schedule.reset(); g_host_map_game = 0; g_host_map_front = 0;
    if (client && main && editor_background_frame(game, a2, a3)) {
        g_inline.store(false, std::memory_order_relaxed); // world replay belongs to the worker, so pacing can report
        return;
    }
    bool editor = client && main && editor_front(game);
    bool cooperative = editor && g_editor_replay_ms > 0 && g_editor_tid && g_editor_limit;
    uint32_t editor_before = 0;
    int editor_cap = g_editor_ticks;
    if (main && !editor) { g_editor_budget.reset(); g_editor_budget_game = 0; g_editor_budget_last_end = 0; }
    if (cooperative) {
        const auto epoch = g_host_map_epoch.load(std::memory_order_relaxed);
        const DWORD idle_ms = GetTickCount() - g_editor_budget_last_end;
        if (g_editor_budget_game != game || g_editor_budget_epoch != epoch ||
            (g_editor_budget_last_end && idle_ms > 250)) {
            g_editor_budget.reset(); g_editor_budget_game = game; g_editor_budget_epoch = epoch;
            g_editor_last_frame = 0;
        }
        LARGE_INTEGER frame_now; QueryPerformanceCounter(&frame_now);
        const double frame_ms = g_editor_last_frame
            ? double(frame_now.QuadPart - g_editor_last_frame) * 1000.0 / double(g_freq.QuadPart) : 0.0;
        g_editor_last_frame = frame_now.QuadPart;
        editor_before = queued(game);
        editor_cap = g_editor_budget.choose(*reinterpret_cast<const uintptr_t*>(game + g_off_front),
                                            editor_before, g_editor_replay_ms, frame_ms);
        if (frame_ms > 0) g_editor_frame_ms_sum += frame_ms, g_editor_frame_ms_n++;
        if (g_editor_budget.owed() > 1) g_editor_rt_frames++;
    }
    if (editor && g_editor_limit) InterlockedExchange(g_editor_limit, editor_cap);
    // Set this BEFORE the first call: previously even map_catchup_ms=0 couldn't stop its ten-tick batch.
    if (editor && g_editor_tid) InterlockedExchange(g_editor_tid, static_cast<LONG>(GetCurrentThreadId()));
    LARGE_INTEGER t0;
    QueryPerformanceCounter(&t0);
    if (editor && g_editor_apply_only) {
        if (!g_editor_skip_since) g_editor_skip_since = GetTickCount();
        tl_editor_frame = true;
        tl_editor_simulated = false;
    } else if (!editor && g_editor_skip_since) { // the first world call after the editor (either thread)
        const uint64_t skipped = g_editor_skipped.load(std::memory_order_relaxed);
        swlog("editor apply-only: %llu further host ticks applied without simulating while the editor was open (%.1f s; "
              "each frame's first tick was simulated); the world simulates every tick again", static_cast<unsigned long long>(skipped - g_editor_skipped_logged),
              (GetTickCount() - g_editor_skip_since) / 1000.0);
        g_editor_skipped_logged = skipped;
        g_editor_skip_since = 0;
    }
    __try { g_orig(game, a2, a3, a4); }
    __finally {
        tl_editor_frame = false;
        if (editor && g_editor_tid) InterlockedExchange(g_editor_tid, 0);
        if (editor && g_editor_limit) InterlockedExchange(g_editor_limit, g_editor_ticks);
        if (AbnormalTermination() && cooperative) { g_editor_budget.reset(); g_editor_budget_game = 0; g_editor_budget_last_end = 0; }
    }
    if (client && !main) editor_background_world_tick(game);
    if (!client) return;
    if (!main) { // the update thread's call: the map is closed
        if (g_inline.exchange(false, std::memory_order_relaxed))
            swlog("map open: map / screen closed after %.0f s, the update thread simulates again (backlog %u ticks, %u when it opened)",
                  (GetTickCount() - g_inline_since) / 1000.0, queued(game), g_backlog_at_open);
        return;
    }
    DWORD now = GetTickCount();
    note_inline(game, now);
    g_frames++;
    if (editor) g_editor_frames++;
    double last_ms = ms_since(t0.QuadPart); // the game's own call
    if (cooperative) {
        const uint32_t remaining = queued(game);
        g_editor_budget.observed(last_ms, editor_before, remaining, editor_cap, g_editor_replay_ms);
        g_editor_budget_last_end = GetTickCount();
        g_editor_coop_ticks += editor_before > remaining ? editor_before - remaining : 0;
        g_editor_coop_overruns += g_editor_budget.overran();
    }
    if (!editor && g_budget_ms > 0 && queued(game) > kBehind && last_ms < g_budget_ms) {
        g_catchup_frames++;
        while (queued(game) > kBehind && ms_since(t0.QuadPart) + last_ms <= g_budget_ms) {
            uint32_t before = queued(game);
            double c0 = ms_since(t0.QuadPart);
            g_orig(game, a2, a3, a4);
            last_ms = ms_since(t0.QuadPart) - c0;
            g_extra++;
            // No progress (a state in which the game doesn't play queued ticks, e.g. still connecting): don't spin.
            if (queued(game) >= before) break;
        }
    }
    g_win_max = std::max(g_win_max, queued(game));
    if (now - g_win_start >= 10000) {
        if (g_editor_frames && g_editor_replay_ms)
            swlog("editor replay 10s: %llu frames (%.1f ms avg), %llu host ticks replayed (%.1f/s, host makes 62.5), backlog %u (max %u); "
                  "%llu frames admitted real-time ticks (tick cost %.1f ms, over 16 = one tick per frame); drain budget %d ms, "
                  "max %d ticks/call, %llu overruns, fixed cost per call %.1f ms",
                  static_cast<unsigned long long>(g_editor_frames),
                  g_editor_frame_ms_n ? g_editor_frame_ms_sum / double(g_editor_frame_ms_n) : 0.0,
                  static_cast<unsigned long long>(g_editor_coop_ticks), g_editor_coop_ticks * 1000.0 / (now - g_win_start),
                  queued(game), g_win_max, static_cast<unsigned long long>(g_editor_rt_frames), g_editor_budget.tick_ms(),
                  g_editor_replay_ms, editor_replay::Budget::max_ticks,
                  static_cast<unsigned long long>(g_editor_coop_overruns), g_editor_budget.fixed_ms());
        else if (g_editor_frames)
            swlog("editor catch-up 10s: %llu frames (%.1f fps), %llu limited to at most %d host ticks, no extra calls; backlog now %u (max %u)",
                  static_cast<unsigned long long>(g_frames), g_frames * 1000.0 / (now - g_win_start),
                  static_cast<unsigned long long>(g_editor_frames), g_editor_ticks, queued(game), g_win_max);
        if (g_catchup_frames)
            swlog("map catch-up 10s: %llu frames (%.1f fps), %llu catching up with %llu extra update calls, backlog now %u (max %u)",
                  static_cast<unsigned long long>(g_frames), g_frames * 1000.0 / (now - g_win_start),
                  static_cast<unsigned long long>(g_catchup_frames), static_cast<unsigned long long>(g_extra), queued(game), g_win_max);
        g_win_start = now;
        g_frames = g_extra = g_catchup_frames = 0;
        g_editor_frames = 0;
        g_editor_coop_ticks = g_editor_coop_overruns = 0;
        g_editor_rt_frames = g_editor_frame_ms_n = 0;
        g_editor_frame_ms_sum = 0;
        g_win_max = 0;
    }
}

bool install()
{
    g_budget_ms = std::clamp(int(GetPrivateProfileIntW(L"net", L"map_catchup_ms", 100, settings_ini())), 0, 1000);
    g_editor_ticks = std::clamp(int(GetPrivateProfileIntW(L"net", L"editor_catchup_ticks", 1, settings_ini())), 0, 10);
    // Cooperative replay has its own switch since 1.11.9. It used to be editor_background=2, the value that meant
    // the concurrent background worker up to 1.11.7 (and that 1.11.7 shipped as its default): an override of 2 kept
    // from then must not quietly start a different, unreleased mode. editor_replay_ms=0 (the default) = off.
    // 1.11.11: on by default (16): it now keeps real time too, which the fixed one-tick cap couldn't (see editor_budget.h).
    g_editor_replay_ms = std::clamp(int(GetPrivateProfileIntW(L"net", L"editor_replay_ms", 16, settings_ini())), 0, 50);
    if (g_editor_replay_ms) g_editor_ticks = 1; // first call / fallback is always one native tick
    g_host_map_budget_ms = std::clamp(int(GetPrivateProfileIntW(L"net", L"host_map_budget_ms", host_map::default_budget_ms, settings_ini())), 0, 50);
    g_host_map_min_fps = std::clamp(int(GetPrivateProfileIntW(L"net", L"host_map_min_fps", host_map::default_min_fps, settings_ini())), 0, 60);
    g_host_map_editor = GetPrivateProfileIntW(L"net", L"host_editor_batch", 1, settings_ini()) != 0;
    // The one switch for all of it (launcher: "Host map and workbench keep the world's pace"): 0 = the game's own one
    // tick per map / workbench frame, as host_map_budget_ms=0.
    const bool host_pace = GetPrivateProfileIntW(L"net", L"host_map_workbench_pace", 1, settings_ini()) != 0;
    if (!host_pace) g_host_map_budget_ms = 0;
    // Game object fields: looked up for the running game version.
    g_off_queue = uint32_t(game_field("game", kQueueCount));
    g_off_front = uint32_t(game_field("game", kFrontState));
    g_off_sim = uint32_t(game_field("game", kSimulation));
    if (!g_off_queue || !g_off_front || !g_off_sim) {
        swlog("map catch-up: off (the game object's update queue or screens aren't known on this build)");
        return false;
    }
    QueryPerformanceFrequency(&g_freq);
    g_main_lo = reinterpret_cast<uintptr_t>(game_ptr<void*>(kMainLoop));
    // The loop's end from the game's unwind data (its length changes with updates), not a per-build constant.
    uintptr_t main_begin = 0;
    if (!g_main_lo || !native_function_bounds(g_main_lo, &main_begin, &g_main_hi) || main_begin != g_main_lo) return false;
    g_is_host = game_ptr<const volatile uint8_t*>(kIsHost);
    if (!g_is_host) return false;
    bool limited = !g_editor_ticks;
    bool ok = hook_game(kTick, reinterpret_cast<void*>(&tick_detour), reinterpret_cast<void**>(&g_orig));
    if (ok && !host_pace)
        swlog("host map: off (host_map_workbench_pace=0: the host's map and workbench run the game's one tick a frame)");
    if (ok && g_host_map_budget_ms) {
        constexpr uint32_t kHostClock = 0xce488; // the host's previous tick time (game_field key)
        static_assert(kHostClock == host_map::original_clock);
        const uint32_t clock = uint32_t(game_field("game", kHostClock));
        g_host_map_ready = clock && host_map::install(game_ptr<uint8_t*>(kTick), 1776, clock);
        swlog("host map: %s; full-screen map%s, while other players are in the game: the world keeps its pace while the "
              "screen keeps %d frames/s (at least %d ms of simulation a frame; alone: that, and the workbench as the game "
              "runs it), at most %d ticks/frame", g_host_map_ready ? "on" : "FAILED native contract",
              g_host_map_editor ? " and workbench" : "", g_host_map_min_fps, g_host_map_budget_ms,
              host_map::Scheduler::max_ticks);
    }
    if (ok && g_editor_ticks) {
        limited = install_editor_limit(game_ptr<uint8_t*>(kCatchUp), 1728, g_editor_ticks);
        swlog("editor catch-up: %s (client foreground screen: at most %d host ticks/frame, no extra calls; world updates retained)",
              limited ? "on" : "FAILED, native cap pattern / allocation unavailable", g_editor_ticks);
    }
    if (g_editor_replay_ms) {
        if (!ok || !limited) { g_editor_replay_ms = 0; swlog("editor replay: native cap unavailable; cooperative mode off"); }
        else swlog("editor replay: adaptive cap on; real-time ticks while a tick costs under 16 ms, plus up to %d ms to drain a backlog, max %d ticks per native call; main thread only, one editor callback, no background worker", g_editor_replay_ms, editor_replay::Budget::max_ticks);
    }
    if (ok && GetPrivateProfileIntW(L"net", L"editor_apply_only", 1, settings_ini())) {
        g_editor_apply_only = game_live_wrap(kSimulate) &&
                              hook_game_wrap(kSimulate, reinterpret_cast<void*>(&simulate_detour), reinterpret_cast<void**>(&g_orig_simulate));
        swlog("editor apply-only: %s", g_editor_apply_only ? "on (client editor in front: each frame's first host tick simulated, further catch-up ticks applied only)"
                                                           : "FAILED (the world's simulate isn't mapped); editors simulate as before");
    }
    swlog("map catch-up: %s", !ok ? "FAILED" : g_budget_ms ? "on (client, map open and behind: up to the frame budget)" : "off, map open/close logged only");
    if (ok && g_budget_ms) swlog("map catch-up: frame budget %d ms", g_budget_ms);
    return ok && limited && (!g_host_map_budget_ms || g_host_map_ready);
}

HookRegistrar reg{{"map open catch-up", /*needs_known_build=*/true, &install, HookSide::client}};

} // namespace

bool map_inline_active() { return g_inline.load(std::memory_order_relaxed); }

