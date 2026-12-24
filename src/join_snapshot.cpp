
#include "game.h"
#include "hooks.h"
#include "log.h"
#include "sdk.h"

#include "join_buffer.h"

#include <windows.h>
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <string>

namespace {

constexpr uintptr_t kSnapshot = 0x14084e6e0;    // (game, session, player): the joiner's world snapshot
constexpr uintptr_t kObjectWrite = 0x140923170; // (object, Buf* out): one object through a streaming holder
constexpr uintptr_t kOnPlayerJoin = 0x1405b8750; // (script, steam id, name, peer id, admin, auth): one addon script
constexpr uintptr_t kHolderWrite = 0x140942bd0; // (holder, &version, document or 0, -, object)
constexpr uintptr_t kText = 0x1401f2e70;        // (holder, Buf* out): the written bytes into the caller's buffer
constexpr uintptr_t kDocReset = 0x1408d03d0;    // (&document, 0)
constexpr uintptr_t kNew = 0x140958c28, kSizedDelete = 0x14095881c, kAlignedMalloc = 0x1409b2d6c, kAlignedFree = 0x1409b2d50;

using U = uint64_t;
using Snapshot_t = void(__fastcall*)(U, U, U);
using ObjectWrite_t = void(__fastcall*)(U, join_buffer::Buf*);
using OnPlayerJoin_t = U(__fastcall*)(U, U, U, U, U, U);
Snapshot_t o_snapshot = nullptr;
ObjectWrite_t o_object = nullptr;
OnPlayerJoin_t o_onjoin = nullptr;

constexpr uint8_t kObjectWriteHead[] = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x74, 0x24, 0x10, 0x55, 0x57, 0x41, 0x56, 0x48, 0x8B, 0xEC, 0x48, 0x83,
    0xEC, 0x60, 0x48, 0x8B, 0xFA, 0x48, 0x8B, 0xF1, 0xC7, 0x45, 0x30, 0x05, 0x00, 0x00, 0x00, 0x45, 0x33, 0xF6, 0x4C,
    0x89, 0x75, 0xD0, 0x44, 0x89, 0x75, 0xD8, 0x4C, 0x89, 0x75, 0xE0, 0x4C, 0x89, 0x75, 0xE8, 0xC7, 0x45, 0xF0, 0x01,
    0x00, 0x00, 0x00, 0xC6, 0x45, 0xF4, 0x01, 0xBB, 0x00, 0x00, 0xF0, 0x00};
// ... and from the stream object on (found within kTailSearch bytes after the head)
constexpr uint8_t kObjectWriteTail[] = {
    0xB9, 0x18, 0x00, 0x00, 0x00, 0xE8, 0, 0, 0, 0, // new(0x18)
    0x48, 0x8B, 0xD8, 0x48, 0x89, 0x45, 0x38, 0x0F, 0xB6, 0x55, 0xF4, 0x48, 0x8D, 0x45, 0xD0, 0x48, 0x89, 0x03, 0x48,
    0x8B, 0x4D, 0xD0, 0x48, 0x89, 0x4B, 0x08, 0x8B, 0x4D, 0xD8, 0x89, 0x4B, 0x10, 0x88, 0x53, 0x14, 0x48, 0x8B, 0x4D,
    0xE0, 0x48, 0x85, 0xC9, 0x74, 0x0E, 0xBA, 0x18, 0x00, 0x00, 0x00, 0xE8, 0, 0, 0, 0, 0x4C, 0x89, 0x75, 0xE0, 0x48,
    0x89, 0x5D, 0xE0, 0x4D, 0x8B, 0xC6, 0x44, 0x39, 0x45, 0xF0, 0x4C, 0x0F, 0x44, 0x45, 0xE8, 0x48, 0x89, 0x74, 0x24,
    0x20, 0x48, 0x8D, 0x55, 0x30, 0x48, 0x8D, 0x4D, 0xD0, 0xE8, 0, 0, 0, 0, // holder write
    0x48, 0x8B, 0xD7, 0x48, 0x8D, 0x4D, 0xD0, 0xE8, 0, 0, 0, 0, // text
    0x90, 0x33, 0xD2, 0x48, 0x8D, 0x4D, 0xE8, 0xE8, 0, 0, 0, 0}; // document reset
constexpr size_t kTailSearch = 0x80;
constexpr size_t kTailNew = 5, kTailDelete = 0x3b, kTailWrite = 0x61, kTailText = 0x6d, kTailDocReset = 0x79;

