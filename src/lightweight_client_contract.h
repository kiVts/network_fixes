#pragma once
#include <cstdint>

namespace lightweight_client {

constexpr uint32_t kContractVersion = 1;

enum PolicyMode : int32_t { kObserve = 1, kFreeze = 2, kAb = 3 };

struct Policy {
    uint32_t size = sizeof(Policy);
    uint32_t version = kContractVersion;
    int32_t mode = kObserve;
    int32_t keep_radio = 1, keep_armed = 1;
    uint32_t warmup_ticks = 120, settle_ticks = 300, ab_period_ticks = 1800;
    double far_m = 1200.0, near_m = 1000.0, armed_m = 4000.0;
    // from size 72: hull thinning (each vehicle's water / air pass, whose forces a host-moved copy ignores) for running
    // vehicles beyond hull_near_m: their pass runs one tick in hull_every (1 = every tick); level = the adaptive step
    // this policy comes from (0 = base distances), for logs
    double hull_near_m = 150.0;
    uint32_t hull_every = 1, level = 0;
    // from size 80: the solver leaves out islands made only of host-moved copies (flag 0x800: its results are not written
    // back to them) when no joint in them can break or reports feedback
    uint32_t solver_skip_copies = 1;
    // from size 88: running vehicles beyond logic_near_m (not radio-coupled, not armed, not linked to a closer one) run
    // their logic one tick in logic_every (1 = every tick); Network Fixes sets it above 1 only while this PC is behind
    uint32_t logic_every = 1;
    double logic_near_m = 250.0;
    // from size 96: armed vehicles keep running only within their guns' reach (by weapon class, at most armed_m); parts
    // that don't fire (ammo boxes, belt feeders, barrel extensions, muzzle brakes) don't make a vehicle armed. 0 = any
    // weapon part keeps its vehicle running within armed_m (the earlier rule)
    uint32_t armed_by_class = 1;
    uint32_t class_probe = 1;
};
static_assert(sizeof(Policy) == 96, "lightweight client policy layout");
constexpr uint32_t kPolicyV1Size = 56; // the first version's size: no hull fields

// Per tick averages over the window (ms: zone 0x32 logic work on the vehicle loop's threads; hull: pool thread time).
struct Report {
    uint32_t size = sizeof(Report);
    uint32_t version = kContractVersion;
    uint32_t active_ticks = 0, freezing_ticks = 0;
    double vehicles = 0, frozen = 0, idle_running = 0; // idle_running: no reason to run, running (observing)
    double idle_ms = 0, kept_ms = 0, hull_idle_ms = 0, hull_kept_ms = 0;
    uint64_t froze = 0, woke = 0;
    double seconds = 0;
    double hull_thinned = 0, hull_mid_ms = 0; // vehicles per tick whose hull pass was skipped by thinning; hull ms/tick beyond hull_near_m
};
static_assert(sizeof(Report) == 112, "lightweight client report layout");
constexpr uint32_t kReportV1Size = 96; // the first version's size: no hull thinning fields

using Fn = int(__cdecl*)(Policy* out, uint32_t out_size, const Report* report, uint32_t report_size);

} // namespace lightweight_client
