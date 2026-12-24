
#include "hooks.h"
#include "game.h"
#include "log.h"
#include "net_shared.h"
#include "sdk.h"

#include <windows.h>
#include <cstdint>
#include <cstring>
#include <mutex>

namespace {

constexpr uintptr_t kMenuUpdate = 0x140839f90; // c_application_state_menu update: the joining view's label and Cancel
constexpr uintptr_t kViewSwitch = 0x1407035c0; // menu views: (views, ui, application, view, ...)
constexpr size_t kJoinState = 0x698;
constexpr int kViewServerList = 6, kViewJoining = 7;
constexpr size_t kViewsCurrent = 0x58;         // views: the one shown (the switch writes it first)
constexpr size_t kMenuScan = 0x4000;
constexpr ULONGLONG kPendingMs = 3000;
constexpr int kChannelControl = 15;
constexpr uint8_t kConnect = 0, kDisconnect = 2;
// SteamNetworkingMessage_t
constexpr size_t kMsgData = 0x0, kMsgSize = 0x8, kMsgIdentity = 0x10, kIdentitySize = 136, kMsgChannel = 0xc0;

using Switch_t = void(__fastcall*)(void* views, void* ui, uint8_t* application, int view, void* extra);
using Alloc_t = void*(__cdecl*)(void* utils, int size);
Switch_t g_orig_switch = nullptr;
size_t g_state = 0;   // application +join state on this build
bool g_on = false;

std::mutex g_mu;
uint8_t g_server[kIdentitySize] = {}; // the server the game last sent its connect message to
bool g_have_server = false;
bool g_pending = false;
ULONGLONG g_pending_at = 0;
void* g_utils = nullptr;
Alloc_t g_alloc = nullptr;

uint8_t* find_enable_site(uint8_t* fn)
{
    static const uint8_t before[] = {0x48, 0x8b, 0x88, 0xb0, 0x00, 0x00, 0x00, 0x41, 0x83, 0xbc, 0x24};
    static const uint8_t after[] = {0x04, 0x41, 0x0f, 0x94, 0xc0, 0x48, 0x8b, 0x89, 0x90, 0x00, 0x00, 0x00,
                                    0x48, 0x8b, 0x01, 0x49, 0x8b, 0xd7, 0xff, 0x90, 0x28, 0x01, 0x00, 0x00};
    const uint32_t state = uint32_t(g_state);
    const size_t n = sizeof before + 4 + sizeof after;
    uint8_t* found = nullptr;
    for (size_t i = 0; i + n <= kMenuScan; i++) {
        uint8_t* p = fn + i;
        if (memcmp(p, before, sizeof before) || memcmp(p + sizeof before, &state, 4) ||
            memcmp(p + sizeof before + 4, after, sizeof after))
            continue;
        if (found) return nullptr; // two: not the code this was written for
        found = p;
    }
    return found;
}

// The view switch as this part reads it: it stores the new view at +kViewsCurrent first, and shows the server list and
// the joining view for 6 and 7.
bool switch_matches(const uint8_t* fn)
{
    static const uint8_t store[] = {0x44, 0x89, 0x49, uint8_t(kViewsCurrent)};
    static const uint8_t list[] = {0x48, 0x8b, 0x8f, 0xa8, 0x00, 0x00, 0x00, 0x48, 0x8b, 0x01,
                                   0x83, 0x7f, uint8_t(kViewsCurrent), kViewServerList};
    static const uint8_t joining[] = {0x48, 0x8b, 0x8f, 0xb0, 0x00, 0x00, 0x00, 0x48, 0x8b, 0x01,
                                      0x83, 0x7f, uint8_t(kViewsCurrent), kViewJoining};
    auto has = [&](const uint8_t* pattern, size_t size, size_t within) {
        for (size_t i = 0; i + size <= within; i++)
            if (!memcmp(fn + i, pattern, size)) return true;
        return false;
    };
    return has(store, sizeof store, 0x40) && has(list, sizeof list, 0x200) && has(joining, sizeof joining, 0x200);
}

void __fastcall switch_detour(void* views, void* ui, uint8_t* application, int view, void* extra)
{
    if (g_on && views && application && view == kViewServerList &&
        *reinterpret_cast<const int*>(static_cast<const uint8_t*>(views) + kViewsCurrent) == kViewJoining) {
        const int state = *reinterpret_cast<const int*>(application + g_state);
        if (state == 0 || state == 2 || state == 3) {
            std::lock_guard lock(g_mu);
            if (g_have_server && g_alloc) {
                g_pending = true;
                g_pending_at = GetTickCount64();
                swlog("join cancel: Cancel while joining (state %d): the join ends", state);
            } else {
                swlog("join cancel: Cancel while joining (state %d), but no connect message was seen; the game's own", state);
            }
        }
    }
    g_orig_switch(views, ui, application, view, extra);
}

bool install()
{
    if (!GetPrivateProfileIntW(L"mp", L"join_cancel", 1, settings_ini())) {
        swlog("join cancel: off in settings.ini");
        return true;
    }
    g_state = game_field("application", kJoinState);
    auto* menu = reinterpret_cast<uint8_t*>(game_live(kMenuUpdate));
    auto* view_switch = reinterpret_cast<uint8_t*>(game_live(kViewSwitch));
    if (!g_state || !menu || !view_switch) {
        swlog("join cancel: off (the game's joining screen isn't found on this build)");
        return false;
    }
    if (!switch_matches(view_switch)) {
        game_code_missing("join cancel: menu view switch");
        return false;
    }
    uint8_t* site = find_enable_site(menu);
    if (!site) {
        game_code_missing("join cancel: the joining screen's Cancel enable");
        return false;
    }
    if (!hook_game(kViewSwitch, reinterpret_cast<void*>(&switch_detour), reinterpret_cast<void**>(&g_orig_switch)))
        return false;
    static const uint8_t patch[13] = {0x41, 0xb0, 0x01, 0x66, 0x2e, 0x0f, 0x1f, 0x84, 0x00, 0x00, 0x00, 0x00, 0x00};
    uint8_t* at = site + 7;
    DWORD old = 0;
    if (!VirtualProtect(at, sizeof patch, PAGE_EXECUTE_READWRITE, &old)) {
        swlog("join cancel: off (the joining screen's code can't be written)");
        return false; // the hook alone only acts on a Cancel the game already allows
    }
    memcpy(at, patch, sizeof patch);
    VirtualProtect(at, sizeof patch, old, &old);
    FlushInstructionCache(GetCurrentProcess(), at, sizeof patch);
    g_on = true;
    swlog("join cancel: on (the joining screen's Cancel works at every step and ends the join)");
    return true;
}

HookRegistrar reg{{"join cancel", /*needs_known_build=*/false, &install, HookSide::client}};

} // namespace

