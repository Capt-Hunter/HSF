#pragma once
// How the game's camera answers the mouse or the stick, learned from the last turns, one axis at a time. With frame generation the real picture is turned past the newest
// camera the game has made, so its turn is a guess. But the input that makes the next camera is already known, all of it when the game answers late. Looking for that delay
// comes from Reflex2Warp v0.7.0 by JeanueOW (MIT, Copyright (c) 2026 JeanueOW; HSF/third_party/reflex2warp/LICENSE), which uses it to tell menus apart and to measure the
// sensitivity; here it also says how far the camera will turn:
//     turn rate now = gain * input rate `lag` ago + carry * turn rate one frame before   (carry: a game that smooths the turn)
// Every new camera first checks what this would have said against the plain guess, so it only counts as far as it has been the better of the two.
#include <algorithm>
#include <cmath>
#include <cstdint>

namespace hsf::reflex2::camera {

struct TurnLaw {
    bool ok = false;
    double gain = 0.0, carry = 0.0;
    int lag = 0;         // in TurnModel::kLagStep steps from TurnModel::kFirstLag
    double share = 0.0;  // how much to trust it against the plain guess, 0 to 1
};

class TurnModel {
public:
    static constexpr int kLags = 28, kFirstLag = -8, kLagStep = 4;  // milliseconds: -8 to 100
    static constexpr int kSamples = 24;                             // frames with a turn or input
    static double lag_ms(int lag) { return double(kFirstLag + lag * kLagStep); }

    // One more camera: its turn rate, the rate one frame before, and the input rate for each delay (`known`: the input history covered it).
    void add(double turn, double before, const double input[kLags], const bool known[kLags]) {
        Sample& s = samples_[next_];
        next_ = (next_ + 1) % kSamples;
        n_ = std::min(n_ + 1, kSamples);
        s.turn = turn;
        s.before = before;
        std::copy(input, input + kLags, s.input);
        std::copy(known, known + kLags, s.known);
        fit();
    }

    // What this law and the plain guess said about a turn that has now come.
    void judge(double said, double plain, double turn) {
        mine_ = mine_ * kForget + (said - turn) * (said - turn);
        plain_ = plain_ * kForget + (plain - turn) * (plain - turn);
        judged_ = std::min(judged_ + 1, 1000);
        const double a = mine_ * mine_, b = plain_ * plain_;
        law_.share = judged_ >= 4 && a + b > 0.0 ? b / (a + b) : 0.0;
    }

    const TurnLaw& law() const { return law_; }
    void clear() { *this = TurnModel{}; }

private:
    static constexpr double kForget = 0.9;
    struct Sample {
        double turn = 0.0, before = 0.0, input[kLags] = {};
        bool known[kLags] = {};
    } samples_[kSamples];
    int next_ = 0, n_ = 0, judged_ = 0;
    double mine_ = 0.0, plain_ = 0.0;
    TurnLaw law_;

    void fit() {
        const bool had = law_.ok;
        const int old = law_.lag;
        law_.ok = false;
        if (n_ < 6) return;
        double best = 0.0;
        for (int lag = 0; lag < kLags; ++lag) {
            double ii = 0.0, ib = 0.0, bb = 0.0, it = 0.0, bt = 0.0, tt = 0.0;
            int moved = 0;
            bool known = true;
            for (int k = 0; k < n_ && known; ++k) {
                const Sample& s = samples_[k];
                known = s.known[lag];
                const double i = s.input[lag];
                ii += i * i;
                ib += i * s.before;
                bb += s.before * s.before;
                it += i * s.turn;
                bt += s.before * s.turn;
                tt += s.turn * s.turn;
                moved += i != 0.0;
            }
            if (!known || moved < 4 || !(ii > 0.0) || !(tt > 0.0)) continue;
            // A little weight against the carry: in an even turn it explains everything, and then the law would be the plain guess again.
            const double b2 = bb + 0.05 * tt;
            const double det = ii * b2 - ib * ib;
            double carry = det > 1e-9 * ii * b2 ? std::clamp((ii * bt - ib * it) / det, 0.0, 0.9) : 0.0;
            double gain = (it - carry * ib) / ii;
            const double left = tt + gain * gain * ii + carry * carry * bb - 2.0 * gain * it - 2.0 * carry * bt + 2.0 * gain * carry * ib + 0.05 * tt * carry * carry;
            // Most of the turn has to be explained. Several delays explain an even turn equally well: then the one from before stays.
            if (left > 0.4 * tt) continue;
            const double rank = left - (had && lag == old ? 0.01 * tt : 0.0);
            if (law_.ok && rank >= best) continue;
            best = rank;
            law_.ok = true;
            law_.gain = gain;
            law_.carry = carry;
            law_.lag = lag;
        }
        if (!law_.ok) law_.lag = old;
    }
};

}  // namespace hsf::reflex2::camera
