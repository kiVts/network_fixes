
#include "resolve.h"
#include "sdk.h"

#include <cstdint>

uint8_t* loop_spin_find(void (*loop_begin)(void*), const char** why)
{
    if (!game_addrs_layout_ok() || !resolve(kResolveUpdateLoop) || !addrs().update_loop_ok) {
        *why = "the update loop's spin isn't recognised";
        return nullptr;
    }
    uint8_t* ret = reinterpret_cast<uint8_t*>(addrs().ret_loop_spin); // after CALL clock: SUB EAX,r; CMP EAX,0x10; JB
    if (ret[0] != 0x2B || (ret[1] & 0xF8) != 0xC0 || ret[2] != 0x83 || ret[3] != 0xF8 || ret[4] != 0x10 || ret[5] != 0x72) {
        *why = "the spin's bytes differ (another mod changed them, or a new build)";
        return nullptr;
    }
    if (!swml()->on_loop(swml_self(), loop_begin, nullptr, nullptr, nullptr)) {
        *why = "the core has no loop events";
        return nullptr;
    }
    return ret + 4;
}