void jc_init(void* utils, void* alloc_fn)
{
    std::lock_guard lock(g_mu);
    g_utils = utils;
    g_alloc = reinterpret_cast<Alloc_t>(alloc_fn);
}

void jc_sent(const void* identity, int channel, const void* data, uint32_t size)
{
    if (!g_on || !identity || !data || channel != kChannelControl || size != 1 ||
        *static_cast<const uint8_t*>(data) != kConnect || env_hosting())
        return;
    std::lock_guard lock(g_mu);
    if (g_have_server && memcmp(g_server, identity, 32)) g_pending = false; // another server: a new join
    memcpy(g_server, identity, kIdentitySize);
    g_have_server = true;
}

int jc_receive(void** out, int n, int max)
{
    if (!g_on || !out || n < 0 || n >= max) return n;
    std::lock_guard lock(g_mu);
    if (!g_pending) return n;
    g_pending = false;
    if (GetTickCount64() - g_pending_at > kPendingMs) {
        swlog("join cancel: the game didn't read its connection messages in time; nothing handed to it");
        return n;
    }
    auto* m = static_cast<uint8_t*>(g_alloc(g_utils, 1));
    if (!m) return n;
    **reinterpret_cast<uint8_t**>(m + kMsgData) = kDisconnect;
    *reinterpret_cast<int*>(m + kMsgSize) = 1;
    memcpy(m + kMsgIdentity, g_server, kIdentitySize);
    *reinterpret_cast<int*>(m + kMsgChannel) = kChannelControl;
    out[n] = m;
    swlog("join cancel: the server's disconnect notice handed to the game");
    return n + 1;
}
