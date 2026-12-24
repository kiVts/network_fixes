
#include "hooks.h"
#include "log.h"
#include "net_shared.h"
#include "sdk.h"
#include "steam_host.h"

#include <windows.h>
#include <intrin.h>
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <mutex>

namespace {

constexpr int kSlotGetTicket = 13;  // ISteamUser023::GetAuthSessionTicket(void*, int, uint32*, const SteamNetworkingIdentity*)
constexpr int kCallbackTicket = 163; // GetAuthSessionTicketResponse_t
constexpr uint32_t kInvalidTicket = 0;
constexpr int kResultOK = 1;
constexpr size_t kIdentitySize = 136; // SteamNetworkingIdentity: type, size, 128 bytes
constexpr ULONGLONG kUnusedMs = 120000;
constexpr ULONGLONG kQuietMs = 5000;
constexpr ULONGLONG kRegisteredMs = 1000; // the game's callback registration this recent counts as its handshake's
constexpr uint32_t kMaxTicket = 1024;

struct TicketResponse {
    uint32_t ticket;
    int result;
};

using GetTicket_t = uint32_t(__fastcall*)(void* self, void* buf, int max, uint32_t* size, const void* identity);
using Register_t = void(__cdecl*)(void* cb, int id);
using Cancel_t = void(__cdecl*)(void* self, uint32_t ticket);

bool g_on = false;
void* g_user = nullptr;
void* g_vtable[48];
GetTicket_t g_orig_get = nullptr;
Register_t g_orig_register = nullptr;
Cancel_t g_cancel = nullptr;
std::atomic<bool> g_ready{false};

std::mutex g_mu;
struct Ticket {
    uint32_t handle = kInvalidTicket;
    uint8_t identity[kIdentitySize] = {};
    uint8_t data[kMaxTicket] = {};
    uint32_t size = 0;
    bool confirmed = false;
    ULONGLONG asked = 0, confirmed_at = 0;
} g_t; // the one ticket asked ahead (g_mu)
ULONGLONG g_last_ch15 = 0; // network thread
uint32_t g_used = 0, g_fallback = 0;

std::atomic<bool> g_cb_registered{false};
thread_local void* tl_cb = nullptr; // the game's callback object (163) registered last on this thread
thread_local ULONGLONG tl_cb_at = 0;

bool same_identity(const uint8_t* a, const void* b)
{
    if (!b) return false;
    int32_t ta, tb, sa, sb;
    memcpy(&ta, a, 4), memcpy(&sa, a + 4, 4), memcpy(&tb, b, 4), memcpy(&sb, static_cast<const uint8_t*>(b) + 4, 4);
    return ta == tb && sa == sb && sa >= 0 && sa <= 128 && memcmp(a + 8, static_cast<const uint8_t*>(b) + 8, size_t(sa)) == 0;
}

// g_mu held. Asks Steam for a ticket for identity (copied), cancelling an unused one.
void ask_locked(const void* identity, const char* why)
{
    if (g_t.handle != kInvalidTicket && g_cancel) g_cancel(g_user, g_t.handle);
    g_t = Ticket{};
    memcpy(g_t.identity, identity, kIdentitySize);
    g_t.handle = g_orig_get(g_user, g_t.data, int(kMaxTicket), &g_t.size, g_t.identity);
    g_t.asked = GetTickCount64();
    if (g_t.handle == kInvalidTicket) swlog("fast ticket: Steam gave no ticket (%s); the game waits as before", why);
}

// Steam's answers to every ticket request (ours, and the game's own while it waits), from the game's callback pump.
struct OurCallback {
    void* vtable;
    uint8_t flags;
    int id;
};
void __fastcall cb_run3(OurCallback*, void* pv, bool, uint64_t);
void __fastcall cb_run(OurCallback*, void* pv)
{
    const auto* r = static_cast<const TicketResponse*>(pv);
    if (!r) return;
    std::lock_guard lock(g_mu);
    if (r->ticket != g_t.handle || g_t.handle == kInvalidTicket || g_t.confirmed) return;
    if (r->result != kResultOK) {
        swlog("fast ticket: Steam refused the ticket asked ahead (result %d); the game asks for its own", r->result);
        g_t = Ticket{};
        return;
    }
    g_t.confirmed = true;
    g_t.confirmed_at = GetTickCount64();
    swlog("fast ticket: Steam confirmed the ticket asked ahead in %llu ms", g_t.confirmed_at - g_t.asked);
}
void __fastcall cb_run3(OurCallback* self, void* pv, bool, uint64_t) { cb_run(self, pv); }
int __fastcall cb_size(OurCallback*) { return int(sizeof(TicketResponse)); }
void* g_cb_vtable[3] = {reinterpret_cast<void*>(&cb_run3), reinterpret_cast<void*>(&cb_run), reinterpret_cast<void*>(&cb_size)};
OurCallback g_cb{g_cb_vtable, 0, 0};

HMODULE game_module()
{
    static HMODULE m = GetModuleHandleW(nullptr);
    return m;
}

bool from_game(void* ret)
{
    MEMORY_BASIC_INFORMATION mbi{};
    return VirtualQuery(ret, &mbi, sizeof mbi) && mbi.AllocationBase == game_module();
}

void __cdecl register_detour(void* cb, int id)
{
    g_orig_register(cb, id);
    // Ours goes in beside one of the game's own, on its thread (the one that pumps them), not from the network thread.
    if (cb != &g_cb && !g_cb_registered.exchange(true)) g_orig_register(&g_cb, kCallbackTicket);
    if (id == kCallbackTicket && cb != &g_cb && from_game(_ReturnAddress())) tl_cb = cb, tl_cb_at = GetTickCount64();
}

uint32_t __fastcall get_ticket_detour(void* self, void* buf, int max, uint32_t* size, const void* identity)
{
    if (from_game(_ReturnAddress()) && buf && size && identity) {
        std::unique_lock lock(g_mu);
        const ULONGLONG now = GetTickCount64();
        void* cb = tl_cb;
        const bool fresh_cb = cb && now - tl_cb_at < kRegisteredMs;
        if (g_t.confirmed && same_identity(g_t.identity, identity) && max >= int(g_t.size) && fresh_cb) {
            // The game's callback object: its size slot must say it takes the 8-byte response.
            auto** vt = *static_cast<void***>(cb);
            const int cb_bytes = reinterpret_cast<int(__fastcall*)(void*)>(vt[2])(cb);
            if (cb_bytes == int(sizeof(TicketResponse))) {
                memcpy(buf, g_t.data, g_t.size);
                *size = g_t.size;
                const uint32_t handle = g_t.handle;
                const ULONGLONG age = now - g_t.confirmed_at;
                uint8_t ident[kIdentitySize];
                memcpy(ident, g_t.identity, kIdentitySize);
                g_t = Ticket{}; // used: never cancelled
                g_used++;
                swlog("fast ticket: the game's join handshake got a ticket Steam confirmed %llu ms ago: no 5 s wait (%u so far)",
                      age, g_used);
                ask_locked(ident, "after the game used one"); // the next handshake (after a password prompt)
                lock.unlock();
                tl_cb = nullptr;
                TicketResponse r{handle, kResultOK};
                reinterpret_cast<void(__fastcall*)(void*, void*, bool, uint64_t)>(vt[1])(cb, &r, false, 0); // Run(pv)
                return handle;
            }
            swlog("fast ticket: the game's callback says it takes %d bytes, not %zu; its ticket comes from Steam as before",
                  cb_bytes, sizeof(TicketResponse));
        } else if (g_fallback++ < 10) {
            swlog("fast ticket: the game asked for a ticket before one was ready here (%s); it waits as before",
                  !g_t.handle ? "none asked" : !g_t.confirmed ? "Steam hasn't confirmed it yet"
                  : !same_identity(g_t.identity, identity) ? "another identity" : !fresh_cb ? "no callback of its own" : "too big");
            int32_t t[2] = {}, u[2] = {};
            memcpy(t, identity, 8), memcpy(u, g_t.identity, 8);
            swlog("fast ticket: (identity asked: type %d, %d bytes; ours: type %d, %d bytes)", t[0], t[1], u[0], u[1]);
        }
    }
    return g_orig_get(self, buf, max, size, identity);
}

bool swap_vtable()
{
    HMODULE api = GetModuleHandleW(L"steam_api64.dll");
    if (!api || !steam_context_ready(api)) return false;
    void* user = steam_host_detail::call_accessor(api, "SteamAPI_SteamUser_v023");
    if (!user) {
        auto hu = reinterpret_cast<steam_host_detail::Handle_t>(GetProcAddress(api, "SteamAPI_GetHSteamUser"));
        if (hu) user = steam_host_detail::find(api, false, hu(), "SteamUser023");
    }
    if (!user) return false;
    g_cancel = reinterpret_cast<Cancel_t>(GetProcAddress(api, "SteamAPI_ISteamUser_CancelAuthTicket"));
    void** vt = *static_cast<void***>(user);
    MEMORY_BASIC_INFORMATION mbi{};
    if (!VirtualQuery(vt, &mbi, sizeof mbi)) return false;
    const size_t room = size_t(static_cast<uint8_t*>(mbi.BaseAddress) + mbi.RegionSize - reinterpret_cast<uint8_t*>(vt));
    const size_t n = std::min(sizeof g_vtable, room);
    if (n < (kSlotGetTicket + 1) * sizeof(void*)) return false;
    memcpy(g_vtable, vt, n);
    g_orig_get = reinterpret_cast<GetTicket_t>(vt[kSlotGetTicket]);
    g_vtable[kSlotGetTicket] = reinterpret_cast<void*>(&get_ticket_detour);
    g_user = user;
    InterlockedExchangePointer(static_cast<void**>(user), g_vtable);
    swlog("fast ticket: ready (the game's join handshake gets a ticket Steam already confirmed)");
    return true;
}

bool install()
{
    if (!GetPrivateProfileIntW(L"net", L"fast_ticket", 1, settings_ini())) {
        swlog("fast ticket: off in settings.ini");
        return true;
    }
    if (!hook_api(L"steam_api64.dll", "SteamAPI_RegisterCallback", reinterpret_cast<void*>(&register_detour),
                  reinterpret_cast<void**>(&g_orig_register))) {
        swlog("fast ticket: off (SteamAPI_RegisterCallback not hooked)");
        return false;
    }
    g_on = true;
    swlog("fast ticket: on (a joining client asks Steam for its auth ticket ahead; the handshake's 5 s wait goes)");
    return true;
}

HookRegistrar reg{{"fast ticket", /*needs_known_build=*/false, &install, HookSide::client}};

} // namespace

