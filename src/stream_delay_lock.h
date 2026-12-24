#pragma once
// stream_delay.h ramp() for a body in a map shared by threads (apart from stream_delay.h, which knows no Windows).
#include "stream_delay.h"

#include <windows.h>

namespace stream_delay {

// ramp() with a body's own state, under the lock. It is let go also when an exception comes through (no memory for a new
// body): the caller's __except handles that one, and the next sample must not wait for the lock for good.
template <class Map>
double ramped(SRWLOCK& lock, Map& ramps, const uint8_t* body, double d, double local)
{
    AcquireSRWLockExclusive(&lock);
    __try {
        if (ramps.size() > 16384) ramps.clear(); // bodies come and go: start over now and then
        return ramp(ramps[body], d, local);
    } __finally {
        ReleaseSRWLockExclusive(&lock);
    }
}

} // namespace stream_delay
