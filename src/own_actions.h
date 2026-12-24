#pragma once
// A player's own key presses and clicks, shown at once and still the same as the host's (local_first.cpp, own_echo.cpp).
// The rules only, without the game: own_actions_test.cpp plays them against a model host, client and network.
//
// How the host works. It takes every request that has arrived, sends them all to everyone in one tick message, and plays
// that message itself in its next tick, whole, before the vehicles' logic runs once. So:
//  - A press and its release in one message are never seen there: the logic only finds the key up again. The message's
//    copy that comes back to the player shows it: what stands together in one message was one step for the host.
//  - The state of a vehicle it writes at the end of a tick has everything up to the message before, and nothing of the
//    message it is sent in or of what is still on its way.
// Hence, on the player's PC:
//  - an own action is shown at once, one step for each press and release of a part, never two in one tick;
//  - a vehicle's state from the host that doesn't have an own action yet is left out: the next one, a moment later, has
//    it. Doing the action again on top of an old state would show the vehicle's logic a second press;
//  - so is one from just after: a signal takes a tick for every step through the vehicle's wires, and what is still on its
//    way there has long passed here (a script in the vehicle would see the press come by once more);
//  - a press the host didn't see is sent again, held until the message that shows the host saw it has come back.
#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <vector>

namespace own_actions {

// ---- the keys of a seat -----------------------------------------------------------------------------------------------

// The held keys as the game sends them: a set of 128 bits.
struct Keys {
    uint64_t w[2] = {0, 0};
    bool has(int bit) const { return w[bit >> 6] >> (bit & 63) & 1; }
    void set(int bit, bool on)
    {
        const uint64_t m = 1ull << (bit & 63);
        w[bit >> 6] = on ? w[bit >> 6] | m : w[bit >> 6] & ~m;
    }
    bool operator==(const Keys& o) const { return w[0] == o.w[0] && w[1] == o.w[1]; }
    bool operator!=(const Keys& o) const { return !(*this == o); }
    Keys operator|(const Keys& o) const { return {{w[0] | o.w[0], w[1] | o.w[1]}}; }
    Keys operator&(const Keys& o) const { return {{w[0] & o.w[0], w[1] & o.w[1]}}; }
    bool any() const { return w[0] || w[1]; }
};

// The keys whose single press counts (the trigger and the hotkeys). The others are held to steer: a lost moment of those
// is nothing to repeat.
inline constexpr int kTrigger = 10, kFirstHotkey = 15, kBits = 128;
inline bool counts(int bit) { return bit == kTrigger || bit >= kFirstHotkey; }
inline constexpr Keys kCounted{{~0ull << kFirstHotkey | 1ull << kTrigger, ~0ull}};

// Ticks after which the host's copy won't come any more (it refused the request, or the vehicle is gone).
inline constexpr int kForget = 600, kForgetMs = 9000; // ... and this long: a PC that catches up plays 600 of them in no time
// The player has let go for so long: of the presses still to be sent again two and two are dropped (a switch ends the same way round).
// Without that the gun fired on, or the light went on switching, for seconds after a burst of presses on a hitching server.
inline constexpr int kStopped = 5000; // ms
// With more messages than this waiting on this PC the host's copy is still among them: nothing is forgotten meanwhile.
inline constexpr int kBehind = kForget / 4;
// Ticks for the signals of a press or release to pass through the vehicle at the host.
inline constexpr int kPass = 15;
// Presses of one key or button kept to be sent again or shown; more at once are a stuck line, not a player.
inline constexpr int kMostOwed = 60;
// Ticks the game has to send a change of the keys itself.
inline constexpr int kOverdue = 6;
// Ticks a request of our own takes to leave at most, before another one is made.
inline constexpr int kLeaves = 60;

class SeatKeys {
public:
    // `rewrite`: what the game sends may be changed (a repeated key stays down in it). Without, the player's own request
    // goes out as it is and ends the repeat; should the host miss that press again, it shows and is repeated again.
    // `repeats`: missed presses are sent again.
    explicit SeatKeys(bool rewrite = true, bool repeats = true) : rewrite_(rewrite), repeats_(repeats) {}

