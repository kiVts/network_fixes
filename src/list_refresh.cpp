// Server list: Refresh List on the Internet tab waits a few seconds between requests.
//
// Each click releases the list's running Steam request and starts a new internet server list request (and with it a
// query of every server). Clicked many times in a row, Steam stops answering for minutes and the list stays empty.
// Here a click that comes sooner than [mp] list_refresh_cooldown seconds after the list's last request keeps that
// request: the list keeps filling from it and no new request goes out.
//
// Settings (settings.ini, [mp]): list_refresh_cooldown (10; 0 = the game's own).

#include "hooks.h"
#include "game.h"
#include "log.h"
#include "sdk.h"

#include <windows.h>
#include <atomic>
#include <cstdint>
#include <cstring>

namespace {

constexpr uintptr_t kRequestList = 0x1406e7680; // server list manager: release the request, clear, request again

using Request_t = void(__fastcall*)(void* manager);
Request_t g_orig = nullptr;
uint64_t g_cooldown_ms = 0;
std::atomic<void*> g_last_manager{nullptr};
std::atomic<uint64_t> g_last_at{0};
std::atomic<uint32_t> g_skipped{0};

bool request_matches(const uint8_t* f)
{
    static const uint8_t running[] = {0x48, 0x83, 0x79, 0x08, 0x00};
    static const uint8_t request[] = {0xba, 0xa2, 0xbe, 0x08, 0x00, 0x41, 0xb9, 0x01, 0x00, 0x00, 0x00};
    auto has = [&](const uint8_t* pat, size_t n, size_t within) {
        for (size_t i = 0; i + n <= within; ++i)
            if (!memcmp(f + i, pat, n))
                return true;
        return false;
    };
    return has(running, sizeof running, 0x10) && has(request, sizeof request, 0x80);
}

void __fastcall request_detour(void* manager)
{
    const uint64_t now = GetTickCount64();
    if (manager && manager == g_last_manager.load() && now - g_last_at.load() < g_cooldown_ms) {
        const uint32_t n = ++g_skipped;
        if (n == 1 || n % 20 == 0)
            swlog("list refresh: Refresh %llu ms after the last request: the running one is kept (%u so far)",
                  static_cast<unsigned long long>(now - g_last_at.load()), n);
        return;
    }
    g_last_manager = manager;
    g_last_at = now;
    g_orig(manager);
}

bool install()
{
    const int seconds = static_cast<int>(GetPrivateProfileIntW(L"mp", L"list_refresh_cooldown", 10, settings_ini()));
    if (seconds <= 0) {
        swlog("list refresh: off in settings.ini");
        return true;
    }
    g_cooldown_ms = static_cast<uint64_t>(seconds > 600 ? 600 : seconds) * 1000;
    auto* f = reinterpret_cast<const uint8_t*>(game_live(kRequestList));
    if (!f) {
        swlog("list refresh: off (the server list's request isn't found on this build)");
        return false;
    }
    if (!request_matches(f)) {
        game_code_missing("list refresh: server list request");
        return false;
    }
    if (!hook_game(kRequestList, reinterpret_cast<void*>(&request_detour), reinterpret_cast<void**>(&g_orig)))
        return false;
    swlog("list refresh: on (Refresh List requests at most every %llu s)",
          static_cast<unsigned long long>(g_cooldown_ms / 1000));
    return true;
}

HookRegistrar reg{{"list refresh", /*needs_known_build=*/false, &install, HookSide::client}};

} // namespace
