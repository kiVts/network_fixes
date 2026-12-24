#include <windows.h>
#include <atomic>
#include <string_view>

#include "hooks.h"
#include "log.h"
#include "sdk.h"

namespace {

std::atomic<HHOOK> g_hook{nullptr};
std::atomic<bool> g_tried{false};
std::atomic<int> g_blocked{0};

LRESULT CALLBACK on_get_message(int code, WPARAM wp, LPARAM lp)
{
    if (code >= 0 && wp == PM_REMOVE) {
        MSG* m = reinterpret_cast<MSG*>(lp);
        if (m->message == WM_SYSCHAR && m->wParam == L' ') {
            m->message = WM_NULL;
            if (g_blocked.fetch_add(1) < 5) swlog("window menu: Alt+Space ignored (Windows' window menu, whose Close quits the game)");
        } else if (m->message == WM_SYSCOMMAND && (m->wParam & 0xfff0) == SC_KEYMENU && m->lParam == L' ') {
            m->message = WM_NULL;
        }
    }
    return CallNextHookEx(nullptr, code, wp, lp);
}

void on_present(void* hdc, void*)
{
    if (g_tried.load(std::memory_order_relaxed)) return;
    HWND w = hdc ? WindowFromDC(static_cast<HDC>(hdc)) : nullptr;
    if (!w) return;
    g_tried = true;
    wchar_t type[64] = {};
    GetClassNameW(w, type, 64);
    DWORD process = 0;
    const DWORD thread = GetWindowThreadProcessId(w, &process);
    if (process != GetCurrentProcessId() || !std::wstring_view(type).starts_with(L"GLFW")) {
        swlog("window menu: the game window wasn't found (class \"%ls\"); Alt+Space works as in Windows", type);
        return;
    }
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&on_get_message), &self);
    g_hook = SetWindowsHookExW(WH_GETMESSAGE, on_get_message, self, thread);
    if (g_hook.load())
        swlog("window menu: Alt+Space no longer opens Windows' window menu over the game (its Close quit the game)");
    else
        swlog("window menu: message hook failed (error %lu); Alt+Space works as in Windows", GetLastError());
}

bool install()
{
    if (!GetPrivateProfileIntW(L"mp", L"no_window_menu", 1, settings_ini())) {
        swlog("window menu: Alt+Space left to Windows (no_window_menu=0)");
        return true;
    }
    swml()->on_present(swml_self(), &on_present, nullptr);
    return true;
}

HookRegistrar reg{{"no window menu", /*needs_known_build=*/false, &install, HookSide::client}};

} // namespace
