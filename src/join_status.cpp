
#include "hooks.h"
#include "log.h"
#include "net_shared.h"
#include "sdk.h"
#if __has_include("status_line.h")
#include "status_line.h"
#else
static bool status_line(const char*, uint32_t = 0) { return false; } // an SDK without the status line: nothing is shown
#endif

#include <windows.h>
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>

namespace {

enum Phase { kNone, kConnecting, kMods, kWorld, kLoading };
constexpr const char* kNames[] = {"none", "connecting", "mods", "world", "loading world"};
// How long a step may go without news before its text goes.
constexpr ULONGLONG kStaleMs[] = {0, 60000, 60000, 30000, 180000};
constexpr uint32_t kYellow = 0xff1ac8f2; // AABBGGRR, as status_line.h's SWML_STATUS_YELLOW
constexpr uint32_t kRed = 0xff1a1ff2;
constexpr uint32_t kWorldBlob = 256 * 1024;
constexpr ULONGLONG kQuietMs = 5000;
ULONGLONG g_last_ch15 = 0; // network thread
uint8_t g_server[136] = {};  // the server's SteamNetworkingIdentity (the connect message's), under g_mu
bool g_have_server = false;

bool g_on = false;
std::mutex g_mu;
Phase g_phase = kNone;
ULONGLONG g_t0 = 0, g_news = 0;     // connect message; last news of this step
uint32_t g_files = 0, g_files_total = 0;
uint32_t g_world_total = 0, g_world_next = 0;
uint64_t g_world_got = 0, g_bulk0 = 0;
std::atomic<bool> g_catchup{false};
std::string g_shown;                // render thread

void enter(Phase p, ULONGLONG now) // g_mu held
{
    if (g_phase == p) return;
    if (!g_t0 || p == kConnecting) g_t0 = now;
    swlog("join status: %s at +%.1f s", kNames[p], (now - g_t0) / 1000.0);
    g_phase = p;
}

std::string text(ULONGLONG now)
{
    char t[64] = {};
    std::lock_guard lock(g_mu);
    if (g_phase != kNone && now - g_news > kStaleMs[g_phase]) {
        swlog("join status: no news for %llu s in \"%s\"; not shown any more", (now - g_news) / 1000, kNames[g_phase]);
        g_phase = kNone;
        g_t0 = 0;
    }
    switch (g_phase) {
    case kNone: return {};
    case kConnecting: return "JOINING: CONNECTING";
    case kMods:
        if (g_files_total) snprintf(t, sizeof t, "JOINING: MODS %u/%u", std::min(g_files, g_files_total), g_files_total);
        else snprintf(t, sizeof t, g_files ? "JOINING: MODS %u FILES" : "JOINING: MODS", g_files);
        return t;
    case kWorld:
        snprintf(t, sizeof t, "JOINING: WORLD %u%%",
                 unsigned(std::min<uint64_t>(99, g_world_total ? g_world_got * 100 / g_world_total : 0)));
        return t;
    case kLoading: {
        const double mb = (net_bulk_received() - g_bulk0) / 1048576.0;
        if (mb >= 0.1) snprintf(t, sizeof t, "JOINING: LOADING WORLD + %.1f MB", mb);
        else snprintf(t, sizeof t, "JOINING: LOADING WORLD");
        return t;
    }
    }
    return {};
}

void on_present(void*, void*)
{
    const bool catchup = g_catchup.load(std::memory_order_relaxed);
    const std::string t = catchup ? std::string("CATCHING UP...") : text(GetTickCount64());
    if (t == g_shown) return;
    g_shown = t;
    status_line(t.empty() ? nullptr : t.c_str(), catchup ? kRed : kYellow);
}

bool install()
{
    if (!GetPrivateProfileIntW(L"mp", L"join_status", 1, settings_ini())) {
        swlog("join status: off in settings.ini");
        return true;
    }
    g_on = true;
    swml()->on_present(swml_self(), &on_present, nullptr);
    swlog("join status: on (a joining player's steps on SWML's line: connecting, mods n/total, world %%, loading world)");
    return true;
}

HookRegistrar reg{{"join status", /*needs_known_build=*/false, &install, HookSide::client}};

} // namespace