    // A new seat, or none: what was done in the last one is done with.
    void reset_seat()
    {
        owed_.fill(0);
        show_.fill(0);
        quiet_.fill(kStopped);
        held_ = {};
        pass_ = 0;
    }
    // A new session: nothing of the last one comes back.
    void reset()
    {
        reset_seat();
        real_ = sent_ = host_ = shown_ = other_ = {};
        way_.clear();
        now_.clear();
        known_ = false;
        since_ = since_ms_ = other_for_ = 0;
        asked_ = 0; // a request that waited went with the session: the first one of this one isn't held up by it
    }

    // The game sends the player's keys. Returns what to send instead (a repeated press stays down in it).
    Keys send(const Keys& keys)
    {
        note(keys);
        return put_on_the_way(real_ | held_);
    }
    // (a seat's keys) Whether a request of our own is needed (after end_message): keys to send again. The game puts it in a
    // queue that it empties after its own requests of that moment, so keys pressed or let go meanwhile are sent before it.
    // What it says is therefore only decided when it leaves: it can never put an older state after a newer one.
    bool ask()
    {
        if (asked_ > 0 && --asked_ > 0) return false;
        if (!known_ || (real_ | held_) == sent_) return false;
        asked_ = kLeaves;
        return true;
    }
    Keys wanted() const { return real_ | held_; }
    // That request leaves now, after all others so far: the keys for it.
    Keys leaving()
    {
        asked_ = 0;
        return put_on_the_way(real_ | held_);
    }
    // Keys to send of our own (after end_message): true and the set.
    bool repeat(Keys& out)
    {
        if (!known_ || (real_ | held_) == sent_) return false;
        out = put_on_the_way(real_ | held_);
        return true;
    }

    // After each message: the keys the game holds as pressed. It sends them when a mark says that they changed, and the mark
    // can get lost: a key let go then stays down on the line and here, for good. True: they have been other than the last sent
    // for a while; they are taken over, and ask() will want to send them. Only keys let go: a press the game hasn't sent yet comes from
    // it (when several messages are read before its sender's turn), and one that ended before that never happened.
    bool overdue(const Keys& game)
    {
        const Keys now = game & real_ & kCounted;
        if (!known_ || now == (real_ & kCounted)) return other_for_ = 0, false;
        other_for_ = now == other_ ? other_for_ + 1 : 1;
        other_ = now;
        if (other_for_ < kOverdue) return false;
        other_for_ = 0;
        Keys keys = real_;
        for (int b = 0; b < kBits; ++b)
            if (counts(b) && !now.has(b)) keys.set(b, false);
        note(keys);
        return true;
    }

    // The host's copy of our keys, each one in the message being read, in their order.
    void echo(const Keys& keys) { now_.push_back(keys); }

    // Whether the host's copy of these keys is still to come.
    bool expects(const Keys& keys) const
    {
        size_t skip = now_.size();
        for (const Keys& k : way_) {
            if (skip) {
                --skip;
                continue;
            }
            if (k == keys) return true;
        }
        return false;
    }

    // The message is read. `seated`: in a seat, and the game takes the keys. `ms`: since the last one. `behind`: many more wait on this PC.
    void end_message(bool seated, int ms = 16, bool behind = false)
    {
        const Keys before = host_;
        const bool was = pending();
        if (!now_.empty()) since_ = since_ms_ = 0;
        else if (!behind) since_ += since_ <= kForget, since_ms_ += since_ms_ <= kForgetMs ? ms : 0;
        if (since_ > kForget && since_ms_ > kForgetMs && !way_.empty()) way_.clear(), host_ = sent_, owed_.fill(0);
        for (const Keys& k : now_) {
            // Copies come back in the order they were sent; one that isn't there was from before we looked.
            size_t i = 0;
            while (i < way_.size() && way_[i] != k) ++i;
            if (i < way_.size()) way_.erase(way_.begin(), way_.begin() + ptrdiff_t(i) + 1);
            host_ = k;
        }
        for (int b = 0; b < kBits; ++b) {
            if (!counts(b)) continue;
            const size_t s = size_t(b);
            // presses in this message, of which the host saw at most the last one
            int presses = 0;
            bool down = before.has(b);
            for (const Keys& k : now_) {
                presses += k.has(b) && !down;
                down = k.has(b);
            }
            const int seen = host_.has(b) && !before.has(b);
            if (seated)
                for (int i = seen; i < presses; ++i) add(owed_[s]);
            if (quiet_[s] < kStopped) quiet_[s] += ms;
            if (quiet_[s] >= kStopped) owed_[s] &= 1;
            // a press being repeated is let go once the host has seen it down
            if (held_.has(b) && host_.has(b)) held_.set(b, false);
            // the next one goes out once the key is up on the line, at the host and in all that is on its way: the next "down"
            // that comes back is then the repeat's (or a press of the player's that fell together with it: note())
            if (repeats_ && owed_[s] && seated && !held_.has(b) && !real_.has(b) && !sent_.has(b) && !host_.has(b) && !on_the_way(b)) {
                held_.set(b, true);
                --owed_[s];
            }
        }
        now_.clear();
        pass_ = was || pending() ? pass_ticks_ : pass_ - (pass_ > 0);
    }

