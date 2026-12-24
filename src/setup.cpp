#include "game.h"
#include "log.h"
#include "port_table.h"
#include "sdk.h"

#include <windows.h>
#include <initializer_list>

namespace {
// The full-screen map fix is Physics Fixes' now; a setting left here by an older test version does nothing.
void note_moved_settings()
{
    for (const wchar_t* key : {L"map_update_thread", L"map_update_thread_host", L"map_update_thread_period_s", L"map_frame_sleep"}) {
        wchar_t value[16] = {};
        if (!GetPrivateProfileStringW(L"net", key, L"", value, 16, settings_ini())) continue;
        swlog("[net] %ls: moved to Physics Fixes ([map] %ls); it has no effect here", key, key + 4);
    }
}

bool setup()
{
    mod_ported_to(kPortToBuild);
    note_moved_settings();
    return true;
}
ModSetup reg{&setup};
} // namespace
