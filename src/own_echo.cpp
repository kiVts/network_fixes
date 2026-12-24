
#include "hooks.h"
#include "log.h"
#include "sdk.h"
#include "game.h"

#include <windows.h>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <initializer_list>

namespace {

constexpr uintptr_t kTickMessages = 0x14085aeb0;
constexpr size_t kScanBytes = 0xA000;
constexpr size_t kCharSeat = 0x2100, kCharOther = 0x2168;
constexpr size_t kGameNoInputA = 0x358, kGameNoInputB = 0x35c; // the sender's two skip flags (dwords)
constexpr size_t kCharMove = 0x23e0, kCharLookCopy = 0x23e8, kCharLook = 0x2400; // the three copies' fields
constexpr size_t kCharButtons = 0x23b0, kCharFlags = 0x23f0;                     // the seated copy's (with the looks)
constexpr size_t kRecButtons = 0x1a10, kRecLook = 0x1a48, kRecFlags = 0x1a50;
size_t g_char_seat = kCharSeat, g_char_other = kCharOther;
size_t g_no_input[2] = {kGameNoInputA, kGameNoInputB};
size_t g_fields[3] = {kCharMove, kCharLookCopy, kCharLook}; // move, look (input copy), look
const uint8_t kHelperBytes[] = {0x8b, 0x02, 0x89, 0x01, 0x8b, 0x42, 0x04, 0x89, 0x41, 0x04, 0x48, 0x8b, 0xc1, 0xc3};

using Copy_t = void*(__fastcall*)(uint8_t* dst, const uint8_t* src);
using Messages_t = uint64_t(__fastcall*)(void*, void*, void*, void*, void*, void*);
Copy_t g_copy = nullptr;
Messages_t g_messages = nullptr;
thread_local const uint8_t* tl_game = nullptr; // the handler's `this` while it runs
thread_local const uint8_t* tl_own = nullptr;  // this player's own character while it runs
std::atomic<uint64_t> g_skipped{0}, g_applied{0};
std::atomic<uint64_t> g_last_log{0};
std::atomic<uint64_t> g_seated_writes{0};

// 1 = the player's own walking character (skip), 0 = apply, -1 = unreadable (apply)
int own_walking(const uint8_t* ch)
{
    __try {
        const uint8_t* g = tl_game;
        if (!g || *reinterpret_cast<const int*>(g + g_no_input[0]) || *reinterpret_cast<const int*>(g + g_no_input[1]))
            return 0; // the sender didn't write the character's input locally: the echo is its source
        return ch == tl_own && !*reinterpret_cast<void* const*>(ch + g_char_seat) && !*reinterpret_cast<void* const*>(ch + g_char_other);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return -1;
    }
}

void maybe_log()
{
    uint64_t now = GetTickCount64(), last = g_last_log.load(std::memory_order_relaxed);
    if (!last) {
        g_last_log.compare_exchange_strong(last, now);
        return;
    }
    if (now - last < 30000 || !g_last_log.compare_exchange_strong(last, now)) return;
    uint64_t s = g_skipped.exchange(0), a = g_applied.exchange(0), w = g_seated_writes.exchange(0);
    if (s || a || w)
        swlog("own echo 30s: %llu echoes of this player's own move / look not applied (walking), %llu applied (other players, seated); "
              "%llu ticks with this player's seated look / buttons from its own input",
              (unsigned long long)s / 3, (unsigned long long)a / 3, (unsigned long long)w);
}

template <int F> void* __fastcall copy_detour(uint8_t* dst, const uint8_t* src)
{
    if (own_walking(dst - g_fields[F]) == 1) {
        g_skipped.fetch_add(1, std::memory_order_relaxed);
        if (F == 2) maybe_log();
        return dst; // the helper returns its destination
    }
    g_applied.fetch_add(1, std::memory_order_relaxed);
    if (F == 2) maybe_log();
    return g_copy(dst, src);
}

bool g_seat_look = true;
const volatile uint8_t* g_is_host = nullptr;
constexpr uintptr_t kIsHost = 0x140ceb6ff;
constexpr size_t kGameWorld = 0xce190, kCtxPlayers = 0x1d8, kCtxLocalPeer = 0x338, kPlayerPeer = 0x80, kPlayerObj = 0x98,
                 kObjChar = 0x90;
size_t g_game_world = kGameWorld, g_ctx_players = kCtxPlayers, g_ctx_peer = kCtxLocalPeer; // running build (install)
size_t g_player_peer = kPlayerPeer, g_player_obj = kPlayerObj; // the player record's (game_field "player"; 1.15.28 grew it)
// The seated copy: character field <- input record (world) field, bytes (running build's, set at install).
struct SeatCopy {
    size_t ch, rec, bytes;
};
SeatCopy g_seat_copy[4] = {{kCharButtons, kRecButtons, 16}, {kCharLookCopy, kRecLook, 8}, {kCharFlags, kRecFlags, 5},
                           {kCharLook, kRecLook, 8}};

bool g_seat_ready = false; // installed, with the seat's look and buttons
bool g_keys_elsewhere = false; // local_first.cpp writes the seat's buttons

// this player's own character: the local peer's entry in the handler's player ring (see the top), or null
uint8_t* own_character(const uint8_t* ctx)
{
    __try {
        if (!ctx) return nullptr;
        uint16_t peer = *reinterpret_cast<const uint16_t*>(ctx + g_ctx_peer);
        uint8_t* const* ring = *reinterpret_cast<uint8_t* const* const*>(ctx + g_ctx_players);
        uint32_t cap = *reinterpret_cast<const uint32_t*>(ctx + g_ctx_players + 8), head = *reinterpret_cast<const uint32_t*>(ctx + g_ctx_players + 12),
                 count = *reinterpret_cast<const uint32_t*>(ctx + g_ctx_players + 16);
        if (!ring || !cap || count > 256) return nullptr;
        for (uint32_t i = 0; i < count; i++) {
            const uint8_t* pl = ring[(head + i) % cap];
            if (!pl || *reinterpret_cast<const uint16_t*>(pl + g_player_peer) != peer) continue;
            const uint8_t* obj = *reinterpret_cast<uint8_t* const*>(pl + g_player_obj);
            uint8_t* const* h = obj ? *reinterpret_cast<uint8_t* const* const*>(obj + kObjChar) : nullptr;
            return h ? *h : nullptr;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return nullptr;
}

// the local seated character's buttons / look / flags from the input record (see the top)
void write_seated(const uint8_t* game, uint8_t* ch)
{
    __try {
        if (*reinterpret_cast<const int*>(game + g_no_input[0]) || *reinterpret_cast<const int*>(game + g_no_input[1]))
            return;
        const uint8_t* rec = *reinterpret_cast<uint8_t* const*>(game + g_game_world);
        if (!rec || !*reinterpret_cast<void* const*>(ch + g_char_seat)) return; // walking: the sender wrote it already
        for (const SeatCopy& c : g_seat_copy) // buttons, look (input copy), flags, look
            if (&c != g_seat_copy || !g_keys_elsewhere) memcpy(ch + c.ch, rec + c.rec, c.bytes);
        g_seated_writes.fetch_add(1, std::memory_order_relaxed);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

uint64_t __fastcall messages_detour(void* game, void* a2, void* a3, void* a4, void* a5, void* a6)
{
    const uint8_t *prev = tl_game, *prev_own = tl_own;
    tl_game = static_cast<const uint8_t*>(game);
    tl_own = own_character(static_cast<const uint8_t*>(a3));
    uint64_t r = g_messages(game, a2, a3, a4, a5, a6);
    tl_game = prev;
    tl_own = prev_own;
    if (g_seat_look && g_is_host && *g_is_host == 0 && game)
        if (uint8_t* ch = own_character(static_cast<const uint8_t*>(a3))) write_seated(static_cast<const uint8_t*>(game), ch);
    maybe_log();
    return r;
}

uint8_t* alloc_near(uintptr_t target, size_t size)
{
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    uintptr_t gran = si.dwAllocationGranularity;
    for (uintptr_t d = gran; d < 0x70000000; d += gran)
        for (uintptr_t a : {target - d, target + d}) {
            a &= ~(gran - 1);
            if (void* m = VirtualAlloc(reinterpret_cast<void*>(a), size, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE))
                return static_cast<uint8_t*>(m);
        }
    return nullptr;
}

uint8_t* find_site(uint8_t* from, uint8_t* end, uint32_t field, uint8_t src_disp)
{
    uint8_t r12[13] = {0x48, 0x8D, 0x88, 0, 0, 0, 0, 0x49, 0x8D, 0x54, 0x24, src_disp, 0xE8};
    uint8_t r13[12] = {0x48, 0x8D, 0x88, 0, 0, 0, 0, 0x49, 0x8D, 0x55, src_disp, 0xE8};
    memcpy(r12 + 3, &field, 4);
    memcpy(r13 + 3, &field, 4);
    for (uint8_t* p = from; p + sizeof r12 + 4 <= end; p++) {
        if (!memcmp(p, r12, sizeof r12)) return p + sizeof r12 - 1;
        if (!memcmp(p, r13, sizeof r13)) return p + sizeof r13 - 1;
    }
    return nullptr;
}

uint8_t* call_target(uint8_t* call)
{
    int32_t rel;
    memcpy(&rel, call + 1, 4);
    return call + 5 + rel;
}

bool install()
{
    if (!GetPrivateProfileIntW(L"input", L"skip_own_echo", 1, settings_ini())) {
        swlog("own echo: off in settings.ini");
        return true;
    }
    g_seat_look = GetPrivateProfileIntW(L"input", L"local_seat_look", 1, settings_ini()) != 0;
    g_is_host = game_ptr<const volatile uint8_t*>(kIsHost);
    g_char_seat = game_field("character", kCharSeat);
    g_char_other = game_field("character", kCharOther);
    g_no_input[0] = game_field("game", kGameNoInputA);
    g_no_input[1] = game_field("game", kGameNoInputB);
    g_fields[0] = game_field("character", kCharMove);
    g_fields[1] = game_field("character", kCharLookCopy);
    g_fields[2] = game_field("character", kCharLook);
    const size_t buttons = game_field("character", kCharButtons), flags = game_field("character", kCharFlags);
    const size_t rec_buttons = game_field("simulation", kRecButtons), rec_look = game_field("simulation", kRecLook),
                 rec_flags = game_field("simulation", kRecFlags);
    g_seat_copy[0] = {buttons, rec_buttons, 16};
    g_seat_copy[1] = {g_fields[1], rec_look, 8};
    g_seat_copy[2] = {flags, rec_flags, 5};
    g_seat_copy[3] = {g_fields[2], rec_look, 8};
    g_game_world = game_field("game", kGameWorld);
    g_ctx_players = game_field("session", kCtxPlayers);
    g_ctx_peer = game_field("session", kCtxLocalPeer);
    g_player_peer = game_field("player", kPlayerPeer);
    g_player_obj = game_field("player", kPlayerObj);
    bool fields = g_char_seat && g_char_other && g_no_input[0] && g_no_input[1] && g_game_world && g_ctx_players && g_ctx_peer &&
                  g_player_peer && g_player_obj;
    for (size_t f : g_fields) fields = fields && f;
    for (const SeatCopy& c : g_seat_copy) fields = fields && c.ch && c.rec;
    if (!fields) {
        swlog("own echo: off (a character, session or game field it uses isn't known on this build)");
        return true;
    }
    auto* fn = reinterpret_cast<uint8_t*>(game_live(kTickMessages));
    if (!fn) return false;
    uint8_t* end = fn + kScanBytes;
    uint8_t* sites[3];
    sites[0] = find_site(fn, end, uint32_t(g_fields[0]), 0x14);
    sites[1] = sites[0] ? find_site(sites[0], sites[0] + 0x40, uint32_t(g_fields[1]), 0x1c) : nullptr;
    sites[2] = sites[1] ? find_site(sites[1], sites[1] + 0x40, uint32_t(g_fields[2]), 0x1c) : nullptr;
    if (!sites[2] || find_site(sites[0] + 1, end, uint32_t(g_fields[0]), 0x14)) {
        swlog("own echo: set_input_move's copies not found (or not unique) in the tick-message handler; off");
        return true;
    }
    uint8_t* helper = call_target(sites[0]);
    if (call_target(sites[1]) != helper || call_target(sites[2]) != helper || memcmp(helper, kHelperBytes, sizeof kHelperBytes)) {
        swlog("own echo: the copies don't call the expected 2-float copy; off");
        return true;
    }
    g_copy = reinterpret_cast<Copy_t>(helper);
    uint8_t* stubs = alloc_near(reinterpret_cast<uintptr_t>(fn), 64);
    if (!stubs) {
        swlog("own echo: no memory within 2 GB of the game; off");
        return true;
    }
    void* detours[3] = {reinterpret_cast<void*>(&copy_detour<0>), reinterpret_cast<void*>(&copy_detour<1>),
                        reinterpret_cast<void*>(&copy_detour<2>)};
    for (int i = 0; i < 3; i++) {
        uint8_t* s = stubs + i * 16;
        const uint8_t jmp[] = {0xFF, 0x25, 0, 0, 0, 0};
        memcpy(s, jmp, 6);
        memcpy(s + 6, &detours[i], 8);
    }
    FlushInstructionCache(GetCurrentProcess(), stubs, 48);
    for (int i = 0; i < 3; i++) {
        int64_t rel = reinterpret_cast<int64_t>(stubs + i * 16) - reinterpret_cast<int64_t>(sites[i] + 5);
        if (rel != int32_t(rel)) {
            swlog("own echo: stub out of reach; off");
            return true;
        }
    }
    if (!hook_game(kTickMessages, reinterpret_cast<void*>(&messages_detour), reinterpret_cast<void**>(&g_messages))) return false;
    for (int i = 0; i < 3; i++) {
        int32_t r32 = int32_t(reinterpret_cast<int64_t>(stubs + i * 16) - reinterpret_cast<int64_t>(sites[i] + 5));
        DWORD old;
        if (!VirtualProtect(sites[i] + 1, 4, PAGE_EXECUTE_READWRITE, &old)) return false;
        memcpy(sites[i] + 1, &r32, 4); // mod init: before the game's loop runs
        VirtualProtect(sites[i] + 1, 4, old, &old);
        FlushInstructionCache(GetCurrentProcess(), sites[i], 5);
    }
    g_seat_ready = g_seat_look;
    swlog("own echo: on (the host's echo of this player's own set_input_move no longer overwrites its walking move / look; seated look / buttons / touch from its own input; "
          "\"own echo 30s\" lines)");
    return true;
}

HookRegistrar reg{{"own input echo", /*needs_known_build=*/true, &install, HookSide::client}};

} // namespace

// For local_first.cpp. The seat this player's own character is in (null: none, or this part is off) and where the
// character's 16 bytes of held buttons are, and those the game itself holds as pressed. true: the game takes this player's
// input now (not in a menu).
bool net_own_seat(const void* game, const void* ctx, const void** seat, uint8_t** buttons, const uint8_t** pressed)
{
    *seat = nullptr;
    *pressed = nullptr;
    if (!g_seat_ready) return false;
    __try {
        const auto* g = static_cast<const uint8_t*>(game);
        uint8_t* ch = g ? own_character(static_cast<const uint8_t*>(ctx)) : nullptr;
        if (!ch) return false;
        *seat = *reinterpret_cast<void* const*>(ch + g_char_seat);
        *buttons = ch + g_seat_copy[0].ch;
        if (const auto* record = *reinterpret_cast<const uint8_t* const*>(g + g_game_world)) *pressed = record + g_seat_copy[0].rec;
        return *seat && !*reinterpret_cast<const int*>(g + g_no_input[0]) && !*reinterpret_cast<const int*>(g + g_no_input[1]);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
// local_first.cpp has the seat's buttons from here on (true), or gives them back.
void net_seat_keys_elsewhere(bool on) { g_keys_elsewhere = on; }
