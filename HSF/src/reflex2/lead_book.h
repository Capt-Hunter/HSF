// How far Draw ahead (draw_ahead.h) turns the game's camera past the mouse, and the book of the counts lent to the game for it. Header only and without Windows, so
// tests/lead_book_test.cpp checks it with no game. The rules after Draw Ahead in reflex2-framewarp-reshade by chasmlol and in Reflex2Warp by JeanueOW (both MIT, HSF/third_party/
// reflex2warp/LICENSE); HSF's own code.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace hsf::reflex2 {

// Everything is in the mouse's counts, to the right positive. `Lent` is what the game has got so far on top of what the mouse sent. Every report the game reads is
// changed by the difference between what it should have now and what it has, so the sum of all changes is always exactly `Lent`, and 0 once the lead is gone.
class LeadBook {
public:
    // The game reads a report now: how many counts to add to it, for a lead of `target`.
    int64_t Take(int64_t target) {
        const int64_t add = target - lent_;
        lent_ = target;
        return add;
    }
    int64_t Lent() const { return lent_; }

private:
    int64_t lent_ = 0;
};

struct LeadRules {
    double radians = 0.0;   // how far the camera turns per count
    double ahead_ms = 0.0;  // the time the warp has to cover otherwise
    static constexpr double kShare = 0.7;     // of it: a turn that changes its speed is overshot less
    static constexpr double kMost = 0.1;      // radians, at most
    static constexpr double kLeastTurn = 0.0005;  // a lead smaller than this (under a pixel) is not worth it
};

// The lead for a mouse that moved `counts` in the last `ms`; `lent`: the lead now. A small change is left alone, or the noise of a steady hand would go to the camera.
inline int64_t LeadTarget(const LeadRules& r, double counts, double ms, int64_t lent) {
    const double per = std::fabs(r.radians);
    if (!(per > 1e-9) || !(r.ahead_ms > 0.0) || !(ms > 0.0) || !std::isfinite(counts)) return 0;
    const double most = LeadRules::kMost / per;
    const double lead = std::clamp(counts / ms * r.ahead_ms * LeadRules::kShare, -most, most);
    if (std::fabs(lead) * per < LeadRules::kLeastTurn) return 0;
    const int64_t want = std::llround(lead);
    const int64_t change = want > lent ? want - lent : lent - want;
    if (lent != 0 && (want > 0) == (lent > 0) && double(change) <= std::max(1.0, 0.1 * std::fabs(double(want)))) return lent;
    return want;
}

}  // namespace hsf::reflex2
