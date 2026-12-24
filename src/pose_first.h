#pragma once
#include <cstdint>
#include <cstring>

namespace pose_first {

constexpr int kChannels = 8, kPoseChannel = 2;
constexpr int kGameFlagsPose = 5, kGameFlagsTick = 9, kGameFlagsBulk = 8; // the game's send flags per channel (2 / 0 / others)
constexpr int kSteamReliable = 8;                                         // k_nSteamNetworkingSend_Reliable

// A send Network Fixes may hold back (and the game then keeps and retries): reliable ones only. An unreliable send is
// meant to go now or be dropped; held, it would arrive late with old data.
inline bool holdable(int flags) { return (flags & kSteamReliable) != 0; }
constexpr size_t kStride = 0x20, kCount = 0x10; // per channel: {data, capacity, head, count, sent offset, piece}

inline uint32_t count(const uint8_t* state, int channel)
{
    uint32_t n;
    memcpy(&n, state + kStride * channel + kCount, 4);
    return n;
}
inline void set_count(uint8_t* state, int channel, uint32_t n) { memcpy(state + kStride * channel + kCount, &n, 4); }

// cut(): the game's pass over all channels (0 = a send failed). Returns the normal pass's result, or the solo pass's
// failure; solo = channel 2 had a pass alone.
template <class Cut>
auto send(uint8_t* state, Cut&& cut, bool& solo) -> decltype(cut())
{
    solo = false;
    if (count(state, kPoseChannel)) {
        uint32_t saved[kChannels] = {};
        bool others = false;
        for (int c = 0; c < kChannels; c++)
            if (c != kPoseChannel && (saved[c] = count(state, c)) != 0) others = true;
        if (others) {
            for (int c = 0; c < kChannels; c++)
                if (c != kPoseChannel) set_count(state, c, 0);
            const auto r = cut();
            for (int c = 0; c < kChannels; c++)
                if (c != kPoseChannel) set_count(state, c, saved[c]);
            solo = true;
            if (!r) return r; // a failed send (the game drops the player): as the game's own pass would have reported it
        }
    }
    return cut();
}

} // namespace pose_first
