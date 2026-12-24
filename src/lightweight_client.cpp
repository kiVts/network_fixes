
#include "game.h"
#include "hooks.h"
#include "log.h"
#include "lightweight_client_contract.h"
#include "lightweight_client_adapt.h"
#include "net_shared.h"

#include <windows.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <cwchar>

namespace {

using namespace lightweight_client;

constexpr uintptr_t kIsHost = 0x140ceb6ff; // byte: 1 host / single player, 0 client

Policy g_policy; // the settings' policy (level 0)
AdaptConfig g_adapt_cfg;
Adapt g_adapt;
DWORD g_adapt_at = 0;
uint32_t g_level_peak = 0; // deepest level since the last report
bool g_on = false;
const volatile uint8_t* g_host_flag = nullptr;
std::atomic<uint64_t> g_asked{0};
bool g_follow_logged = false;

const char* mode_name(int32_t m) { return m == kFreeze ? "on" : m == kAb ? "A/B" : "observe"; }

bool valid(const Policy& p)
{
    return std::isfinite(p.far_m) && std::isfinite(p.near_m) && std::isfinite(p.armed_m) && p.near_m >= 100.0 && p.near_m < p.far_m &&
           p.far_m <= 100000.0 && p.armed_m >= p.far_m && p.settle_ticks >= 1 && p.ab_period_ticks >= 60;
}

void log_report(const Report& r)
{
    if (!r.active_ticks) {
        swlog("lightweight client 5s: %s; inactive (not joined to someone, or no character of yours yet)", mode_name(g_policy.mode));
        return;
    }
    const double total = r.idle_ms + r.kept_ms;
    const double hull = r.hull_idle_ms + r.hull_kept_ms;
    swlog("lightweight client 5s: %s, %.0f%% of ticks frozen; %.1f vehicles: %.1f stopped here, %.1f could stop but run (%.2f ms/tick"
          " of their logic, %.0f%% of the logic measured); hull %.2f ms/tick could stop (%.0f%%), %.2f ms/tick beyond hull_near_m,"
          " %.1f vehicles' passes thinned per tick; stopped %llu, woke %llu; distance now %.0f m (step %u, deepest %u since last)",
          mode_name(g_policy.mode), 100.0 * r.freezing_ticks / r.active_ticks, r.vehicles, r.frozen, r.idle_running, r.idle_ms,
          total > 0 ? 100.0 * r.idle_ms / total : 0.0, r.hull_idle_ms, hull > 0 ? 100.0 * r.hull_idle_ms / hull : 0.0,
          r.hull_mid_ms, r.hull_thinned, static_cast<unsigned long long>(r.froze), static_cast<unsigned long long>(r.woke),
          level_far(g_adapt_cfg, g_adapt.level), g_adapt.level, g_level_peak);
    g_level_peak = g_adapt.level;
}

bool install()
{
    g_on = false;
    if (dedicated_server()) return true; // nothing to stop on a server: it runs the world
    const wchar_t* ini = settings_ini();
    wchar_t mode[32];
    GetPrivateProfileStringW(L"lightweight_client", L"lab_mode", L"", mode, 32, ini);
    int32_t m;
    if (!mode[0]) {
        m = GetPrivateProfileIntW(L"lightweight_client", L"enabled", 1, ini) != 0 ? kFreeze : 0;
    } else {
        m = !_wcsicmp(mode, L"0") || !_wcsicmp(mode, L"off")                                   ? 0
            : !_wcsicmp(mode, L"2") || !_wcsicmp(mode, L"on") || !_wcsicmp(mode, L"freeze")   ? kFreeze
            : !_wcsicmp(mode, L"3") || !_wcsicmp(mode, L"ab")                                 ? kAb
                                                                                               : kObserve;
    }
    if (!m) {
        swlog("lightweight client: off");
        return true;
    }
    auto num = [&](const wchar_t* key, int def) { return static_cast<int>(GetPrivateProfileIntW(L"lightweight_client", key, def, ini)); };
    Policy p;
    p.mode = m;
    p.far_m = num(L"far_m", 1200);
    p.near_m = num(L"near_m", 1000);
    p.armed_m = num(L"armed_m", 4000);
    p.keep_radio = num(L"keep_radio", 1) != 0;
    p.keep_armed = num(L"keep_armed", 1) != 0;
    p.warmup_ticks = static_cast<uint32_t>(std::clamp(num(L"warmup_ticks", 120), 0, 6000));
    p.settle_ticks = static_cast<uint32_t>(std::clamp(num(L"settle_ticks", 300), 1, 6000));
    p.ab_period_ticks = static_cast<uint32_t>(std::clamp(num(L"ab_period_s", 30), 1, 600)) * 60;
    p.hull_near_m = std::clamp(num(L"hull_near_m", 150), 50, 5000);
    p.hull_every = static_cast<uint32_t>(std::clamp(num(L"hull_every", 2), 1, 8));
    p.solver_skip_copies = num(L"solver_skip_copies", 1) != 0;
    p.logic_near_m = std::clamp(num(L"logic_near_m", 250), 100, 5000);
    p.armed_by_class = num(L"armed_by_class", 1) != 0;
    p.class_probe = num(L"class_probe", 0) != 0;
    if (!valid(p)) {
        swlog("lightweight client: far_m %.0f, near_m %.0f, armed_m %.0f out of range (near_m 100+ and below far_m, armed_m at least"
              " far_m); defaults used", p.far_m, p.near_m, p.armed_m);
        Policy d;
        d.mode = p.mode;
        d.ab_period_ticks = p.ab_period_ticks;
        d.hull_near_m = p.hull_near_m;
        d.hull_every = p.hull_every;
        d.solver_skip_copies = p.solver_skip_copies;
        d.logic_near_m = p.logic_near_m;
        d.armed_by_class = p.armed_by_class;
        d.class_probe = p.class_probe;
        p = d;
    }
    AdaptConfig a;
    a.on = num(L"adaptive", 1) != 0;
    a.base_far_m = p.far_m;
    a.min_far_m = std::min<double>(num(L"min_far_m", 400), p.far_m);
    a.behind_ticks = num(L"behind_ticks", 12);
    a.caught_up_ticks = num(L"caught_up_ticks", 3);
    a.hull_every = p.hull_every;
    a.hull_every_behind = static_cast<uint32_t>(std::clamp(num(L"hull_every_behind", 4), int(p.hull_every), 8));
    a.logic_every_behind = static_cast<uint32_t>(std::clamp(num(L"logic_every_behind", 2), 1, 4));
    auto fnum = [&](const wchar_t* key, double def) {
        wchar_t b[32] = {};
        GetPrivateProfileStringW(L"lightweight_client", key, L"", b, 32, ini);
        wchar_t* end = nullptr;
        const double v = wcstod(b, &end);
        return end != b ? v : def;
    };
    a.slow_tick_ms = fnum(L"slow_tick_ms", 14.5);
    a.fast_tick_ms = fnum(L"fast_tick_ms", 12.0);
    if (!adapt_config_valid(a)) {
        swlog("lightweight client: adaptive settings out of range (min_far_m 150+ and at most far_m, behind_ticks above"
              " caught_up_ticks); adaptive off");
        a.on = false;
    }
    g_adapt_cfg = a;
    g_host_flag = game_ptr<const volatile uint8_t*>(kIsHost);
    if (!g_host_flag) {
        swlog("lightweight client: the host flag isn't mapped on this build; off");
        return true;
    }
    g_policy = p;
    g_on = true;
    swlog("lightweight client: %s when you join someone: vehicles beyond %.0f m of your character (near again at %.0f m), with no"
          " radio%s and no weapon within %.0f m%s, stop running on this PC; Physics Fixes does the stopping (\"lightweight client 5s\")",
          m == kObserve ? "observe (nothing stops; what would is measured)" : m == kFreeze ? "on" : "A/B (on and off every ab_period_s)",
          p.far_m, p.near_m, p.keep_radio ? "" : " (radio rule off)", p.armed_m, p.keep_armed ? "" : " (weapon rule off)");
    swlog("lightweight client: armed vehicles: %s; class timing (Physics Fixes' \"by class 5s\" lines): %s",
          p.armed_by_class ? "only parts that fire count, each within its reach (guns by class, at most armed_m)" : "any weapon part, within armed_m",
          p.class_probe ? "on" : "off");
    swlog("lightweight client: hull passes of running vehicles beyond %.0f m: one tick in %u; solver skips islands of host-moved"
          " copies only: %s; adaptive %s", p.hull_near_m, p.hull_every, p.solver_skip_copies ? "on" : "off", a.on ? "on" : "off");
    if (a.on)
        swlog("lightweight client: adaptive: while %d+ host ticks behind (or %.1f+ ms of simulate per tick here) for %u s, the distance shrinks (x0.75 per step, down to"
              " %.0f m), hull passes run one tick in %u and running vehicles beyond %.0f m run their logic one tick in %u; back"
              " one step after %u s at %d or fewer and %.1f ms or less",
              a.behind_ticks, a.slow_tick_ms, a.shrink_after_s, a.min_far_m, a.hull_every_behind, p.logic_near_m, a.logic_every_behind,
              a.grow_after_s, a.caught_up_ticks, a.fast_tick_ms);
    return true;
}

HookRegistrar reg{{"lightweight client", /*needs_known_build=*/true, &install, HookSide::client}};

} // namespace