bool code_matches(const uint8_t* at, const uint8_t* want, size_t n)
{
    __try {
        for (size_t i = 0; i < n; i++) {
            // a zero run of 4 after 0xE8 is a masked call displacement
            if (i >= 1 && want[i - 1] == 0xE8 && i + 4 <= n && !want[i] && !want[i + 1] && !want[i + 2] && !want[i + 3]) {
                i += 3;
                continue;
            }
            if (at[i] != want[i]) return false;
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// The call targets in the live writer must be the functions this part calls itself.
uintptr_t call_target(uintptr_t at) { return at + 5 + *reinterpret_cast<const int32_t*>(at + 1); }

join_buffer::Ops g_ops;
int g_mode = 0;
bool g_reuse_ok = false;          // install checks passed
uint64_t g_check_first = 1000, g_check_every = 200;
uint64_t g_writes = 0, g_checks = 0, g_mismatch = 0;
bool g_off = false;               // a check failed (or a writer replaced the buffer): off for the session
uint64_t g_snapshots = 0;
LARGE_INTEGER g_freq{};

double now_ms()
{
    LARGE_INTEGER q;
    QueryPerformanceCounter(&q);
    return double(q.QuadPart) * 1000.0 / double(g_freq.QuadPart);
}

// The current snapshot (update thread).
thread_local int tl_depth = 0;
thread_local bool tl_reuse = false;
thread_local join_buffer::Reuse* tl_buf = nullptr;
thread_local uint32_t tl_objects = 0, tl_checked = 0;
thread_local double tl_objects_ms = 0;
// Parts since join_parts_reset() (mp_watch: one host tick).
thread_local double tl_part_snapshot = 0, tl_part_objects = 0, tl_part_onjoin = 0;
thread_local uint32_t tl_part_objects_n = 0, tl_part_onjoin_n = 0, tl_part_snapshots = 0;

void free_buf(join_buffer::Buf& b)
{
    if (b.ptr && b.size) g_ops.afree(b.ptr);
    b = {};
}

void __fastcall object_detour(U object, join_buffer::Buf* out)
{
    if (!tl_depth) return o_object(object, out);
    const double t0 = now_ms();
    if (!tl_reuse || g_off) {
        o_object(object, out);
    } else {
        const uint64_t k = g_writes++;
        if (join_buffer::check_this(k, g_check_first, g_check_every)) {
            // The game's own write is what the joiner gets; ours is compared with it.
            o_object(object, out);
            join_buffer::Buf mine{};
            const bool wrote = tl_buf->write(object, &mine);
            const bool tail_zero = !tl_buf->buf || join_buffer::all_zero(tl_buf->buf, std::min<uint32_t>(tl_buf->size, 1u << 16));
            g_checks++, tl_checked++;
            if (!wrote || tl_buf->broken || !tail_zero || !join_buffer::same(*out, mine)) {
                g_mismatch++;
                g_off = true;
                swlog("join snapshot: object write %llu (object %p) differs from the game's own (%s: game %u bytes, reused %u); "
                      "the reused buffer is off for this session",
                      static_cast<unsigned long long>(k), reinterpret_cast<void*>(object),
                      !wrote ? "not written" : tl_buf->broken ? "the writer replaced the buffer" : !tail_zero ? "bytes left in the buffer" : "bytes differ",
                      out->size, mine.size);
            }
            free_buf(mine);
        } else if (!tl_buf->write(object, out)) {
            o_object(object, out);
        } else if (tl_buf->broken) {
            g_off = true;
            swlog("join snapshot: the object writer replaced its buffer; the reused buffer is off for this session");
        }
    }
    tl_objects++;
    tl_objects_ms += now_ms() - t0;
}

void __fastcall snapshot_detour(U game, U session, U player)
{
    if (tl_depth++) { // never nested in the game; just pass through
        o_snapshot(game, session, player);
        tl_depth--;
        return;
    }
    const uint64_t n = g_snapshots++;
    const bool reuse = g_reuse_ok && !g_off && (g_mode == 1 || (g_mode == 2 && (n & 1) == 0));
    join_buffer::Reuse buf;
    buf.ops = &g_ops;
    tl_buf = &buf;
    tl_reuse = reuse;
    tl_objects = tl_checked = 0;
    tl_objects_ms = 0;
    const double t0 = now_ms();
    o_snapshot(game, session, player);
    const double ms = now_ms() - t0;
    buf.release();
    tl_buf = nullptr;
    tl_reuse = false;
    tl_depth--;
    tl_part_snapshot += ms, tl_part_objects += tl_objects_ms, tl_part_objects_n += tl_objects, tl_part_snapshots++;
    swlog("join snapshot %llu: %.1f ms: %u objects in %.1f ms (%.1f us each), the rest (player, characters, tiles, environment) "
          "%.1f ms; reused buffer %s%s",
          static_cast<unsigned long long>(n + 1), ms, tl_objects, tl_objects_ms, tl_objects ? 1000.0 * tl_objects_ms / tl_objects : 0.0,
          ms - tl_objects_ms, reuse ? "on" : "off", reuse && tl_checked ? " (game's own write compared too)" : "");
    if (reuse && tl_checked)
        swlog("join snapshot: %u of this snapshot's object writes compared with the game's own, %llu in all, %llu different",
              tl_checked, static_cast<unsigned long long>(g_checks), static_cast<unsigned long long>(g_mismatch));
}

U __fastcall onjoin_detour(U a1, U a2, U a3, U a4, U a5, U a6)
{
    const double t0 = now_ms();
    const U r = o_onjoin(a1, a2, a3, a4, a5, a6);
    tl_part_onjoin += now_ms() - t0;
    tl_part_onjoin_n++;
    return r;
}

bool install()
{
    QueryPerformanceFrequency(&g_freq);
    const wchar_t* ini = settings_ini();
    g_mode = std::clamp(int(GetPrivateProfileIntW(L"net", L"join_buffer", 0, ini)), 0, 2);
    g_check_first = GetPrivateProfileIntW(L"net", L"join_buffer_check", 1000, ini);
    g_check_every = GetPrivateProfileIntW(L"net", L"join_buffer_check_every", 200, ini);
    for (uintptr_t a : {kSnapshot, kOnPlayerJoin})
        if (!game_live_wrap(a)) {
            game_live(a);
            swlog("join snapshot: off (a function it times isn't mapped on this build)");
            return false;
        }
    const uintptr_t live = game_live(kObjectWrite);
    if (!live) {
        swlog("join snapshot: off (the object writer isn't mapped on this build)");
        return false;
    }
    // The reuse repeats the writer's steps: its code and its calls must be what join_buffer.h repeats.
    const char* why = nullptr;
    const uintptr_t holder_write = game_live(kHolderWrite), text = game_live(kText), doc_reset = game_live(kDocReset),
                    fnew = game_live(kNew), fdel = game_live(kSizedDelete), amalloc = game_live(kAlignedMalloc), afree = game_live(kAlignedFree);
    if (!holder_write || !text || !doc_reset || !fnew || !fdel || !amalloc || !afree) why = "a function it calls isn't mapped";
    else {
        const auto* code = reinterpret_cast<const uint8_t*>(live);
        uintptr_t tail = 0;
        if (code_matches(code, kObjectWriteHead, sizeof kObjectWriteHead))
            for (size_t at = sizeof kObjectWriteHead; at < sizeof kObjectWriteHead + kTailSearch && !tail; at++)
                if (code_matches(code + at, kObjectWriteTail, sizeof kObjectWriteTail)) tail = live + at;
        if (!tail) why = "the object writer's code changed";
        else if (call_target(tail + kTailNew) != fnew || call_target(tail + kTailDelete) != fdel || call_target(tail + kTailWrite) != holder_write ||
                 call_target(tail + kTailText) != text || call_target(tail + kTailDocReset) != doc_reset)
            why = "the object writer calls other functions";
    }
    g_ops.amalloc = reinterpret_cast<void* (*)(size_t, size_t)>(amalloc);
    g_ops.afree = reinterpret_cast<void (*)(void*)>(afree);
    g_ops.sized_new = reinterpret_cast<void* (*)(size_t)>(fnew);
    g_ops.sized_delete = reinterpret_cast<void (*)(void*, size_t)>(fdel);
    g_ops.write = reinterpret_cast<void (*)(join_buffer::Holder*, const uint32_t*, void*, uint64_t, uint64_t)>(holder_write);
    g_ops.text = reinterpret_cast<void (*)(join_buffer::Holder*, join_buffer::Buf*)>(text);
    g_ops.doc_reset = reinterpret_cast<void (*)(void**, uint64_t)>(doc_reset);
    g_reuse_ok = !why && g_mode != 0;
    const bool ok = hook_game_wrap(kSnapshot, reinterpret_cast<void*>(&snapshot_detour), reinterpret_cast<void**>(&o_snapshot)) &&
                    hook_game_wrap(kOnPlayerJoin, reinterpret_cast<void*>(&onjoin_detour), reinterpret_cast<void**>(&o_onjoin)) &&
                    hook_game(kObjectWrite, reinterpret_cast<void*>(&object_detour), reinterpret_cast<void**>(&o_object));
    swlog("join snapshot: %s (timing%s)", ok ? "on" : "FAILED",
          !g_mode ? "; reused buffer off in settings" : why ? (std::string("; reused buffer OFF: ") + why).c_str()
          : g_mode == 2 ? "; reused buffer A/B: every other snapshot" : "; reused buffer on");
    return ok;
}

HookRegistrar reg{{"join snapshot", /*needs_known_build=*/true, &install}};

} // namespace

// mp_watch.cpp: the parts of the joins pass since the last reset (same thread).
void join_parts_reset()
{
    tl_part_snapshot = tl_part_objects = tl_part_onjoin = 0;
    tl_part_objects_n = tl_part_onjoin_n = tl_part_snapshots = 0;
}

void join_parts(double& snapshot_ms, double& objects_ms, uint32_t& objects, uint32_t& snapshots, double& onjoin_ms, uint32_t& scripts)
{
    snapshot_ms = tl_part_snapshot, objects_ms = tl_part_objects, objects = tl_part_objects_n, snapshots = tl_part_snapshots;
    onjoin_ms = tl_part_onjoin, scripts = tl_part_onjoin_n;
}
