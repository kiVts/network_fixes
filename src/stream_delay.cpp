
#include "game.h"
#include "hooks.h"
#include "log.h"
#include "resolve.h"
#include "double_thunk.h"
#include "sdk.h"
#include "stream_delay_lock.h"

#include <windows.h>
#include <atomic>
#include <unordered_map>
#include <cmath>
#include <cstdint>
#include <cstring>

namespace {

constexpr char kDelayFn[] =
    "8B 81 ?? ?? ?? ?? 4C 8B C9 83 F8 01 75 2E 8D 50 FF 0F 57 C0 8B 81 ?? ?? ?? ?? 03 C2 33 D2 F7 B1 ?? ?? ?? ?? "
    "48 8B 81 ?? ?? ?? ?? 48 8D 14 D2 48 03 D2 8B 4C D0 04 F2 48 0F 2A C1 C3 76 51 F2 0F 10 89 ?? ?? ?? ?? 33 D2 "
    "8D 48 FF 0F 57 C0 41 8B 81 ?? ?? ?? ?? 03 C1 41 F7 B1 ?? ?? ?? ?? 49 8B 81 ?? ?? ?? ?? 48 8D 14 D2 48 03 D2 "
    "8B 4C D0 04 F2 48 0F 2A C1 F2 0F 5C C1 F2 0F 59 05 ?? ?? ?? ?? F2 0F 58 C1 F2 41 0F 11 81 ?? ?? ?? ?? C3 F2 0F "
    "10 05 ?? ?? ?? ?? C3";
constexpr size_t kAtCount = 0x02, kAtHead = 0x16, kAtCap = 0x20, kAtBuf = 0x27, kAtSmooth = 0x42, kAtHead2 = 0x51,
                 kAtCap2 = 0x5a, kAtBuf2 = 0x61, kAtWeight = 0x7d, kAtSmooth2 = 0x8a, kAtOne = 0x93;
constexpr size_t kPoseSize = 0x90, kPoseDelay = 4, kPoseTick = 0;
constexpr char kDelayCaller[] = "49 8B D9 0F 28 F1 48 8B F9 E8 ?? ?? ?? ?? F2 0F 5C F0 4C 8B CB 48 8B CF";
constexpr size_t kAtCallRel = 10;
bool g_have_local = false;
constexpr uint32_t kMaxScan = 64;

uint32_t g_count = 0, g_head = 0, g_cap = 0, g_buf = 0, g_smooth = 0;

using Delay_t = double(__fastcall*)(uint8_t*);
std::atomic<uint64_t> g_capped{0};
Delay_t o_delay = nullptr;

std::atomic<uint64_t> g_calls{0}, g_held{0}, g_caught_up{0}, g_ramped{0};
// Ramp (stream_delay.h ramp()): per body record, under a lock (the sampler is also reached from the pose receive)
bool g_ramp_on = true;
SRWLOCK g_ramp_lock = SRWLOCK_INIT;
std::unordered_map<const uint8_t*, stream_delay::Ramp> g_ramps;
std::atomic<uint32_t> g_max_gap{0}; // largest |game target - eased| seen, ticks

uint32_t disp(uintptr_t fn, size_t at) { uint32_t v; memcpy(&v, reinterpret_cast<const void*>(fn + at), 4); return v; }
double rip_double(uintptr_t fn, size_t at)
{
    int32_t rel;
    memcpy(&rel, reinterpret_cast<const void*>(fn + at), 4);
    double v;
    memcpy(&v, reinterpret_cast<const void*>(fn + at + 4 + rel), 8);
    return v;
}

double __fastcall delay_detour(uint8_t* rec, double local)
{
    __try {
        const uint32_t count = *reinterpret_cast<const uint32_t*>(rec + g_count);
        const uint32_t cap = *reinterpret_cast<const uint32_t*>(rec + g_cap);
        const uint32_t head = *reinterpret_cast<const uint32_t*>(rec + g_head);
        const uint8_t* buf = *reinterpret_cast<uint8_t* const*>(rec + g_buf);
        if (count && (!cap || !buf || count > cap)) return o_delay(rec);
        uint32_t delays[kMaxScan], ticks[kMaxScan];
        const uint32_t n = count < kMaxScan ? count : kMaxScan;
        for (uint32_t i = 0; i < n; i++) { // newest first
            const uint8_t* pose = buf + size_t((head + count - 1 - i) % cap) * kPoseSize;
            delays[i] = *reinterpret_cast<const uint32_t*>(pose + kPoseDelay);
            ticks[i] = *reinterpret_cast<const uint32_t*>(pose + kPoseTick);
        }
        double& smoothed = *reinterpret_cast<double*>(rec + g_smooth);
        const double before = smoothed;
        double d = stream_delay::delay(count, delays, n, smoothed);
        if (g_have_local) {
            const double was = d;
            d = stream_delay::capped(d, smoothed, count, delays, ticks, n, local);
            if (d < was) g_capped.fetch_add(1, std::memory_order_relaxed);
            if (g_ramp_on && count >= 2) {
                const double ruled = d;
                d = stream_delay::ramped(g_ramp_lock, g_ramps, rec, d, local);
                if (d != ruled) g_ramped.fetch_add(1, std::memory_order_relaxed);
                smoothed = d; // the rules continue from what was used
            }
        }
        g_calls.fetch_add(1, std::memory_order_relaxed);
        if (count >= 2) {
            if (n && delays[0] >= stream_delay::kKeepalive) g_held.fetch_add(1, std::memory_order_relaxed);
            uint32_t target = 0;
            for (uint32_t i = 0; i < n; i++)
                if (delays[i] < stream_delay::kKeepalive) {
                    target = delays[i];
                    break;
                }
            if (stream_delay::usable(before) && target) {
                const double gap = std::fabs(before - double(target));
                if (std::fabs(d - before) > gap * stream_delay::kGameWeight + 1e-6)
                    g_caught_up.fetch_add(1, std::memory_order_relaxed);
                const uint32_t g = uint32_t(gap);
                uint32_t m = g_max_gap.load(std::memory_order_relaxed);
                while (g > m && !g_max_gap.compare_exchange_weak(m, g, std::memory_order_relaxed)) {}
            }
        }
        return d;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 1.0;
    }
}

uint64_t g_next_log = 0;
void on_frame(double, void*)
{
    const uint64_t now = GetTickCount64();
    if (now < g_next_log) return;
    const bool first = g_next_log == 0;
    g_next_log = now + 30000;
    if (first) return;
    const uint64_t calls = g_calls.exchange(0), held = g_held.exchange(0), caught = g_caught_up.exchange(0),
                   capped = g_capped.exchange(0), ramped = g_ramped.exchange(0);
    const uint32_t gap = g_max_gap.exchange(0);
    if (calls)
        swlog("stream delay 30s: %llu samples, %llu held through a parked vehicle's keepalive, %llu caught up faster than "
              "the game's easing (largest gap to the host's interval %u ticks), %llu brought back to one interval behind "
              "the newest pose, %llu eased by the ramp (no sudden speed change of a body)",
              static_cast<unsigned long long>(calls), static_cast<unsigned long long>(held),
              static_cast<unsigned long long>(caught), gap, static_cast<unsigned long long>(capped),
              static_cast<unsigned long long>(ramped));
}

bool install()
{
    g_ramp_on = GetPrivateProfileIntW(L"net", L"stream_delay_ramp", 1, settings_ini()) != 0;
    if (!GetPrivateProfileIntW(L"net", L"stream_delay_fix", 1, settings_ini())) {
        swlog("stream delay: off in settings.ini");
        return true;
    }
    const uintptr_t fn = native_find_pattern(kDelayFn);
    if (!fn) {
        if (game_build() >= kGameBuild_1_15_28)
            swlog("stream delay: off, the game's vehicle stream delay function was not found (changed code)");
        return true; // before 1.15.28 the game has no pose stream
    }
    g_count = disp(fn, kAtCount);
    g_head = disp(fn, kAtHead);
    g_cap = disp(fn, kAtCap);
    g_buf = disp(fn, kAtBuf);
    g_smooth = disp(fn, kAtSmooth);
    const bool same = g_head == disp(fn, kAtHead2) && g_cap == disp(fn, kAtCap2) && g_buf == disp(fn, kAtBuf2) &&
                      g_smooth == disp(fn, kAtSmooth2);
    const bool sane = g_count < 0x1000 && g_head < 0x1000 && g_cap < 0x1000 && g_buf < 0x1000 && g_smooth < 0x1000 &&
                      (g_buf & 7) == 0 && (g_smooth & 7) == 0;
    if (!same || !sane || std::fabs(rip_double(fn, kAtWeight) - 0.001) > 1e-6 || rip_double(fn, kAtOne) != 1.0) {
        swlog("stream delay: off, the delay function's layout or constants changed");
        return true;
    }
    if (!game_code_unpatched(fn, 16)) {
        swlog("stream delay: off, something else already changed the game's delay function");
        return true;
    }
    const uintptr_t call = native_find_pattern(kDelayCaller);
    if (call) {
        int32_t rel;
        memcpy(&rel, reinterpret_cast<const void*>(call + kAtCallRel), 4);
        g_have_local = call + kAtCallRel + 4 + uintptr_t(intptr_t(rel)) == fn;
    }
    if (!g_have_local) swlog("stream delay: the sampler's call was not found as expected: the newest-pose bound is off");
    void* thunk = double_thunk::build(reinterpret_cast<const void*>(&delay_detour));
    if (!thunk) {
        swlog("stream delay: off, its register-preserving thunk could not be built");
        return true;
    }
    const HookYield y = hook_address_yielding(fn, thunk, reinterpret_cast<void**>(&o_delay));
    if (y == HookYield::failed) return false;
    if (y == HookYield::stepped_aside) {
        swlog("stream delay: off, another mod already changes the game's delay function");
        return true;
    }
    swml()->on_frame(swml_self(), &on_frame, nullptr);
    swlog("stream delay: on (parked vehicles' keepalive delays ignored; the delay follows the host's interval at up to "
          "%.1f tick per tick down, %.1f up%s; body record +0x%x count, +0x%x eased delay)",
          stream_delay::kDown, stream_delay::kUp, g_have_local ? ", at most one interval behind the newest pose" : "", g_count, g_smooth);
    return true;
}

HookRegistrar reg{{"vehicle stream delay", /*needs_known_build=*/false, &install, HookSide::client}};

} // namespace