int lightweight_client_ab_half(int host_tick)
{
    if (!g_on || g_policy.mode != kAb || !g_policy.ab_period_ticks || !g_host_flag) return -1;
    __try {
        if (*g_host_flag != 0) return -1;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return -1;
    }
    return (static_cast<uint32_t>(host_tick) / g_policy.ab_period_ticks) % 2 == 0 ? 1 : 0;
}

extern "C" __declspec(dllexport) int __cdecl swml_lightweight_client_v1(Policy* out, uint32_t out_size, const Report* report,
                                                                         uint32_t report_size)
{
    if (!g_on) return 0;
    if (!out && !report) return 1; // Physics Fixes' install: configured on
    if (report && report_size >= kReportV1Size && report->size >= kReportV1Size) {
        Report r; // an older Physics Fixes' report leaves the newer fields at 0
        memcpy(&r, report, std::min<size_t>({size_t(report_size), size_t(report->size), sizeof r}));
        r.size = sizeof r;
        log_report(r);
    }
    if (!g_follow_logged && g_asked.fetch_add(1, std::memory_order_relaxed) == 0) {
        g_follow_logged = true;
        swlog("lightweight client: Physics Fixes follows this policy");
    }
    if (!out || out_size < kPolicyV1Size) return 0;
    __try {
        if (*g_host_flag != 0) return 0; // hosting or alone
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
    // the adaptive step, once a second from the backlog this PC reports for pacing
    const DWORD now = GetTickCount();
    if (!g_adapt_at || now - g_adapt_at >= 1000) {
        g_adapt_at = now;
        int depth = -1;
        if (!playout_client_depth(depth)) depth = -1;
        double tick_ms = -1;
        if (!mp_client_tick_ms(tick_ms)) tick_ms = -1;
        const uint32_t was = g_adapt.level;
        if (adapt_second(g_adapt, g_adapt_cfg, depth, tick_ms)) {
            swlog("lightweight client: %s %u host ticks behind, %.1f ms per tick here: vehicles stop beyond %.0f m now (step %u, was %.0f m)%s",
                  g_adapt.level > was ? "still" : "caught up,", static_cast<unsigned>(std::max(depth, 0)), tick_ms,
                  level_far(g_adapt_cfg, g_adapt.level), g_adapt.level, level_far(g_adapt_cfg, was),
                  g_policy.mode == kObserve ? " (observe: measured only)" : "");
        }
        g_level_peak = std::max(g_level_peak, g_adapt.level);
    }
    Policy p = g_policy;
    if (g_adapt.level) {
        p.far_m = level_far(g_adapt_cfg, g_adapt.level);
        p.near_m = level_near(p.far_m);
    }
    p.hull_every = level_hull_every(g_adapt_cfg, g_adapt.level);
    p.logic_every = level_logic_every(g_adapt_cfg, g_adapt.level);
    p.level = g_adapt.level;
    const uint32_t n = std::min<uint32_t>(out_size, sizeof p); // a newer Physics Fixes' larger policy: the rest stays its default
    p.size = n;
    memcpy(out, &p, n);
    return 1;
}
