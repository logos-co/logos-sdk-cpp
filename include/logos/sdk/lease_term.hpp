// logos/sdk/lease_term.hpp: how long a route lease's handle still lives, and when a renewal is due
// (logos-sdk-common docs/ROUTE-LEASE.md R2, R3, R11). Pure: no clock, no lock and no Runtime Control call of its own;
// `consumer.hpp`'s `RouteLease` gives it the times and takes its decisions.
//
// - `LeaseTime`: one reading of the wall clock and of a monotonic one, in milliseconds.
// - `LeaseLimit`: one moment on both clocks. What is left to it is the smaller of the two [G1401].
// - `LeaseTerm`: the end the lease counts to, an admission's deadline that caps it [G1403], and the pause after a
//   renewal that gained nothing [G1402].
#ifndef LOGOS_SDK_LEASE_TERM_HPP
#define LOGOS_SDK_LEASE_TERM_HPP

#include "config.hpp"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <optional>

LOGOS_SDK_BEGIN

// [ROUTE-LEASE R2; G348] A renewal is due with less than max(validity / 10, this) left.
inline constexpr std::int64_t kLeaseRenewFloorMs = 5000;
// [ROUTE-LEASE R2; G1402, IMPL] The shortest pause after a renewal that gained nothing.
inline constexpr std::int64_t kLeasePauseFloorMs = 100;

namespace detail {

// What is left of a handle without a known end.
inline constexpr std::int64_t kNoLeaseEnd = (std::numeric_limits<std::int64_t>::max)();

struct LeaseTime {
    std::uint64_t wall = 0;  // Unix milliseconds
    std::uint64_t mono = 0;  // milliseconds since any fixed moment
};

// `to` minus `from`, at most what the type holds.
constexpr std::int64_t ms_between(std::uint64_t from, std::uint64_t to) noexcept {
    constexpr auto kMax = static_cast<std::uint64_t>(kNoLeaseEnd);
    if (to >= from) return static_cast<std::int64_t>(std::min(to - from, kMax));
    return -static_cast<std::int64_t>(std::min(from - to, kMax));
}

constexpr std::uint64_t ms_after(std::uint64_t t, std::uint64_t ms) noexcept {
    return t > (std::numeric_limits<std::uint64_t>::max)() - ms ? (std::numeric_limits<std::uint64_t>::max)() : t + ms;
}

struct LeaseLimit {
    std::uint64_t wall = 0;
    std::uint64_t mono = 0;

    // The moment that the wall clock names, fixed on both clocks as they show `t` now.
    static constexpr LeaseLimit at_wall(std::uint64_t wall, const LeaseTime& t) noexcept {
        if (wall >= t.wall) return {wall, ms_after(t.mono, wall - t.wall)};
        const std::uint64_t ago = t.wall - wall;
        return {wall, t.mono > ago ? t.mono - ago : 0u};
    }
    // `ms` after `t`, on both clocks.
    static constexpr LeaseLimit after(const LeaseTime& t, std::uint64_t ms) noexcept {
        return {ms_after(t.wall, ms), ms_after(t.mono, ms)};
    }
    static constexpr LeaseLimit earliest(const LeaseLimit& a, const LeaseLimit& b) noexcept {
        return {std::min(a.wall, b.wall), std::min(a.mono, b.mono)};
    }

    // [G1401] The smaller of what the two clocks say: a monotonic one may stand still while the machine sleeps, and a
    // wall clock can be set back.
    constexpr std::int64_t left(const LeaseTime& t) const noexcept {
        return std::min(ms_between(t.wall, wall), ms_between(t.mono, mono));
    }
};

// What a use of a live handle gets.
enum class LeaseStep : std::uint8_t {
    Handle,  // the handle: it has the deadline left
    Short,   // no renewal, and the handle has less than the deadline left
    Renew,   // a renewal first
};

struct LeaseTerm {
    std::optional<LeaseLimit> end;  // none: the handle has no known end
    std::optional<LeaseLimit> cap;  // an admission's deadline, which no renewal passes [SPEC RUNTIME l.2994]
    std::int64_t validity = 0;      // what was left when `end` was learned
    bool known = false;             // an end, or that there is none, was learned
    bool paused = false;
    bool pause_failed = false;      // the renewal before the pause failed; else it succeeded and moved nothing
    std::uint64_t pause_until = 0;  // on the monotonic clock

