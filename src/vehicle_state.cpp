// Vehicle state: a block that doesn't fit the vehicle is not applied.
//
// The host sends each vehicle's live state (damage, tanks, items, switches...) as one packed block without names or
// lengths; the player's game reads it by its own copy's systems, compartments and parts. If the two differ by a single
// byte, everything after that place is read from the wrong bytes: an inventory then holds item type 1065353216 and the
// game crashes drawing or updating it. The changes sent afterwards are made against the previous block, and the game
// makes them as if a vehicle's block never changed its length: a longer or shorter one arrives shifted, and from then
// on the player's game throws every later block of that vehicle away, so the wrong values stay.
//
// Player: the game's own writer run on the player's copy gives the length that copy reads. A block of another length,
// or changes made against a block of another length, is left out; the vehicle keeps the state it arrived with (that
// part is sent by name and can't shift). The first block after a change of length on a host without this mod still has
// the player's length: one whose contents moved is left out once; the next changes show which length it really had.
// Host: when a vehicle's block changed its length, the players get changes that every game throws away as a whole,
// with or without this mod: they keep the last good state instead of a shifted one.
//
// Settings (settings.ini, [net]): vehicle_state_check (1; 0 = the game's own; 2 = only report, apply as the game does);
// vehicle_state_log (0; 1 = also log each vehicle's first block that fits).

#include "vehicle_state.h"

#include "game.h"
#include "hooks.h"
#include "log.h"
#include "resolve.h"
#include "sdk.h"

#include <windows.h>
#include <intrin.h>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <unordered_map>

