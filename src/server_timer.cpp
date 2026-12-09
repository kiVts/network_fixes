#include "hooks.h"
#include "log.h"
#include "sdk.h"

#include <windows.h>
#include <algorithm>

namespace {

using TimePeriod_t = UINT(WINAPI*)(UINT);
using SetProcessInformation_t = BOOL(WINAPI*)(HANDLE, int, LPVOID, DWORD);
constexpr int kProcessPowerThrottling = 4; // PROCESS_INFORMATION_CLASS
struct PowerThrottlingState {               // PROCESS_POWER_THROTTLING_STATE
    ULONG Version, ControlMask, StateMask;
};
constexpr ULONG kThrottlingVersion = 1, kExecutionSpeed = 0x1, kIgnoreTimerResolution = 0x4;

// Average and longest of n Sleep(1) calls, in ms.
void time_sleep(int n, double& avg, double& worst)
{
    LARGE_INTEGER f, a, b;
    QueryPerformanceFrequency(&f);
    double sum = 0;
    worst = 0;
    for (int i = 0; i < n; i++) {
        QueryPerformanceCounter(&a);
        Sleep(1);
        QueryPerformanceCounter(&b);
        const double ms = double(b.QuadPart - a.QuadPart) * 1000.0 / double(f.QuadPart);
        sum += ms;
        worst = std::max(worst, ms);
    }
    avg = sum / n;
}

bool install()
{
    const int ms = std::clamp(int(GetPrivateProfileIntW(L"net", L"server_timer_ms", 1, settings_ini())), 0, 15);
    if (!ms) {
        swlog("server timer: off in settings.ini (the server's tick loop sleeps on the process's own timer resolution)");
        return true;
    }
    double before = 0, before_worst = 0, after = 0, after_worst = 0;
    time_sleep(8, before, before_worst);
    bool throttling = false;
    if (auto set = reinterpret_cast<SetProcessInformation_t>(
            GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "SetProcessInformation"))) {
        PowerThrottlingState s{kThrottlingVersion, kExecutionSpeed | kIgnoreTimerResolution, 0}; // 0: never throttle
        throttling = set(GetCurrentProcess(), kProcessPowerThrottling, &s, sizeof s) != 0;
    }
    bool period = false;
    if (HMODULE winmm = LoadLibraryW(L"winmm.dll"))
        if (auto begin = reinterpret_cast<TimePeriod_t>(GetProcAddress(winmm, "timeBeginPeriod"))) period = begin(UINT(ms)) == 0;
    time_sleep(8, after, after_worst);
    swlog("server timer: %s%s; Sleep(1) took %.2f ms on average (longest %.2f) before, %.2f (longest %.2f) now. The tick "
          "loop sleeps until each 16 ms slot: at Windows' default 15.6 ms timer a slot was sometimes missed",
          period ? "timer resolution 1 ms requested" : "timer resolution request FAILED",
          throttling ? ", power throttling of timers and speed off" : " (power throttling opt-out unavailable)", before,
          before_worst, after, after_worst);
    return period;
}

HookRegistrar reg{{"server timer resolution", /*needs_known_build=*/false, &install, HookSide::server}};

} // namespace
