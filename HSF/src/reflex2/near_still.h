// How near something has to be to turn with the camera (the hands and the weapon in first person), measured from the picture. HSF's flow camera has no camera position
// and no near plane, so nothing tells a first-person game from a third-person one, nor how big its units are. But while the camera turns, the scenery moves over the
// screen and what the camera carries does not: the flow and the depth of the same points show both. The warp then keeps what is nearer than that where it is
// (warp.cpp, record_common). Header only, so tests/near_still_test.cpp checks it with no game.
#pragma once

#include <algorithm>
#include <cmath>

namespace hsf::reflex2 {

class NearStill {
public:
    static constexpr float kNear = 0.1f;  // the near plane taken for granted: only the scale of the distances, the same here and in the warp
    static float Distance(float depth, bool inverted) { return kNear / std::max(inverted ? depth : 1.0f - depth, 1e-6f); }

    // One clear turn begins: older ones count a little less from now on.
    void Turn() {
        for (float& v : still_) v *= kForget;
        for (float& v : moved_) v *= kForget;
        turns_ = std::min(turns_ + 1, 1000);
    }

    // A point at `distance` moved `x`, `y` in this turn, where scenery far away moved `turn_x`, `turn_y` (the same unit).
    void Point(float distance, float x, float y, float turn_x, float turn_y) {
        const float t2 = turn_x * turn_x + turn_y * turn_y;
        if (!(t2 > 0.0f) || !(distance > 0.0f)) return;
        const float along = (x * turn_x + y * turn_y) / t2, size2 = (x * x + y * y) / t2;
        const int b = Bin(distance);
        if (size2 < 0.35f * 0.35f) still_[b] += 1.0f;
        else if (along > 0.6f) moved_[b] += 1.0f;
        // Between the two (an animation, an edge the flow blurs): says nothing.
    }

    // Everything nearer than this turns with the camera; 0: nothing does, or not known yet.
    float Limit() {
        if (turns_ < kTurns) return 0.0f;
        int last = -1;
        float held = 0.0f;
        for (int b = 0; b < kBins; ++b) {
            const float all = still_[b] + moved_[b];
            if (all < kEnough) continue;  // hardly anything at this distance
            if (still_[b] < kMostly * all) break;
            held += still_[b];
            last = b;
        }
        float every = 0.0f;
        for (int b = 0; b < kBins; ++b) every += still_[b] + moved_[b];
        // Half the picture and more is not carried by the camera: the picture did not turn there at all.
        if (last < 0 || held < kHeld || held > 0.45f * every) {
            bin_ = -1;
            return 0.0f;
        }
        if (bin_ < 0 || std::abs(last - bin_) > 1) bin_ = last;  // a neighbouring step is no news
        return kNear * std::exp2(float(bin_ + 1) / kPerDouble);
    }
    int turns() const { return turns_; }

private:
    static constexpr int kBins = 40;            // quarter doublings from the near plane to about 100 units
    static constexpr float kPerDouble = 4.0f;
    static constexpr float kForget = 0.98f;     // about the last 50 turns
    static constexpr int kTurns = 12;
    static constexpr float kEnough = 20.0f, kHeld = 100.0f, kMostly = 0.75f;
    static int Bin(float distance) { return std::clamp(int(std::floor(std::log2(distance / kNear) * kPerDouble)), 0, kBins - 1); }
    float still_[kBins] = {}, moved_[kBins] = {};
    int turns_ = 0, bin_ = -1;
};

}  // namespace hsf::reflex2
