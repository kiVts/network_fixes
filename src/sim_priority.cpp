
#include "hooks.h"
#include "log.h"
#include "net_shared.h"
#include "sdk.h"
#include "sim_priority.h"

#include <windows.h>
#include <algorithm>
#include <cstdint>

namespace {

int g_mode = 0;
int g_fps_cap = 40;
bool g_boost = true;
bool g_boosted = false; // render thread: raised now
int g_prio_before = THREAD_PRIORITY_NORMAL;
uint64_t g_period_ms = 90000;
sim_priority::Decider g_decider; // render thread
uint64_t g_rate_at = 0;          // render thread: host tick rate over ~2 s windows
uint32_t g_rate_tick = 0;
double g_host_rate = -1.0;
HANDLE g_timer = nullptr;
LARGE_INTEGER g_freq{};
int64_t g_last_us = 0;
// 5 s window (render thread)
uint64_t g_win_at = 0, g_frames = 0, g_behind_frames = 0, g_capped = 0, g_slept_us = 0;

int64_t now_us()
{
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return int64_t(double(c.QuadPart) * 1e6 / double(g_freq.QuadPart));
}

void sleep_us(int64_t us)
{
    if (us <= 0) return;
    if (g_timer) {
        LARGE_INTEGER due;
        due.QuadPart = -us * 10; // 100 ns units, relative
        if (SetWaitableTimer(g_timer, &due, 0, nullptr, nullptr, FALSE)) {
            WaitForSingleObject(g_timer, DWORD(us / 1000 + 50));
            return;
        }
    }
    Sleep(DWORD((us + 999) / 1000));
}

void on_present(void*, void*)
{
    const uint64_t now = GetTickCount64();
    int depth = 0;
    const bool have = playout_client_depth(depth);
    uint32_t ht = 0;
    if (mp_client_host_newest(ht) || playout_host_tick(ht)) {
        if (!g_rate_at || ht < g_rate_tick) {
            g_rate_at = now, g_rate_tick = ht;
        } else if (now - g_rate_at >= 2000) {
            g_host_rate = double(ht - g_rate_tick) * 1000.0 / double(now - g_rate_at);
            g_rate_at = now, g_rate_tick = ht;
        }
    } else {
        g_host_rate = -1.0, g_rate_at = 0;
    }
    const bool behind = g_decider.update(now, have, depth, map_inline_active(), g_host_rate);
    const bool phase = g_mode == 1 || (now / g_period_ms) % 2 == 0;
    g_frames++;
    if (behind) g_behind_frames++;
    const bool hold = behind && phase;
    if (g_boost && hold != g_boosted) {
        // only from the thread's own priority, and back to it: never over another mod's choice
        HANDLE self = GetCurrentThread();
        if (hold) {
            g_prio_before = GetThreadPriority(self);
            if (g_prio_before == THREAD_PRIORITY_NORMAL && SetThreadPriority(self, THREAD_PRIORITY_ABOVE_NORMAL)) g_boosted = true;
        } else {
            if (GetThreadPriority(self) == THREAD_PRIORITY_ABOVE_NORMAL) SetThreadPriority(self, g_prio_before);
            g_boosted = false;
        }
    }
    if (hold) {
        const int64_t t = now_us();
        const int64_t w = sim_priority::wait_us(t, g_last_us, 1000000 / g_fps_cap);
        if (w > 0) {
            sleep_us(w);
            g_capped++;
            g_slept_us += uint64_t(w);
        }
    } else {
        g_last_us = 0;
    }
    if (!g_win_at) g_win_at = now;
    if (now - g_win_at >= 5000) {
        const double s = double(now - g_win_at) / 1000.0;
        if (g_frames)
            swlog("sim priority 5s: %s, phase %s; %.0f frames/s, behind the host %.0f%% of frames, %llu frames held to %d fps"
                  " (%.0f ms given to the simulation)%s; host %.1f ticks/s",
                  g_mode == 2 ? "A/B" : "on", phase ? "ON" : "off", g_frames / s, 100.0 * g_behind_frames / g_frames,
                  static_cast<unsigned long long>(g_capped), g_fps_cap, g_slept_us / 1000.0, g_boosted ? ", render thread raised" : "",
                  g_host_rate);
        g_win_at = now;
        g_frames = g_behind_frames = g_capped = g_slept_us = 0;
    }
}

bool install()
{
    const wchar_t* ini = settings_ini();
    g_mode = int(GetPrivateProfileIntW(L"sim_priority", L"mode", 0, ini));
    if (g_mode <= 0 || g_mode > 2) {
        swlog("sim priority: off (settings.ini [sim_priority] mode=1 holds frames to fps_cap while this PC is behind the host)");
        return true;
    }
    g_fps_cap = std::clamp(int(GetPrivateProfileIntW(L"sim_priority", L"fps_cap", 40, ini)), 15, 240);
    g_period_ms = 1000ull * std::clamp(GetPrivateProfileIntW(L"sim_priority", L"ab_period_s", 90, ini), 10u, 3600u);
    g_boost = GetPrivateProfileIntW(L"sim_priority", L"render_boost", 1, ini) != 0;
    QueryPerformanceFrequency(&g_freq);
    g_timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (!g_timer) g_timer = CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_ALL_ACCESS);
    swml()->on_present(swml_self(), &on_present, nullptr);
    swlog("sim priority: %s (while this PC is behind the host, frames are held to %d fps so the simulation gets the CPU;"
          " \"sim priority 5s\" lines)", g_mode == 2 ? "A/B" : "on", g_fps_cap);
    return true;
}

HookRegistrar reg{{"sim priority", /*needs_known_build=*/false, &install, HookSide::client}};

} // namespace