    // The keys for the seat in the tick about to run: each press for one tick at least.
    Keys show()
    {
        Keys out = real_;
        for (int b = 0; b < kBits; ++b) {
            if (!counts(b) || !show_[size_t(b)]) continue;
            const bool press = !shown_.has(b);
            out.set(b, press);
            if (press) --show_[size_t(b)];
        }
        return shown_ = out;
    }
    bool known() const { return known_; }
    // Nothing is under way: the host has everything, a state it writes from here on too.
    bool idle() const
    {
        for (int b = 0; b < kBits; ++b)
            if ((repeats_ && owed_[size_t(b)]) || show_[size_t(b)]) return false;
        return way_.empty() && !held_.any();
    }
    // Whether a state of the seat's vehicle in the message being read is older than a press or release here, or than what
    // came of it in the vehicle. `over`: with at most so many ticks left to pass it isn't.
    bool waits(int over = 0) const { return pass_ > over || pending(); }
    void pass_ticks(int n) { pass_ticks_ = n; } // (the test)
    uint64_t repeated() const { return repeated_; }
    // One is on its way to the host, came back in this very message or is to be sent again. Steering keys don't count.
    bool pending() const
    {
        for (const Keys& k : way_)
            if ((k & kCounted) != (host_ & kCounted)) return true;
        for (int b = 0; b < kBits; ++b)
            if ((repeats_ && owed_[size_t(b)]) || show_[size_t(b)]) return true;
        return held_.any();
    }

private:
    static void add(uint8_t& n)
    {
        if (n < kMostOwed) ++n;
    }
    bool on_the_way(int bit) const
    {
        for (const Keys& k : way_)
            if (k.has(bit)) return true;
        return false;
    }
    // The keys the game holds now.
    void note(const Keys& keys)
    {
        for (int b = 0; b < kBits; ++b)
            if (counts(b) && keys.has(b) && !real_.has(b)) {
                quiet_[size_t(b)] = 0;
                add(show_[size_t(b)]);
                // already down on the line, or about to be (a repeat): one press there for the two
                if (sent_.has(b) || held_.has(b)) add(owed_[size_t(b)]);
            }
        real_ = keys;
        known_ = true;
        if (!rewrite_) held_ = {};
    }
    Keys put_on_the_way(const Keys& keys)
    {
        for (int b = 0; b < kBits; ++b) repeated_ += held_.has(b) && !sent_.has(b);
        if (way_.size() >= 256) way_.pop_front();
        way_.push_back(keys);
        since_ = since_ms_ = 0;
        return sent_ = keys;
    }

