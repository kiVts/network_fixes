
#include "game.h"
#include "hooks.h"
#include "log.h"
#include "resolve.h"
#include "sdk.h"

#include <windows.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

bool net_rtti_name(uintptr_t vtable, char* out, size_t size);

namespace {

constexpr uintptr_t kHostSend = 0x14023e9c0; // host: per tick, every player's queued messages -> network
// Original-build offsets (game_field keys): the session's player ring, a player's local flag and its two rings.
constexpr size_t kPlayers = 0x190, kPlayerLocal = 0xa0, kRingTicks = 0xd8, kRingEvents = 0xf0;
constexpr int kChannels = 3; // ticks, events, and (1.15.28) the vehicle transform stream
constexpr size_t kScratchBytes = 8u << 20;
constexpr DWORD kEveryMs = 5000;

using Send_t = void(__fastcall*)(void* session);
using Write_t = void(__fastcall*)(void* message, void* stream);
Send_t g_orig = nullptr;
// On the running build (install); the original build's for the tests. 0: that ring isn't sent on this build.
size_t g_players_off = kPlayers, g_local_off = kPlayerLocal, g_ring_off[kChannels] = {kRingTicks, kRingEvents, 0};

struct Stream {
    const void* buffer;
    uint8_t* cursor;
    uint32_t left;
    uint8_t mode, pad[3];
};

struct TypeSum {
    uint64_t bytes = 0, count = 0;
};
// Update thread only (the host's tick).
TypeSum g_type[kChannels][256];
uintptr_t g_type_vtable[kChannels][256]; // the class of the first message seen of each type (its name in the log)
uint64_t g_ring_bytes[kChannels] = {}, g_ticks = 0, g_truncated = 0, g_failed = 0;
uint32_t g_players = 0;
DWORD g_last_log = 0;
uint8_t* g_scratch = nullptr;

// Bytes one message writes, or -1 if its write function faulted. Truncated if the scratch ran out.
int64_t written(void* msg, bool& truncated)
{
    __try {
        Stream s{g_scratch, g_scratch, uint32_t(kScratchBytes), 1, {}};
        (*reinterpret_cast<Write_t* const*>(msg))[0](msg, &s);
        truncated = s.left == 0;
        return s.cursor - g_scratch;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return -1;
    }
}

void measure_ring(const uint8_t* ring, int ch)
{
    const uint8_t* const* data = *reinterpret_cast<const uint8_t* const* const*>(ring);
    uint32_t cap = *reinterpret_cast<const uint32_t*>(ring + 8), first = *reinterpret_cast<const uint32_t*>(ring + 0xc),
             n = *reinterpret_cast<const uint32_t*>(ring + 0x10);
    if (!n || !data || !cap || n > 1000000) return;
    g_ring_bytes[ch] += 4; // the message count
    for (uint32_t i = 0; i < n; i++) {
        uint8_t* msg = const_cast<uint8_t*>(data[(first + i) % cap]);
        if (!msg) continue;
        uint32_t type = *reinterpret_cast<const uint32_t*>(msg + 8);
        if (!g_type_vtable[ch][type & 0xff]) g_type_vtable[ch][type & 0xff] = *reinterpret_cast<const uintptr_t*>(msg);
        bool truncated = false;
        int64_t b = written(msg, truncated);
        if (b < 0) {
            g_failed++;
            continue;
        }
        g_truncated += truncated;
        TypeSum& t = g_type[ch][type & 0xff];
        t.bytes += uint64_t(b) + 4;
        t.count++;
        g_ring_bytes[ch] += uint64_t(b) + 4;
    }
}

bool measure_safe(const uint8_t* session, uint32_t& players)
{
    __try {
        const uint8_t* const* data = *reinterpret_cast<const uint8_t* const* const*>(session + g_players_off);
        uint32_t cap = *reinterpret_cast<const uint32_t*>(session + g_players_off + 8),
                 first = *reinterpret_cast<const uint32_t*>(session + g_players_off + 0xc),
                 n = *reinterpret_cast<const uint32_t*>(session + g_players_off + 0x10);
        if (!data || !cap || n > 256) return false;
        players = 0;
        for (uint32_t i = 0; i < n; i++) {
            const uint8_t* p = data[(first + i) % cap];
            if (!p || p[g_local_off]) continue; // this PC's own player: its messages aren't sent
            players++;
            for (int ch = 0; ch < kChannels; ch++)
                if (g_ring_off[ch]) measure_ring(p + g_ring_off[ch], ch);
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void maybe_log()
{
    DWORD now = GetTickCount();
    if (!g_last_log) g_last_log = now;
    if (now - g_last_log < kEveryMs) return;
    double secs = (now - g_last_log) / 1000.0;
    g_last_log = now;
    if (g_ring_bytes[0] + g_ring_bytes[1] + g_ring_bytes[2] > 0 && g_players) {
        char top[1000];
        int used = 0;
        top[0] = 0;
        for (int ch = 0; ch < kChannels; ch++) {
            if (!g_ring_off[ch]) continue;
            int order[256];
            for (int i = 0; i < 256; i++) order[i] = i;
            std::sort(order, order + 256, [&](int a, int b) { return g_type[ch][a].bytes > g_type[ch][b].bytes; });
            used += snprintf(top + used, sizeof top - used, " | channel %d:", ch);
            for (int k = 0; k < 6 && g_type[ch][order[k]].bytes; k++) {
                const TypeSum& t = g_type[ch][order[k]];
                char name[64] = "?";
                if (g_type_vtable[ch][order[k]] && !net_rtti_name(g_type_vtable[ch][order[k]], name, sizeof name)) snprintf(name, sizeof name, "?");
                used += snprintf(top + used, sizeof top - used, " 0x%x %s %.1f KB/s (%.0f/s, %.0f B each)", order[k], name,
                                 t.bytes / 1024.0 / secs, t.count / secs, double(t.bytes) / double(t.count));
                if (used >= int(sizeof top) - 1) break;
            }
        }
        swlog("tick bytes 5s: %u player(s); channel 0 %.1f KB/s (%.0f B per tick per player), channel 1 %.1f KB/s, "
              "transform stream %.1f KB/s; %llu messages over the scratch, %llu unreadable%s",
              g_players, g_ring_bytes[0] / 1024.0 / secs, g_ticks ? double(g_ring_bytes[0]) / double(g_ticks) / g_players : 0.0,
              g_ring_bytes[1] / 1024.0 / secs, g_ring_bytes[2] / 1024.0 / secs, static_cast<unsigned long long>(g_truncated),
              static_cast<unsigned long long>(g_failed), top);
    }
    memset(g_type, 0, sizeof g_type);
    memset(g_ring_bytes, 0, sizeof g_ring_bytes);
    g_ticks = g_truncated = g_failed = 0;
    g_players = 0;
}

void __fastcall send_detour(void* session)
{
    if (!g_scratch) g_scratch = static_cast<uint8_t*>(VirtualAlloc(nullptr, kScratchBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    uint32_t players = 0;
    if (g_scratch && session && measure_safe(static_cast<const uint8_t*>(session), players)) {
        g_players = std::max(g_players, players);
        g_ticks++;
    }
    g_orig(session);
    maybe_log();
}

// The ring the send function serializes after the events ring (1.15.28: the vehicle transform stream), from its code:
// `lea rcx, [rbx + ring]` per ring, the third one a ring's size after the events ring. 0 when it isn't there (older
// builds send two rings).
size_t stream_ring(uintptr_t send)
{
    uintptr_t begin = 0, end = 0;
    if (!native_function_bounds(send, &begin, &end) || begin != send || end - begin > 0x2000) return 0;
    const size_t ticks = g_ring_off[0], events = g_ring_off[1], want = events + (events - ticks);
    const uint8_t* p = reinterpret_cast<const uint8_t*>(begin);
    bool saw_ticks = false, saw_events = false, saw_stream = false;
    for (size_t i = 0; i + 7 <= end - begin; ++i) {
        if (p[i] != 0x48 || p[i + 1] != 0x8d || p[i + 2] != 0x8b) continue; // lea rcx, [rbx + disp32]
        uint32_t d;
        memcpy(&d, p + i + 3, 4);
        saw_ticks |= d == ticks;
        saw_events |= d == events;
        saw_stream |= d == want;
    }
    return saw_ticks && saw_events && saw_stream ? want : 0;
}

bool install()
{
    if (!GetPrivateProfileIntW(L"capture",L"enabled",0,settings_ini()) && !GetPrivateProfileIntW(L"measure", L"tick_bytes", 1, settings_ini())) {
        swlog("tick bytes: off in settings.ini");
        return true;
    }
    g_players_off = game_field("session", kPlayers);
    g_local_off = game_field("player", kPlayerLocal);
    g_ring_off[0] = game_field("player", kRingTicks);
    g_ring_off[1] = game_field("player", kRingEvents);
    g_ring_off[2] = 0;
    const uintptr_t send = game_live(kHostSend);
    if (!g_players_off || !g_local_off || !g_ring_off[0] || !g_ring_off[1] || !send) {
        swlog("tick bytes: off (the players' message rings aren't known on this build)");
        return false;
    }
    g_ring_off[2] = stream_ring(send);
    if (!hook_game(kHostSend, reinterpret_cast<void*>(&send_detour), reinterpret_cast<void**>(&g_orig))) return false;
    swlog("tick bytes: on (host: what each player is sent per tick, by message type%s; \"tick bytes 5s\" lines)",
          g_ring_off[2] ? ", the vehicle transform stream on its own" : "");
    return true;
}

HookRegistrar reg{{"tick bytes", /*needs_known_build=*/true, &install}};

} // namespace
