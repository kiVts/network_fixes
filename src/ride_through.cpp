
#include "ride_through.h"
#include "ride_math.h"

#include "game.h"
#include "hooks.h"
#include "log.h"

#include <windows.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <unordered_map>

namespace {

using U = uint64_t;
constexpr uintptr_t kSetTarget = 0x1402dbc80, kBlend = 0x1404bdd60, kHostTick = 0x140865be0, kIsHost = 0x140ceb6ff;
constexpr size_t kBodyTarget = 0x118, kBodyReach = 0x218, kBodyHasTarget = 0x21c, kBodySceneObject = 0x718;
constexpr size_t kPoseBytes = 16 * sizeof(double);
constexpr uint32_t kRingCap = 0x8, kRingHead = 0xc, kRingCount = 0x10;
constexpr double kStepMs = 16.0;

const volatile uint8_t* g_is_host = nullptr;
bool is_host() { return g_is_host && *g_is_host; }

double qpc_ms(LONGLONG a, LONGLONG b)
{
    static const double f = [] {
        LARGE_INTEGER q;
        QueryPerformanceFrequency(&q);
        return double(q.QuadPart);
    }();
    return double(b - a) * 1000.0 / f;
}
LONGLONG qpc_now()
{
    LARGE_INTEGER q;
    QueryPerformanceCounter(&q);
    return q.QuadPart;
}

// --- client: host poses and the carried targets -----------------------------------------------------------------------
using SetTarget_t = void(__fastcall*)(U, U, U);
using Blend_t = void(__fastcall*)(U, U, U);
SetTarget_t o_set_target = nullptr;
Blend_t o_blend = nullptr;
bool g_client_on = false, g_extrapolate = true;

struct Sample {
    uint32_t h = 0, r = 0; // host tick it came with, the tick it is to be reached by
    uint64_t revision = 0;
    double x[16]{};
    uint32_t h0 = 0;       // the one before (for the motion), 0 = none
    double x0[16]{};
    bool tw_done = false, tw_ok = false;
    ride::Twist tw{};
    bool wrote = false;    // the body holds what we wrote (w_r, w_x), not the host's values
    uint32_t w_r = 0;
    double w_x[16]{};
    uint32_t seen = 0;     // the last blend tick that saw it
    // The joint's pose and motion in the reference body's frame.
    uint64_t rel_revision = 0;
    bool rel_ok = false;
    double rel[16]{};
    ride::Twist rel_tw{};
};
// The first body defines a stable frame for all linked targets in one blend call.
struct Ref {
    U body;
    uint32_t h = 0, h0 = 0;
    uint64_t revision;
    double x[16];
    ride::Twist tw;
    double predicted[16];
    double delta[16];
};
constexpr uint32_t kRelWindow = 60; // ticks a linked body's poses may be outside the reference's own two
std::mutex g_mu;
std::unordered_map<U, Sample> g_samples;
uint64_t g_sample_revision = 0;
size_t g_wrote_n = 0;
uint32_t g_blend_calls = 0;
// stats for the log (since the last line)
uint64_t g_carried = 0, g_held = 0, g_foreign = 0, g_linked = 0, g_joint_holds = 0;
uint32_t g_max_shift = 0;
DWORD g_stats_at = 0;

void forget(std::unordered_map<U, Sample>::iterator it)
{
    if (it->second.wrote && g_wrote_n) g_wrote_n--;
    g_samples.erase(it);
}

void __fastcall set_target_detour(U body, U reach, U xform)
{
    const bool first = body && !*reinterpret_cast<const volatile uint8_t*>(body + kBodyHasTarget);
    o_set_target(body, reach, xform);
    uint32_t h;
    if (!g_client_on || !body || !xform || is_host() || !playout_applying_tick(h)) return;
    const uint8_t* b = reinterpret_cast<const uint8_t*>(body);
    // Only what the game took (it skips a pose that isn't finite).
    if (*reinterpret_cast<const uint32_t*>(b + kBodyReach) != uint32_t(reach) ||
        memcmp(b + kBodyTarget, reinterpret_cast<const void*>(xform), kPoseBytes) != 0)
        return;
    std::lock_guard lock(g_mu);
    auto it = g_samples.find(body);
    if (it != g_samples.end() && (first || h < it->second.h)) { // a new body at this address, or tick numbers restarted
        forget(it);
        it = g_samples.end();
    }
    Sample& s = it != g_samples.end() ? it->second : g_samples[body];
    if (s.wrote) {
        s.wrote = false; // the game's own values are in the body again
        if (g_wrote_n) g_wrote_n--;
    }
    if (s.h && h > s.h) {
        memcpy(s.x0, s.x, kPoseBytes);
        s.h0 = s.h;
    }
    memcpy(s.x, b + kBodyTarget, kPoseBytes);
    s.h = h;
    s.r = uint32_t(reach);
    s.revision = ++g_sample_revision;
    s.rel_revision = 0;
    s.tw_done = false;
}

// The motion the last two host poses show, if it is believable.
bool twist(Sample& s)
{
    if (!s.tw_done) {
        s.tw_done = true;
        s.tw_ok = false;
        const uint32_t dt = s.h - s.h0;
        if (s.h0 && dt > 0 && dt <= 360 && ride::twist_between(s.x0, s.x, double(dt), s.tw))
            s.tw_ok = ride::twist_speed(s.tw) < 20.0 && ride::twist_turn(s.tw) < 0.5; // 1200 m/s, 4.8 turns/s
    }
    return s.tw_ok;
}

// The body holds what the host or this part last put there.
bool owned(const Sample& s, U body)
{
    const uint8_t* b = reinterpret_cast<const uint8_t*>(body);
    const uint32_t reach = *reinterpret_cast<const uint32_t*>(b + kBodyReach);
    const double* target = reinterpret_cast<const double*>(b + kBodyTarget);
    return s.wrote ? reach == s.w_r && !memcmp(target, s.w_x, kPoseBytes) : reach == s.r && !memcmp(target, s.x, kPoseBytes);
}

bool fresh(const Sample& s, uint32_t newest)
{
    const uint32_t interval = s.r > s.h ? s.r - s.h : 1;
    return newest - s.h <= std::max<uint32_t>(3 * interval, 60);
}

// Where the reference body is at host tick t, along its own motion.
void ref_at(const Ref& ref, double t, double* out) { ride::extrapolate(ref.x, ref.tw, t - double(ref.h), out); }

bool near_ref(const Ref& ref, uint32_t t) { return t + kRelWindow >= ref.h0 && t <= ref.h + kRelWindow; }

// The body's pose relative to the reference body and the motion of that, if believable. Bodies of one vehicle joined by a
// pivot or a hinge each move on their own path (a turret turning on a moving ship goes along an arc in its own frame, the
// ship straight on), so carried on separately they come apart; relative to the reference the joint's motion is a constant
// turn, and a body fixed to it doesn't move at all.
bool relative(Sample& s, const Ref& ref)
{
    if (s.rel_revision != ref.revision) {
        s.rel_revision = ref.revision;
        s.rel_ok = false;
        const uint32_t dt = s.h - s.h0;
        if (s.h0 && dt > 0 && dt <= 360 && near_ref(ref, s.h0) && near_ref(ref, s.h) && ride::is_rigid(s.x0) && ride::is_rigid(s.x)) {
            double a[16], b[16], r0[16];
            ref_at(ref, double(s.h0), a);
            if (s.h == ref.h) memcpy(b, ref.x, kPoseBytes);
            else ref_at(ref, double(s.h), b);
            ride::inverse(a, a);
            ride::inverse(b, b);
            ride::compose(a, s.x0, r0);
            ride::compose(b, s.x, s.rel);
            s.rel_ok = ride::twist_between(r0, s.rel, double(dt), s.rel_tw) && ride::twist_speed(s.rel_tw) < 20.0 &&
                       ride::twist_turn(s.rel_tw) < 0.5;
        }
    }
    return s.rel_ok;
}

bool vehicle_reference(U body, uint32_t newest, uint32_t shift, Ref& ref)
{
    if (!body || !*reinterpret_cast<const U*>(body + kBodySceneObject)) return false;
    auto it = g_samples.find(body);
    if (it == g_samples.end()) return false;
    Sample& s = it->second;
    if (!owned(s, body) || !fresh(s, newest) || !twist(s)) return false;

    ref.body = body;
    ref.h = s.h;
    ref.h0 = s.h0;
    ref.revision = s.revision;
    memcpy(ref.x, s.x, kPoseBytes);
    ref.tw = s.tw;
    ride::extrapolate(s.x, s.tw, double(shift), ref.predicted);
    double inverse[16];
    ride::inverse(s.x, inverse);
    ride::compose(ref.predicted, inverse, ref.delta);
    return true;
}

void carry(U body, uint32_t tick, uint32_t newest, uint32_t shift, bool linked, const Ref* ref)
{
    auto it = g_samples.find(body);
    if (it == g_samples.end()) return;
    Sample& s = it->second;
    s.seen = tick;
    uint8_t* b = reinterpret_cast<uint8_t*>(body);
    uint32_t& reach = *reinterpret_cast<uint32_t*>(b + kBodyReach);
    double* target = reinterpret_cast<double*>(b + kBodyTarget);
    if (!owned(s, body)) {
        g_foreign++;
        forget(it);
        return;
    }
    if (!shift) {
        if (s.wrote) { // caught up: the host's own values back
            memcpy(target, s.x, kPoseBytes);
            reach = s.r;
            s.wrote = false;
            if (g_wrote_n) g_wrote_n--;
        }
        return;
    }
    double out[16];
    if (ref) {
        if (ref->body == body) {
            memcpy(out, ref->predicted, kPoseBytes);
        } else {
            if (fresh(s, newest) && relative(s, *ref)) {
                double frame[16], joint[16];
                const double* predicted = ref->predicted;
                if (s.h != ref->h) {
                    ref_at(*ref, double(s.h) + shift, frame);
                    predicted = frame;
                }
                ride::extrapolate(s.rel, s.rel_tw, double(shift), joint);
                ride::compose(predicted, joint, out);
            } else {
                ride::compose(ref->delta, s.x, out);
                g_joint_holds++;
            }
            g_linked++;
        }
        g_carried++;
    } else if (g_extrapolate && !linked && fresh(s, newest) && twist(s)) {
        ride::extrapolate(s.x, s.tw, double(shift), out);
        g_carried++;
    } else {
        memcpy(out, s.x, kPoseBytes);
        g_held++;
    }
    memcpy(target, out, kPoseBytes);
    reach = s.r + shift;
    memcpy(s.w_x, out, kPoseBytes);
    s.w_r = reach;
    if (!s.wrote) g_wrote_n++;
    s.wrote = true;
    g_max_shift = std::max(g_max_shift, shift);
}

void __fastcall blend_detour(U ring, U scene, U tick)
{
    if (g_client_on && ring && !is_host()) {
        uint32_t newest = 0, last = 0;
        const uint32_t t = uint32_t(tick);
        const uint32_t shift = playout_ride_ticks(newest, last) && t > newest ? t - newest : 0;
        std::lock_guard lock(g_mu);
        if (shift || g_wrote_n) {
            const uint8_t* r = reinterpret_cast<const uint8_t*>(ring);
            const uint32_t cap = *reinterpret_cast<const uint32_t*>(r + kRingCap);
            const uint32_t head = *reinterpret_cast<const uint32_t*>(r + kRingHead);
            const uint32_t count = *reinterpret_cast<const uint32_t*>(r + kRingCount);
            const U* data = *reinterpret_cast<U* const*>(r);
            Ref ref;
            const bool linked = count > 1;
            const bool have_ref = shift && g_extrapolate && linked && cap && data &&
                                  vehicle_reference(data[head % cap], newest, shift, ref);
            for (uint32_t i = 0; cap && data && i < count; i++) {
                const U body = data[(head + i) % cap];
                if (body && *reinterpret_cast<const U*>(body + kBodySceneObject))
                    carry(body, t, newest, shift, linked, have_ref ? &ref : nullptr);
            }
        }
        // Bodies gone for good (despawned): their samples go after a while.
        if (++g_blend_calls % 8192 == 0)
            for (auto it = g_samples.begin(); it != g_samples.end();)
                if (t - it->second.seen > 3600 && t - it->second.h > 3600) {
                    auto next = std::next(it);
                    forget(it);
                    it = next;
                } else {
                    ++it;
                }
        const DWORD now = GetTickCount();
        if ((g_carried || g_held) && now - g_stats_at >= 10000) {
            swlog("ride-through bodies: %llu targets carried (%llu in their vehicle frame, %llu with joint pose held), "
                  "%llu held, most %u ticks ahead, %llu left alone (changed by the game), %zu bodies known",
                  static_cast<unsigned long long>(g_carried), static_cast<unsigned long long>(g_linked),
                  static_cast<unsigned long long>(g_joint_holds),
                  static_cast<unsigned long long>(g_held), g_max_shift, static_cast<unsigned long long>(g_foreign), g_samples.size());
            g_carried = g_held = g_foreign = g_linked = g_joint_holds = 0;
            g_max_shift = 0;
            g_stats_at = now;
        }
    }
    o_blend(ring, scene, tick);
}

bool install_client()
{
    const wchar_t* ini = settings_ini();
    if (!GetPrivateProfileIntW(L"net", L"ride_through", 1, ini)) return true;
    // Game 1.15.28 buffers every vehicle's poses itself and plays them back behind a delay with its own fade: the targets
    // this carried on are gone.
    if (game_build() >= kGameBuild_1_15_28) {
        swlog("ride-through bodies: retired on this game build (the game buffers and smooths vehicle motion itself)");
        return true;
    }
    g_extrapolate = GetPrivateProfileIntW(L"net", L"ride_extrapolate", 1, ini) != 0;
    for (uintptr_t a : {kSetTarget, kBlend, kIsHost})
        if (!game_live_if_mapped(a)) {
            game_live(a);
            swlog("ride-through bodies: off (a game function isn't mapped on this build)");
            return false;
        }
    g_is_host = game_ptr<const volatile uint8_t*>(kIsHost);
    bool ok = hook_game(kSetTarget, reinterpret_cast<void*>(&set_target_detour), reinterpret_cast<void**>(&o_set_target)) &&
              hook_game(kBlend, reinterpret_cast<void*>(&blend_detour), reinterpret_cast<void**>(&o_blend));
    g_client_on = ok;
    swlog("ride-through bodies: %s", !ok ? "FAILED" : g_extrapolate ? "on (host-driven bodies carried on along their path through a gap)"
                                                                    : "on (targets held through a gap: ride_extrapolate=0)");
    return ok;
}

HookRegistrar reg_client{{"ride-through (carried bodies)", /*needs_known_build=*/true, &install_client, HookSide::client}};

// --- host: making up stalls -------------------------------------------------------------------------------------------
using HostTick_t = void(__fastcall*)(U, U, U, U, U, U, U, U);
HostTick_t o_host_tick = nullptr, g_host_tick_top = nullptr;
bool g_catchup_on = false;
double g_stall_ms = 100, g_max_ms = 2000, g_budget_ms = 10;
std::atomic<bool> g_all_ride{false};
std::atomic<int> g_peers{0};
std::atomic<DWORD> g_peers_at{0}; // when the network thread last said (redundancy.cpp, every 250 ms while it runs)
constexpr DWORD kPeersFreshMs = 5000; // older: no session (a singleplayer world after hosting one): nothing made up
// Players that ride through, if the network thread said so lately.
int riding_peers()
{
    const DWORD at = g_peers_at.load(std::memory_order_relaxed);
    if (!at || GetTickCount() - at > kPeersFreshMs || !g_all_ride.load(std::memory_order_relaxed)) return 0;
    return g_peers.load(std::memory_order_relaxed);
}
thread_local int tl_extra = 0;
// update thread
LONGLONG g_prev_entry = 0;
double g_prev_extra_ms = 0;
double g_owed = 0;
// the current stall's story, logged when it is made up
double g_episode_lost = 0, g_episode_dropped = 0;
int g_episode_made = 0, g_episode_most = 0;
LONGLONG g_episode_start = 0;
DWORD g_refused_log = 0;
LONGLONG g_no_room_since = 0; // owed ticks waiting since here with no pass that had room for one

void account(LONGLONG entry)
{
    if (g_prev_entry) {
        const double gap = qpc_ms(g_prev_entry, entry) - g_prev_extra_ms;
        if (gap > g_stall_ms) {
            const double lost = gap - kStepMs;
            const int peers = g_peers.load(std::memory_order_relaxed);
            if (riding_peers() > 0) {
                if (!g_episode_start) {
                    g_episode_start = entry;
                    g_episode_lost = g_episode_dropped = 0;
                    g_episode_made = g_episode_most = 0;
                }
                g_episode_lost += lost;
                g_owed += lost;
                if (g_owed > g_max_ms) {
                    g_episode_dropped += g_owed - g_max_ms;
                    g_owed = g_max_ms;
                }
            } else if (peers > 0 && GetTickCount() - g_refused_log > 10000) {
                g_refused_log = GetTickCount();
                swlog("host catch-up: the host stalled %.0f ms; not made up (not every player rides through)", gap);
            }
        } else if (g_owed > 0 && gap < kStepMs * 0.5) {
            g_owed = std::max(0.0, g_owed - kStepMs); // the game's own extra tick (its clock keeps two ticks of lag)
        }
    }
    g_prev_entry = entry;
}

void __fastcall host_tick_detour(U a1, U a2, U a3, U a4, U a5, U a6, U a7, U a8)
{
    if (tl_extra || !g_catchup_on || !is_host()) {
        o_host_tick(a1, a2, a3, a4, a5, a6, a7, a8);
        return;
    }
    const LONGLONG entry = qpc_now();
    account(entry);
    o_host_tick(a1, a2, a3, a4, a5, a6, a7, a8);
    g_prev_extra_ms = 0;
    if (g_owed < kStepMs) {
        g_no_room_since = 0;
        return;
    }
    if (riding_peers() <= 0) {
        g_owed = 0; // someone without it joined meanwhile, or the session ended
        g_episode_start = g_no_room_since = 0;
        return;
    }
    const LONGLONG start = qpc_now();
    const double own_ms = qpc_ms(entry, start);
    // A host whose own tick takes a whole step or more can't make anything up: an extra tick a pass would only halve how
    // often it reads the players' input. Owed time no pass had room for goes after a second.
    if (own_ms >= kStepMs && own_ms >= g_budget_ms) {
        if (!g_no_room_since) {
            g_no_room_since = entry;
        } else if (qpc_ms(g_no_room_since, entry) > 1000) {
            swlog("host catch-up: a %.0f ms stall not made up: the host's own ticks take %.0f ms (no time to spare)",
                  g_episode_lost, own_ms);
            g_owed = 0;
            g_episode_start = g_no_room_since = 0;
        }
        return;
    }
    g_no_room_since = 0;
    int made = 0;
    // At least one a pass, so a host whose own tick already takes most of the budget (but less than a step) gets there.
    while (g_owed >= kStepMs && (made == 0 || qpc_ms(entry, qpc_now()) < g_budget_ms)) {
        tl_extra++;
        g_host_tick_top(a1, a2, a3, a4, a5, a6, a7, a8);
        tl_extra--;
        g_owed -= kStepMs;
        made++;
    }
    g_prev_extra_ms = qpc_ms(start, qpc_now());
    g_episode_made += made;
    g_episode_most = std::max(g_episode_most, made + 1);
    if (g_owed < kStepMs && g_episode_start) {
        swlog("host catch-up: a %.0f ms stall made up: %d ticks in %.0f ms (at most %d per pass)%s", g_episode_lost,
              g_episode_made, qpc_ms(g_episode_start, qpc_now()), g_episode_most,
              g_episode_dropped > 0 ? " - the rest over catchup_max_ms dropped" : "");
        g_episode_start = 0;
    }
}

bool install_host()
{
    const wchar_t* ini = settings_ini();
    if (!GetPrivateProfileIntW(L"net", L"host_catchup", 1, ini)) {
        swlog("host catch-up: off in settings.ini");
        return true;
    }
    // Made up only while every player rides through a stall, which is retired from game 1.15.28 on (ride_through above).
    if (game_build() >= kGameBuild_1_15_28) {
        swlog("host catch-up: retired on this game build (players no longer ride through host stalls)");
        return true;
    }
    g_stall_ms = std::clamp(int(GetPrivateProfileIntW(L"net", L"catchup_stall_ms", 100, ini)), 50, 1000);
    g_max_ms = std::clamp(int(GetPrivateProfileIntW(L"net", L"catchup_max_ms", 2000, ini)), 100, 10000);
    g_budget_ms = std::clamp(int(GetPrivateProfileIntW(L"net", L"catchup_budget_ms", 10, ini)), 1, 100);
    if (!game_live_wrap(kHostTick) || !game_live_if_mapped(kIsHost)) {
        game_live(kHostTick);
        swlog("host catch-up: off (the host tick isn't mapped on this build)");
        return false;
    }
    g_is_host = game_ptr<const volatile uint8_t*>(kIsHost);
    g_host_tick_top = reinterpret_cast<HostTick_t>(game_live_wrap(kHostTick)); // through every mod's hook
    g_catchup_on = hook_game_wrap(kHostTick, reinterpret_cast<void*>(&host_tick_detour), reinterpret_cast<void**>(&o_host_tick));
    swlog("host catch-up: %s (host stalls over %.0f ms made up afterwards, up to %.0f ms, %.0f ms of extra ticks per pass, "
          "while every player rides through)",
          g_catchup_on ? "on" : "FAILED", g_stall_ms, g_max_ms, g_budget_ms);
    return g_catchup_on;
}

HookRegistrar reg_host{{"host catch-up after stalls", /*needs_known_build=*/true, &install_host}};

// --- client: what the host said ----------------------------------------------------------------------------------------
std::atomic<DWORD> g_host_flags_at{0};
std::atomic<uint8_t> g_host_flags{0};

} // namespace