    Keys real_, sent_, host_, shown_; // the player's own, the last sent, the last that came back, the last shown
    Keys held_;                       // presses being repeated: down until the host has seen them
    std::deque<Keys> way_;            // sent, not back yet
    std::vector<Keys> now_;           // came back in the message being read
    std::array<uint8_t, kBits> owed_{}, show_{}; // presses the host missed; presses the seat is still to be shown
    bool rewrite_, repeats_, known_ = false;
    std::array<int, kBits> quiet_{};             // ms since the player last pressed it (up to kStopped)
    int since_ = 0, since_ms_ = 0; // messages (and time) since something was sent or came back
    int pass_ = 0, pass_ticks_ = kPass;
    Keys other_;         // what the game holds and hasn't sent,
    int other_for_ = 0;  // for so many ticks
    int asked_ = 0;      // a request of our own waits in the game's queue: ticks until it is taken for lost
    uint64_t repeated_ = 0;
};

inline constexpr uint64_t kAllOlder = 15000, kFresh = 25000; // ms
inline constexpr int kSettled = 7;
inline bool leave_out(uint64_t ms, bool waits, bool settling, bool pending)
{
    return ms < kAllOlder ? waits : ms < kFresh ? settling : pending;
}

// ---- clicks on parts of vehicles --------------------------------------------------------------------------------------

// What a click does to the part.
enum class Part : uint8_t {
    other, // it carries its value (a dial, a door), turns the part at once (a valve) or isn't known: nothing to repeat
    held,  // stores "pressed", which the part looks at once a tick: a press and release in one tick are nothing
    flips, // a press leaves a mark that turns the part once a tick: two in one tick turn it once
};

// The player's clicks. `Fields`: the game's request, kept to do and to send it again.
template <class Fields> class PartClicks {
public:
    using Id = std::array<uint8_t, 21>; // vehicle, body and place, and what kind of request
    struct Click {
        uint32_t vehicle = 0;
        Id part{};
        bool press = false;
    };
    static constexpr size_t kMost = 64; // parts at once

    void reset() { parts_.clear(); }

    explicit PartClicks(bool repeats = true) : repeats_(repeats) {}

    // The player clicked: the game's own request, which goes out as it is (the host tells addon scripts about each).
    void sent(const Click& c, Part kind, const Fields& f)
    {
        One& p = part(c, kind);
        (c.press ? p.press : p.release) = f;
        (c.press ? p.has_press : p.has_release) = true;
        if (c.press) p.stopped = 0;
        switch (p.kind) {
        case Part::held: p.level.send(level(c.press)); break;
        case Part::flips:
            if (c.press && p.show < kMostOwed) ++p.show;
            p.way.push_back(c.press);
            break;
        default: p.done.push_back(Done{f}); break;
        }
    }

    // What to do on this PC in the tick about to run, one step for each part: apply(fields).
    template <class Apply> void show(Apply&& apply)
    {
        for (One& p : parts_) {
            if (p.kind == Part::held) {
                const bool now = p.level.show().has(kTrigger);
                if (now == p.here) continue;
                p.here = now;
                if (now ? p.has_press : p.has_release) apply(now ? p.press : p.release);
            } else if (p.kind == Part::flips) {
                if (!p.show) continue;
                --p.show;
                apply(p.press);
            } else {
                for (Done& d : p.done)
                    if (!d.shown) {
                        d.shown = true;
                        apply(d.fields);
                        break;
                    }
            }
        }
    }

    // The host's copy of a click of this player's came. true: it is one of these, and done here already.
    // `same(fields)`: it is that request.
    template <class Same> bool echo(const Click& c, Same&& same)
    {
        One* p = find(c.part);
        if (!p) return false;
        if (p->kind == Part::held) {
            if (!p->level.expects(level(c.press))) return false;
            p->level.echo(level(c.press));
            return true;
        }
        if (p->kind == Part::flips) {
            while (!p->way.empty() && p->way.front() != c.press) p->way.pop_front();
            if (p->way.empty()) return false;
            p->way.pop_front();
            p->now += c.press;
            p->back = true;
            return true;
        }
        for (size_t i = 0; i < p->done.size(); ++i)
            if (!p->done[i].back && same(p->done[i].fields)) {
                for (size_t k = 0; k <= i; ++k) p->done[k].back = true; // the host went past older ones: they won't come any more
                return true;
            }
        return false;
    }

    // Whether a state of this vehicle in the message being read is older than a click here, or than what came of it in the
    // vehicle: a click is on its way to the host, came back in this very message or is to be sent again, or just did.
    bool waits(uint32_t vehicle, int over = 0) const
    {
        for (const One& p : parts_)
            if (p.vehicle == vehicle && (p.busy(repeats_) || p.pass > over)) return true;
        return false;
    }

    // Only that the click itself isn't in it.
    bool pending(uint32_t vehicle) const
    {
        for (const One& p : parts_)
            if (p.vehicle == vehicle && p.busy(repeats_)) return true;
        return false;
    }

    // The message is read (`ms`, `behind`: as for the keys).
    void end_message(int ms = 16, bool behind = false)
    {
        for (One& p : parts_) {
            const bool was = p.busy(repeats_);
            if (p.stopped < kStopped) p.stopped += ms;
            if (p.waited <= kForgetMs && !behind) p.waited += ms;
            if (message_ - p.used > uint64_t(kForget) && p.waited > kForgetMs) p.way.clear(), p.done.clear(), p.owed = 0;
            if (p.kind == Part::held) {
                p.level.end_message(true, ms, behind);
            } else if (p.kind == Part::flips) {
                const int missed = p.now > 1 ? p.now - 1 : 0;
                p.owed = p.owed + missed > kMostOwed ? kMostOwed : p.owed + missed;
                if (p.stopped >= kStopped) p.owed &= 1;
                p.now = 0;
                p.back = false;
            } else {
                for (size_t i = 0; i < p.done.size();)
                    if (p.done[i].back && p.done[i].shown)
                        p.done.erase(p.done.begin() + ptrdiff_t(i));
                    else
                        ++i;
            }
            p.pass = was || p.busy(repeats_) ? pass_ticks_ : p.pass - (p.pass > 0);
        }
        message_ += !behind;
        for (size_t i = 0; i < parts_.size();) // a part nothing is going on with is forgotten
            if (parts_[i].quiet(repeats_) && !parts_[i].here && message_ - parts_[i].used > uint64_t(kForget))
                parts_.erase(parts_.begin() + ptrdiff_t(i));
            else
                ++i;
    }

    // Clicks the host missed, to send again: send(fields). `alive(vehicle)`: it is still there.
    template <class Send, class Alive> void repeat(Send&& send, Alive&& alive)
    {
        for (size_t i = 0; i < parts_.size();) {
            One& p = parts_[i];
            if (!alive(p.vehicle)) {
                parts_.erase(parts_.begin() + ptrdiff_t(i));
                continue;
            }
            Keys k;
            if (p.kind == Part::held && p.level.repeat(k)) {
                const bool press = k.has(kTrigger);
                repeated_ += press;
                if (press ? p.has_press : p.has_release) send(press ? p.press : p.release);
            } else if (p.kind == Part::flips && repeats_ && p.owed && p.has_press && !waiting_press(p)) {
                --p.owed;
                p.used = message_, p.waited = 0;
                ++repeated_;
                p.way.push_back(true);
                send(p.press);
            }
            ++i;
        }
    }

    bool idle() const
    {
        for (const One& p : parts_)
            if (!p.quiet(repeats_)) return false;
        return true;
    }
    size_t size() const { return parts_.size(); }
    void pass_ticks(int n) { pass_ticks_ = n; } // (the test)
    uint64_t repeated() const { return repeated_; }

private:
    struct Done {
        Fields fields;
        bool shown = false, back = false; // done on this PC; the host's copy came
    };
    struct One {
        explicit One(bool repeats) : level(false, repeats) {}
        Id id{};
        uint32_t vehicle = 0;
        Part kind = Part::other;
        Fields press{}, release{};
        bool has_press = false, has_release = false;
        uint64_t used = 0;
        int waited = 0, stopped = 0; // ms since it was last used; since the player last pressed it (up to kStopped)
        SeatKeys level;         // held: one key
        bool here = false;      // held: pressed on this PC
        std::deque<bool> way;   // flips: sent, not back yet (a press or a release)
        int now = 0, owed = 0, show = 0; // flips: presses in the message being read, missed by the host, still to be shown
        bool back = false;      // flips: a copy came in the message being read
        std::deque<Done> done;  // other
        int pass = 0;           // ticks its signals still have to pass through the vehicle at the host
        bool busy(bool repeats) const { return !level.idle() || !way.empty() || back || (repeats && owed) || show || !done.empty(); }
        bool quiet(bool repeats) const { return !busy(repeats) && !pass; }
    };
    static Keys level(bool press)
    {
        Keys k;
        k.set(kTrigger, press);
        return k;
    }
    static bool waiting_press(const One& p)
    {
        for (const bool press : p.way)
            if (press) return true;
        return false;
    }
    One* find(const Id& id)
    {
        for (One& p : parts_)
            if (p.id == id) return &p;
        return nullptr;
    }
    One& part(const Click& c, Part kind)
    {
        One* p = find(c.part);
        if (!p) {
            if (parts_.size() >= kMost) { // the one unused the longest
                size_t old = 0;
                for (size_t i = 1; i < parts_.size(); ++i)
                    if (parts_[i].used < parts_[old].used) old = i;
                parts_.erase(parts_.begin() + ptrdiff_t(old));
            }
            parts_.emplace_back(repeats_);
            p = &parts_.back();
            p->id = c.part;
            p->vehicle = c.vehicle;
            p->kind = kind;
        }
        p->used = message_, p->waited = 0;
        return *p;
    }

    std::vector<One> parts_;
    bool repeats_;
    int pass_ticks_ = kPass;
    uint64_t message_ = 1, repeated_ = 0;
};

} // namespace own_actions
