#pragma once
#include <algorithm>
#include <cstdint>
#include <cstring>

namespace catchup_pace {

constexpr double kHostTickMs = 16.0; // the host's tick: 62.5 a second

// The number of game messages in a channel-0 network message: {u32 piece, u32 total} then {u32 count, ...}. 1 for
// anything not read that way (a piece after the first, a short message).
inline uint32_t messages_in(const uint8_t* data, uint32_t size)
{
    if (!data || size < 12) return 1;
    uint32_t piece = 0, count = 0;
    memcpy(&piece, data, 4);
    memcpy(&count, data + 8, 4);
    if (piece != 0 || count == 0 || count > 100000) return 1;
    return count;
}

// A token bucket in game messages: `multiple` x the host's tick rate, up to `burst` at once.
class Bucket {
public:
    // Whether `n` messages may go at time now_ms; takes them if so. A batch bigger than the burst goes when the bucket
    // is full (it can't be split).
    bool take(double now_ms, uint32_t n, double multiple, double burst)
    {
        if (!can(now_ms, n, multiple, burst)) return false;
        commit(n, multiple, burst);
        return true;
    }
    // The same in two steps, for a send another gate may still hold: can() refills and looks, commit() takes.
    bool can(double now_ms, uint32_t n, double multiple, double burst)
    {
        if (multiple <= 0) return true;
        if (!started_) started_ = true, tokens_ = burst, at_ = now_ms;
        tokens_ = std::min(burst, tokens_ + std::max(0.0, now_ms - at_) * multiple / kHostTickMs);
        at_ = now_ms;
        return tokens_ + 1e-9 >= std::min(double(n), burst);
    }
    void commit(uint32_t n, double multiple, double burst)
    {
        if (multiple <= 0) return;
        tokens_ -= std::min(double(n), burst);
    }
    void reset() { started_ = false; }

private:
    bool started_ = false;
    double tokens_ = 0, at_ = 0;
};

} // namespace catchup_pace
