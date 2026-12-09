
#include "conn_rows.h"

#include "game.h"
#include "hooks.h"
#include "log.h"
#include "resolve.h"

#include <windows.h>
#include <cstring>
#include <mutex>

namespace {

constexpr char kPattern[] =
    "48 89 5C 24 10 48 89 6C 24 18 48 89 74 24 20 57 48 83 EC 20 49 8B F0 8B EA 48 8D 99 ?? ?? ?? ?? B9 ?? ?? ?? ?? "
    "E8 ?? ?? ?? ?? 48 89 44 24 30 48 8B C8 E8 ?? ?? ?? ?? 48 8B F8 8B 4B 10 44 8B 43 08 41 3B C8 75 1D 43 8D 14 00 "
    "B8 20 00 00 00 3B D0 0F 42 D0 48 8B CB E8 ?? ?? ?? ?? 8B 4B 10 44 8B 43 08 FF C1 89 4B 10 8B 43 0C FF C8 03 C1 "
    "33 D2 41 F7 F0 48 8B 03 48 89 3C D0 66 89 AF ?? ?? ?? ?? 48 89 B7 ?? ?? ?? ?? C7 87 ?? ?? ?? ?? 0E 00 00 00 "
    "BA 0F 00 00 00 48 8D 8F ?? ?? ?? ??";
constexpr size_t kAtRing = 28, kAtSize = 33, kAtId = 126, kAtSteam = 133, kAtLen = 139, kAtName = 155;
constexpr uint32_t kPlayers = 0x1c0; // the player list, as host_watch reads it (same ring layout)
constexpr uint32_t kRingCap = 0x8, kRingFirst = 0xc, kRingCount = 0x10;
constexpr int kMaxRows = 256;

struct Layout { uint32_t ring, size, id, steam, len, name; } g_at{};
bool g_on = false;
std::mutex g_mu;
DWORD g_last = 0;
conn_rows::Tracker g_tracker([](const std::string& s) { swlog("%s", s.c_str()); });

uint32_t disp(uintptr_t at) { uint32_t v; memcpy(&v, reinterpret_cast<const void*>(at), 4); return v; }

// Both lists into out (POD only: this runs under SEH). -1: something didn't read as a list.
int collect(const uint8_t* session, conn_rows::Row* out, int max)
{
    int n = 0;
    const uint32_t lists[2] = {g_at.ring, kPlayers};
    for (int list = 0; list < 2; ++list) {
        const uint8_t* ring = session + lists[list];
        const auto* data = *reinterpret_cast<const uint8_t* const* const*>(ring);
        const uint32_t cap = *reinterpret_cast<const uint32_t*>(ring + kRingCap);
        const uint32_t first = *reinterpret_cast<const uint32_t*>(ring + kRingFirst);
        const uint32_t count = *reinterpret_cast<const uint32_t*>(ring + kRingCount);
        if (!count) continue;
        if (!data || !cap || count > cap || count > uint32_t(kMaxRows)) return -1;
        for (uint32_t i = 0; i < count && n < max; ++i) {
            const uint8_t* row = data[(first + i) % cap];
            if (!row) continue;
            const char* name = *reinterpret_cast<const char* const*>(row + g_at.name);
            const uint32_t len = *reinterpret_cast<const uint32_t*>(row + g_at.len);
            out[n++] = {row, *reinterpret_cast<const int16_t*>(row + g_at.id), *reinterpret_cast<const uint64_t*>(row + g_at.steam),
                        name && len == 14 && memcmp(name, "unnamed client", 14) == 0, list == 1};
        }
    }
    return n;
}

int collect_safe(const uint8_t* session, conn_rows::Row* out, int max)
{
    __try {
        return collect(session, out, max);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return -1;
    }
}

bool install()
{
    if (!GetPrivateProfileIntW(L"mp", L"connection_rows", 1, settings_ini())) {
        swlog("connection rows: off in settings.ini");
        return true;
    }
    const uintptr_t at = native_find_pattern(kPattern);
    if (at) g_at = {disp(at + kAtRing), disp(at + kAtSize), disp(at + kAtId), disp(at + kAtSteam), disp(at + kAtLen), disp(at + kAtName)};
    g_on = at && g_at.ring && g_at.ring < 0x10000 && g_at.size <= 0x1000 && g_at.id + 2 <= g_at.size &&
           g_at.steam + 8 <= g_at.size && g_at.len + 4 <= g_at.size && g_at.name + 8 <= g_at.size;
    if (!g_on) swlog("connection rows: off (the game's row function isn't where this build was expected to have it)");
    else
        swlog("connection rows: on (\"rows:\" lines: connections still \"unnamed client\" after %llu s, ids on several rows; "
              "connection list at session +%x, row id +%x, steam id +%x, name +%x)",
              static_cast<unsigned long long>(conn_rows::Tracker::kUnnamedMs / 1000), g_at.ring, g_at.id, g_at.steam, g_at.name);
    return true;
}

HookRegistrar reg{{"connection rows", /*needs_known_build=*/false, &install}};

} // namespace

void conn_rows_scan(const void* session)
{
    if (!g_on || !session) return;
    std::unique_lock lock(g_mu, std::try_to_lock);
    if (!lock) return;
    const DWORD now = GetTickCount();
    if (g_last && now - g_last < 1000) return;
    g_last = now;
    static conn_rows::Row rows[kMaxRows + 64];
    const int n = collect_safe(static_cast<const uint8_t*>(session), rows, kMaxRows + 64);
    if (n < 0) return;
    g_tracker.scan(std::vector<conn_rows::Row>(rows, rows + n), GetTickCount64());
}