namespace {

using namespace vehicle_state;

constexpr uintptr_t kVehicleState = 0x1404c5030; // (vehicle, context, archive, element): reads or writes one block
constexpr uintptr_t kMakeChanges = 0x14021abb0;  // (old block, new block, changes out)
constexpr uintptr_t kApplyChanges = 0x14021add0; // (old block, changes, new block out)
constexpr uintptr_t kSendState = 0x1405dfc60;    // host, every tick: one vehicle's changes to the players near it
constexpr uintptr_t kRequests = 0x140851630;     // host: a player's requests (a vehicle's first state among them)

struct Block {
    uint8_t* data;
    uint32_t size;
};
static_assert(sizeof(Block) == 0x10 && offsetof(Block, size) == 8);

struct Archive;
struct Stream {
    Archive* owner;
    uint8_t* at;
    uint32_t left;
    uint8_t writing;
};
static_assert(offsetof(Stream, left) == 0x10 && offsetof(Stream, writing) == 0x14);
struct Archive {
    uint8_t* data;
    uint32_t size;
    Stream* stream;
    void* document;
    uint32_t kind; // 0 text, 1 packed
    uint8_t writing;
};
static_assert(offsetof(Archive, stream) == 0x10 && offsetof(Archive, kind) == 0x20 && offsetof(Archive, writing) == 0x24);
struct Context {
    void* definitions;
    void* owner;
    uint32_t parts; // what to read or write: 4 = the live state
};
static_assert(offsetof(Context, parts) == 0x10);
constexpr uint32_t kLiveState = 4;

struct Entry {
    uint32_t reserved, id;
    void* vehicle;
    uint32_t state, pad;
    void* task;
    Block block;
};
static_assert(offsetof(Entry, id) == 4 && offsetof(Entry, vehicle) == 8 && offsetof(Entry, block) == 0x20);

using State_t = void(__fastcall*)(void* vehicle, const Context* context, Archive* archive, void* element);
using Changes_t = void(__fastcall*)(Block* base, Block* block, Block* out);
State_t g_state = nullptr;
Changes_t g_make = nullptr, g_apply = nullptr;
uintptr_t g_send_state = 0, g_requests = 0;
int g_mode = 1;
bool g_log_fits = false;

// The last changes this thread applied, for the state read that follows them in the same call.
struct Applied {
    const Entry* entry = nullptr;
    uint32_t base = 0;
    Cover changes;
};
thread_local Applied tl_applied;

std::mutex g_lock; // the scratch buffer, the map and the counters
uint8_t* g_scratch = nullptr;
std::unordered_map<uint32_t, uint32_t> g_refused; // vehicle id -> blocks left out
std::unordered_map<uint32_t, uint32_t> g_fitted;  // with vehicle_state_log: vehicle id -> length logged
std::unordered_map<const void*, uint32_t> g_waiting; // vehicle -> its id: the last block was left out as moved
uint64_t g_checked = 0, g_left_out = 0, g_empty = 0, g_moved = 0, g_confirmed = 0;
double g_ms = 0, g_ms_max = 0, g_tick_ms = 0;
ULONGLONG g_report = 0;
std::atomic<uint32_t> g_resized{0};

double now_ms()
{
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return static_cast<double>(c.QuadPart) * g_tick_ms;
}

// How long the block of this copy of the vehicle is: the game's own writer, into a scratch buffer of the size the game
// uses itself. 0 = not known.
uint32_t needed_size(void* vehicle, const Context* context)
{
    if (!g_scratch) {
        g_scratch = static_cast<uint8_t*>(VirtualAlloc(nullptr, kMaxBlock, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
        if (!g_scratch) return 0;
    }
    Archive archive{g_scratch, kMaxBlock, nullptr, nullptr, 1, 1};
    Stream stream{&archive, g_scratch, kMaxBlock, 1};
    archive.stream = &stream;
    g_state(vehicle, context, &archive, nullptr);
    // A block that filled the buffer was cut off: its length isn't known.
    return stream.left < 64 ? 0 : kMaxBlock - stream.left;
}

void report()
{
    const ULONGLONG now = GetTickCount64();
    if (now - g_report < 60000) return;
    g_report = now;
    if (g_checked)
        swlog("vehicle state 60s: %llu blocks checked (%.3f ms each, longest %.2f), %llu left out, %llu empty (thrown away "
              "by the game), %llu moved (%llu confirmed by the next), %zu vehicles keep the state they arrived with",
              static_cast<unsigned long long>(g_checked), g_ms / double(g_checked), g_ms_max,
              static_cast<unsigned long long>(g_left_out), static_cast<unsigned long long>(g_empty),
              static_cast<unsigned long long>(g_moved), static_cast<unsigned long long>(g_confirmed), g_refused.size());
    g_checked = g_left_out = g_empty = g_moved = g_confirmed = 0;
    g_ms = g_ms_max = 0;
}

// Player: true = the block fits, read it.
bool block_fits(void* vehicle, const Context* context, const Archive* archive, const Applied& applied)
{
    std::lock_guard lock(g_lock);
    const bool known = applied.entry && applied.entry->vehicle == vehicle;
    const uint32_t block = archive->stream->left;
    const double start = now_ms();
    const uint32_t needed = block ? needed_size(vehicle, context) : 0;
    Verdict v = block && !needed ? Verdict::fits : judge(known ? &applied.changes : nullptr, applied.base, block, needed);
    // The entry still holds the block before this one: the game replaces it after the read.
    const auto wait = g_waiting.find(vehicle);
    const bool waited = wait != g_waiting.end() && known && wait->second == applied.entry->id;
    if (wait != g_waiting.end()) g_waiting.erase(wait);
    int32_t by = 0;
    if (v == Verdict::fits && known && applied.base == block && applied.entry->block.size == block && applied.entry->block.data) {
        if (waited)
            g_confirmed++; // these changes cover the whole last block: its length was right, so nothing had moved
        else if ((by = moved_by(applied.entry->block.data, archive->stream->at, block)) != 0) {
            if (g_waiting.size() > 4096) g_waiting.clear();
            g_waiting[vehicle] = applied.entry->id;
            g_moved++;
            if (g_mode == 2 || g_moved <= 3)
                swlog("vehicle state: vehicle %u: a block of %u bytes whose contents %s%s", applied.entry->id, block,
                      by == kManyChanged ? "changed all over" : "moved", g_mode == 2 ? "; only reported" : ": left out until the next");
            v = Verdict::moved;
        }
    }
    const double took = now_ms() - start;
    g_checked++;
    g_ms += took;
    if (took > g_ms_max) g_ms_max = took;
    if (v != Verdict::fits && v != Verdict::moved) {
        (v == Verdict::nothing ? g_empty : g_left_out)++;
        const uint32_t id = known ? applied.entry->id : 0;
        if (g_refused.size() > 4096) g_refused.clear();
        if (g_refused[id]++ == 0)
            swlog("vehicle state: vehicle %u: %s (block %u bytes, this copy reads %u; changes cover %llu of %u)%s", id,
                  v == Verdict::nothing      ? "the changes don't fit the block it has"
                  : v == Verdict::other_base ? "the changes were made against a block of another length"
                                             : "the host's block has another length",
                  block, needed ? needed : needed_size(vehicle, context),
                  static_cast<unsigned long long>(known ? applied.changes.bytes : 0), known ? applied.base : 0,
                  g_mode == 2 ? "; only reported" : ": left out, it keeps the state it has");
    }
    if (g_log_fits && v == Verdict::fits && known && needed && g_fitted.emplace(applied.entry->id, block).second)
        swlog("vehicle state: fits: vehicle %u, %u bytes", applied.entry->id, block);
    report();
    return v == Verdict::fits || v == Verdict::nothing || g_mode == 2;
}

void __fastcall state_detour(void* vehicle, const Context* context, Archive* archive, void* element)
{
    if (archive && archive->kind == 1 && !archive->writing && context && (context->parts & kLiveState) && vehicle &&
        archive->stream && !archive->stream->writing) {
        const Applied applied = tl_applied;
        tl_applied = {};
        if (!block_fits(vehicle, context, archive, applied)) return;
    }
    g_state(vehicle, context, archive, element);
}

void __fastcall apply_detour(Block* base, Block* changes, Block* out)
{
    if (base && changes) {
        tl_applied.entry = reinterpret_cast<const Entry*>(reinterpret_cast<const uint8_t*>(base) - offsetof(Entry, block));
        tl_applied.base = base->size;
        tl_applied.changes = cover(changes->data, changes->size);
    }
    g_apply(base, changes, out);
}

// Start of the game function a return address is in (a split function's later pieces lead back to its first one).
uintptr_t function_start(uintptr_t at)
{
    DWORD64 image = 0;
    const auto* fn = RtlLookupFunctionEntry(at, &image, nullptr);
    for (int i = 0; fn && i < 32; ++i) {
        const auto* info = reinterpret_cast<const uint8_t*>(image + fn->UnwindData);
        if (!((info[0] >> 3) & UNW_FLAG_CHAININFO)) return static_cast<uintptr_t>(image + fn->BeginAddress);
        fn = reinterpret_cast<const RUNTIME_FUNCTION*>(info + 4 + ((info[2] + 1u) & ~1u) * 2);
    }
    return 0;
}

// Host. The same function makes the changes of map tiles, whose blocks may differ in length by design: only the
// vehicle callers count.
void __fastcall make_detour(Block* base, Block* block, Block* out)
{
    if (base && block && base->size && base->size != block->size && base->size < kMaxBlock) {
        const uintptr_t caller = function_start(reinterpret_cast<uintptr_t>(_ReturnAddress()));
        if (caller && (caller == g_send_state || caller == g_requests)) {
            const uint32_t n = ++g_resized;
            if (n <= 20 || n % 100 == 0)
                swlog("vehicle state: a vehicle's block went from %u to %u bytes: players keep its last good state (%u so far)%s",
                      base->size, block->size, n, g_mode == 2 ? "; only reported" : "");
            if (g_mode == 1) {
                // "Keep" one byte more than the players have: their game throws the block away as a whole.
                std::lock_guard lock(g_lock);
                if (!g_scratch)
                    g_scratch = static_cast<uint8_t*>(
                        VirtualAlloc(nullptr, kMaxBlock, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
                if (g_scratch) {
                    Block same{g_scratch, base->size + 1};
                    g_make(&same, &same, out);
                    return;
                }
            }
        }
    }
    g_make(base, block, out);
}

bool install()
{
    g_mode = static_cast<int>(GetPrivateProfileIntW(L"net", L"vehicle_state_check", 1, settings_ini()));
    if (g_mode <= 0) {
        swlog("vehicle state: off in settings.ini");
        return true;
    }
    if (g_mode > 2) g_mode = 1;
    g_log_fits = GetPrivateProfileIntW(L"net", L"vehicle_state_log", 0, settings_ini()) != 0;
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    g_tick_ms = 1000.0 / static_cast<double>(f.QuadPart);
    g_send_state = game_live(kSendState);
    g_requests = game_live(kRequests);
    const bool host = g_send_state && g_requests &&
                      hook_game(kMakeChanges, reinterpret_cast<void*>(&make_detour), reinterpret_cast<void**>(&g_make));
    bool player = true;
    if (!dedicated_server())
        player = hook_game(kApplyChanges, reinterpret_cast<void*>(&apply_detour), reinterpret_cast<void**>(&g_apply)) &&
                 hook_game_wrap(kVehicleState, reinterpret_cast<void*>(&state_detour), reinterpret_cast<void**>(&g_state));
    swlog("vehicle state: as a host %s, as a player %s%s", host ? "on" : "OFF",
          dedicated_server() ? "not needed" : player ? "on" : "OFF", g_mode == 2 ? " (only reports)" : "");
    return host && player;
}

HookRegistrar reg{{"vehicle state", /*needs_known_build=*/false, &install}};

} // namespace