void ride_clear_samples()
{
    std::lock_guard lock(g_mu);
    g_samples.clear();
    g_wrote_n = 0;
}

bool ride_client_on() { return g_client_on && playout_ride_ready(); }

bool ride_host_catches_up()
{
    const DWORD at = g_host_flags_at.load(std::memory_order_relaxed);
    return at && GetTickCount() - at < 3000 && (g_host_flags.load(std::memory_order_relaxed) & 1);
}

bool ride_host_catches_up_before(unsigned long silent_ms)
{
    const DWORD at = g_host_flags_at.load(std::memory_order_relaxed);
    return at && GetTickCount() - at < 3000 + silent_ms && (g_host_flags.load(std::memory_order_relaxed) & 1);
}

void ride_on_host_flags(uint8_t flags)
{
    g_host_flags.store(flags, std::memory_order_relaxed);
    const DWORD now = GetTickCount();
    g_host_flags_at.store(now ? now : 1, std::memory_order_relaxed);
}

bool ride_host_on() { return g_catchup_on && is_host(); }

void ride_set_peers(bool all_ride, int peers)
{
    g_all_ride.store(all_ride, std::memory_order_relaxed);
    g_peers.store(peers, std::memory_order_relaxed);
    const DWORD now = GetTickCount();
    g_peers_at.store(now ? now : 1, std::memory_order_relaxed);
}

uint8_t ride_host_flags()
{
    return ride_host_on() && riding_peers() > 0 ? 1 : 0;
}