// An unused ticket older than 2 minutes is cancelled.
void ft_tick()
{
    if (!g_ready.load(std::memory_order_relaxed)) return;
    std::lock_guard lock(g_mu);
    if (g_t.handle == kInvalidTicket || GetTickCount64() - g_t.asked < kUnusedMs) return;
    if (g_cancel) g_cancel(g_user, g_t.handle);
    g_t = Ticket{};
}

// steamnet send_detour (network thread): a connection starting (channel 15 {0} after none for 5 s) gets a ticket asked
// for its identity.
void ft_sent(const void* identity, int channel, const void* data, uint32_t size)
{
    if (!g_on) return;
    const ULONGLONG now = GetTickCount64();
    static ULONGLONG last_tick = 0;
    if (now - last_tick > 1000) last_tick = now, ft_tick();
    if (channel != 15 || size != 1 || !data || !identity || *static_cast<const uint8_t*>(data) != 0) return;
    const bool fresh = !g_last_ch15 || now - g_last_ch15 > kQuietMs;
    g_last_ch15 = now;
    if (!fresh || env_hosting()) return;
    if (!g_cb_registered.load()) return; // no game callback registration seen yet: nothing would confirm a ticket
    if (!g_ready.load(std::memory_order_acquire)) {
        static std::mutex once;
        std::lock_guard l(once);
        if (!g_ready.load() && !swap_vtable()) return;
        g_ready.store(true, std::memory_order_release);
    }
    std::lock_guard lock(g_mu);
    if (g_t.handle != kInvalidTicket && same_identity(g_t.identity, identity) && now - g_t.asked < kUnusedMs) return;
    ask_locked(identity, "connection starting");
}