bool js_on() { return g_on; }

void js_sent(const void* identity, int channel, const void* data, uint32_t size)
{
    if (!g_on || !data || env_hosting()) return;
    const uint8_t* d = static_cast<const uint8_t*>(data);
    const ULONGLONG now = GetTickCount64();
    if (channel == 15 && size == 1 && d[0] == 0) {
        const bool fresh = !g_last_ch15 || now - g_last_ch15 > kQuietMs; // not a keepalive: a new connection
        g_last_ch15 = now;
        if (!fresh) return;
        std::lock_guard lock(g_mu);
        g_files = g_files_total = g_world_total = g_world_next = 0;
        g_world_got = 0;
        g_news = now;
        g_phase = kNone; // a new attempt (an earlier one may have failed while still "connecting"): its own clock
        enter(kConnecting, now);
        g_have_server = identity != nullptr;
        if (identity) memcpy(g_server, identity, sizeof g_server);
        return;
    }
    if (channel != 0 || size < 16) return;
    uint32_t piece = 0, count = 0, type = 0;
    memcpy(&piece, d, 4), memcpy(&count, d + 8, 4), memcpy(&type, d + 12, 4);
    if (piece != 0 || count == 0 || count > 64 || type != 0xf) return; // the game's mod request
    std::lock_guard lock(g_mu);
    if (g_phase > kMods) return;
    g_news = now;
    enter(kMods, now);
}

void js_mod_files_listed(uint32_t n)
{
    if (!g_on) return;
    std::lock_guard lock(g_mu);
    g_files_total = n;
}

void js_mod_file()
{
    if (!g_on) return;
    const ULONGLONG now = GetTickCount64();
    std::lock_guard lock(g_mu);
    g_files++;
    g_news = now;
    if (g_phase < kMods) enter(kMods, now);
}

void js_received_ch0(const uint8_t* d, uint32_t size)
{
    if (!g_on || !d || size <= 8) return;
    uint32_t piece = 0, total = 0;
    memcpy(&piece, d, 4), memcpy(&total, d + 4, 4);
    const ULONGLONG now = GetTickCount64();
    std::lock_guard lock(g_mu);
    if (piece == 0 && total >= kWorldBlob && g_phase != kLoading) { // a world's first piece
        g_world_total = total, g_world_got = 0, g_world_next = 0;
        enter(kWorld, now);
    }
    if (g_phase != kWorld || piece != g_world_next || total != g_world_total) return;
    g_world_next++;
    g_world_got += size - 8;
    g_news = now;
    if (g_world_got >= g_world_total) {
        g_bulk0 = net_bulk_received();
        enter(kLoading, now);
    }
}

// Network thread, every 200 ms: a join whose connection to the server ended (Steam: none, closed by the server or a
// problem here; a dedicated server that restarted has a new Steam ID, so its old list entry fails) clears its text
// at once, instead of "CONNECTING" staying until kStaleMs in the main menu.
void js_poll(int (*session_state)(const void* identity))
{
    if (!g_on || !session_state) return;
    uint8_t server[sizeof g_server];
    Phase phase;
    {
        std::lock_guard lock(g_mu);
        if (g_phase == kNone || !g_have_server || GetTickCount64() - g_t0 < 3000) return;
        memcpy(server, g_server, sizeof server);
        phase = g_phase;
    }
    const int state = session_state(server); // -1: not known
    if (state != 0 && state != 4 && state != 5) return;
    std::lock_guard lock(g_mu);
    if (g_phase != phase) return;
    swlog("join status: the connection to the server ended (Steam state %d) in \"%s\" at +%.1f s; not shown any more", state,
          kNames[g_phase], (GetTickCount64() - g_t0) / 1000.0);
    g_phase = kNone;
    g_t0 = 0;
    g_have_server = false;
}

void js_loaded()
{
    if (!g_on) return;
    std::lock_guard lock(g_mu);
    if (g_phase == kNone) return;
    swlog("join status: done, first host tick simulated at +%.1f s", (GetTickCount64() - g_t0) / 1000.0);
    g_phase = kNone;
    g_t0 = 0;
}

void js_catchup(bool shown) { g_catchup.store(shown, std::memory_order_relaxed); }
