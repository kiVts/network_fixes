
#include "game.h"
#include "hooks.h"
#include "log.h"
#include "net_shared.h"
#include "pose_first.h"
#include "pose_first_code.h"
#include "resolve.h"
#include "sdk.h"

#include <windows.h>
#include <atomic>
#include <cstdint>

namespace {

using Cut_t = char(__fastcall*)(uint8_t*, void*);
Cut_t o_cut = nullptr;
std::atomic<uint64_t> g_solo{0}, g_sent{0};

// Every 30 s, from the send pass itself (the network thread): a dedicated server has no frames, so a frame callback
// never ran there and the line never appeared.
uint64_t g_next_log = 0;
void maybe_log()
{
    const uint64_t now = GetTickCount64();
    if (now < g_next_log) return;
    const bool first = g_next_log == 0;
    g_next_log = now + 30000;
    if (first) return;
    const uint64_t solo = g_solo.exchange(0), sent = g_sent.exchange(0);
    uint64_t steam[4];
    take_unreliable_sends(steam);
    if (solo || steam[0] || steam[1] || steam[2] || steam[3])
        swlog("pose stream 30s: %llu player sends gave the vehicle pose stream its own pass first (%llu pose messages "
              "handed to Steam ahead of other queued data); unreliable sends: %llu sent, %llu dropped by Steam (no delay), "
              "%llu refused, %llu failed",
              static_cast<unsigned long long>(solo), static_cast<unsigned long long>(sent),
              static_cast<unsigned long long>(steam[0]), static_cast<unsigned long long>(steam[1]),
              static_cast<unsigned long long>(steam[2]), static_cast<unsigned long long>(steam[3]));
}


char __fastcall cut_detour(uint8_t* state, void* identity)
{
    const uint32_t before = pose_first::count(state, pose_first::kPoseChannel);
    bool solo = false;
    const char r = pose_first::send(state, [&] { return o_cut(state, identity); }, solo);
    maybe_log();
    if (solo) {
        g_solo.fetch_add(1, std::memory_order_relaxed);
        const uint32_t after = pose_first::count(state, pose_first::kPoseChannel);
        if (after < before) g_sent.fetch_add(before - after, std::memory_order_relaxed);
    }
    return r;
}

bool install()
{
    if (!GetPrivateProfileIntW(L"net", L"pose_stream_first", 1, settings_ini())) {
        swlog("pose stream: first-pass off in settings.ini");
        return true;
    }
    const uintptr_t cut = native_find_pattern(pose_first::kCutter);
    if (!cut) {
        if (game_build() >= kGameBuild_1_15_28) swlog("pose stream: first-pass off, the game's send pass was not found (changed code)");
        return true; // before 1.15.28 no channel carries the pose stream
    }
    if (!game_code_unpatched(cut, 16)) {
        swlog("pose stream: first-pass off, something else already changed the game's send pass");
        return true;
    }
    const HookYield y = hook_address_yielding(cut, reinterpret_cast<void*>(&cut_detour), reinterpret_cast<void**>(&o_cut));
    if (y == HookYield::failed) return false;
    if (y == HookYield::stepped_aside) {
        swlog("pose stream: first-pass off, another mod already changes the game's send pass");
        return true;
    }
    swlog("pose stream: first-pass on (each player's vehicle poses are sent before that player's other queued data)");
    return true;
}

HookRegistrar reg{{"vehicle pose stream first", /*needs_known_build=*/false, &install}};

} // namespace
