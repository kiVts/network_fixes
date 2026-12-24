// Vehicle state blocks: what a change list covers, and whether a block fits the vehicle it is for. No hooks here, so
// the tests can run it.
//
// A vehicle's live state goes to players as one packed block without names or lengths: its systems, then each body's
// compartments and parts, in order. After the first block only changes are sent: runs of "keep n bytes" (0, u32 n) and
// "n new bytes" (1, u32 n, bytes) over the block the player already has.
#pragma once
#include <algorithm>
#include <cstdint>
#include <cstring>

namespace vehicle_state {

constexpr uint32_t kMaxBlock = 0xf00000; // the game's own buffer for one block

struct Cover {
    uint64_t bytes = 0; // of the old block the runs walk over
    bool whole = true;  // the list is well formed to its end
};

// Walks a change list as the game does (it stops when fewer than 5 bytes are left).
inline Cover cover(const uint8_t* list, uint32_t n)
{
    Cover c;
    uint32_t at = 0;
    if (!list) n = 0;
    while (n - at >= 5) {
        const uint8_t kind = list[at];
        uint32_t run;
        memcpy(&run, list + at + 1, 4);
        at += 5;
        if (kind > 1 || (kind == 1 && run > n - at)) {
            c.whole = false;
            return c;
        }
        if (kind == 1) at += run;
        c.bytes += run;
    }
    if (at != n) c.whole = false;
    return c;
}

// How far the contents of `now` moved against `before` (both n bytes): what the first block after a change of length
// looks like on a player's side when the host's game doesn't know that can happen: right length, everything behind the
// change some bytes off. Looks at the bytes that changed to something other than 0 (zeros are everywhere and say
// nothing): if many of them are the old block's bytes from one and the same distance away, the block moved.
// 0 = no. kManyChanged = so much of the block changed at once that it can't be told. A wrong answer costs little: the
// block is left out once and the next one is read (vehicle_state.cpp).
constexpr int32_t kFarthest = 4096;
constexpr uint32_t kEnoughBytes = 4, kMostSamples = 96;
constexpr int32_t kManyChanged = INT32_MAX;
inline int32_t moved_by(const uint8_t* before, const uint8_t* now, uint32_t n)
{
    uint32_t changed = 0, samples[kMostSamples], used = 0;
    for (uint32_t i = 0; i < n; ++i) changed += now[i] && now[i] != before[i];
    if (changed < kEnoughBytes) return 0;
    // spread over all changed bytes, not only the first ones
    const uint32_t step = changed / kMostSamples + 1;
    for (uint32_t i = 0, k = 0; i < n && used < kMostSamples; ++i)
        if (now[i] && now[i] != before[i] && k++ % step == 0) samples[used++] = i;
    const uint32_t may_miss = used - std::min(used, 5 + used / 10);
    const int32_t reach = int32_t(std::min<uint32_t>(kFarthest, n));
    for (int32_t d = 1; d < reach; ++d)
        for (const int32_t by : {d, -d}) {
            uint32_t missed = 0;
            for (uint32_t s = 0; s < used && missed <= may_miss; ++s) {
                const int64_t from = int64_t(samples[s]) - by;
                missed += from < 0 || from >= n || before[from] != now[samples[s]];
            }
            if (missed <= may_miss) return by;
        }
    return changed >= 256 && changed > n / 8 ? kManyChanged : 0;
}

enum class Verdict {
    fits,
    moved,      // the right length, but the contents moved: left out until the next changes confirm it
    nothing,    // the game already threw the block away (its changes didn't fit the old one)
    other_base, // the changes were made against a block of another length than this player's
    other_size, // the block is longer or shorter than this vehicle's own state
};

// `base`: the length of the block the changes were applied to; `changes`: what they cover (null: not known);
// `block`: the length of the result; `needed`: what the player's copy of the vehicle reads.
inline Verdict judge(const Cover* changes, uint32_t base, uint32_t block, uint32_t needed)
{
    if (!block) return Verdict::nothing;
    // A list for a block that was empty before covers nothing and says nothing.
    if (changes && (!changes->whole || changes->bytes != base)) return Verdict::other_base;
    return block == needed ? Verdict::fits : Verdict::other_size;
}

} // namespace vehicle_state