    std::int64_t left(const LeaseTime& t) const noexcept { return end.has_value() ? end->left(t) : kNoLeaseEnd; }

    // [ROUTE-LEASE R11] The admission's deadline has passed on one of the clocks.
    bool over(const LeaseTime& t) const noexcept { return cap.has_value() && cap->left(t) <= 0; }
    // The end has reached that deadline: no renewal can gain anything.
    bool at_cap() const noexcept { return cap.has_value() && end.has_value() && end->wall >= cap->wall; }

    // [ROUTE-LEASE R2; G348] Never without an end [SPEC RUNTIME l.3102] or at the cap; always with a validity of zero
    // or less.
    bool due(const LeaseTime& t, std::optional<std::uint64_t> deadline) const noexcept {
        if (!end.has_value() || at_cap()) return false;
        if (validity <= 0) return true;
        const std::int64_t l = left(t);
        return l < std::max(validity / 10, kLeaseRenewFloorMs) || !covers(l, deadline);
    }
    // The handle has the deadline left (none: any time). Without a known end it has any.
    bool fits(const LeaseTime& t, std::optional<std::uint64_t> deadline) const noexcept {
        if (!end.has_value()) return true;
        const std::int64_t l = left(t);
        return l > 0 && covers(l, deadline);
    }

    // [ROUTE-LEASE R2; G1402] For a use whose handle lives and has not refused its call.
    LeaseStep next(const LeaseTime& t, std::optional<std::uint64_t> deadline) const noexcept {
        const bool enough = fits(t, deadline);
        const LeaseStep without = enough ? LeaseStep::Handle : LeaseStep::Short;
        if (!due(t, deadline)) return without;
        // One more renewal that moves nothing gives the same handle; one after a failure may give more.
        if (paused && t.mono < pause_until && (enough || !pause_failed)) return without;
        return LeaseStep::Renew;
    }

    // Takes the end that an answer gave, not past the cap. `fresh`: of a new handle that is not beside a live one.
    // True when it gained something: another end, with more left than before. The same end again moves nothing, so its
    // validity stays what it was.
    bool take(std::optional<LeaseLimit> to, const LeaseTime& t, bool fresh) noexcept {
        if (cap.has_value()) to = to.has_value() ? LeaseLimit::earliest(*to, *cap) : *cap;
        const bool first = !known;
        known = true;
        const std::int64_t before = left(t);
        const bool same = to.has_value() == end.has_value() && (!to.has_value() || to->wall == end->wall);
        if (same && !fresh && !first) {
            if (end.has_value()) end->mono = std::min(end->mono, to->mono);
            return false;
        }
        end = to;
        validity = to.has_value() ? to->left(t) : 0;
        return first || (!same && left(t) > before);
    }

    // [G1402] After a renewal that failed, or moved nothing: a quarter of what is left, on the monotonic clock.
    void pause(const LeaseTime& t, bool failed) noexcept {
        const std::int64_t l = left(t);
        paused = l > 0 && l != kNoLeaseEnd;
        if (!paused) return;
        pause_failed = failed;
        pause_until = ms_after(t.mono, static_cast<std::uint64_t>(std::max(l / 4, kLeasePauseFloorMs)));
    }

private:
    static bool covers(std::int64_t left, std::optional<std::uint64_t> deadline) noexcept {
        return !deadline.has_value() || (left > 0 && static_cast<std::uint64_t>(left) >= *deadline);
    }
};

}  // namespace detail

LOGOS_SDK_END

#endif  // LOGOS_SDK_LEASE_TERM_HPP
