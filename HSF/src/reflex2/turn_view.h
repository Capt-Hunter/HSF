// How far the camera looks up or down, and its field of view, measured from the picture while it turns. HSF's flow camera gets neither from the game. It used to add
// up the pitch from the mouse, from 0 on, and take 60 degrees for the field of view. With a wrong pitch every turn to the side also rolls the warped picture, which
// looks like tilting one's head, and with a wrong field of view the picture's sides move too far or too little, most on a wide screen (RE Village, 2026-12-22).
// Header only, so tests/turn_view_test.cpp checks it with no game.
//
// The camera turns around the world's up axis. Seen from a camera that looks up by p, a turn d to the side is a turn d * cos(p) to the side and a roll d * sin(p). A
// still point at X = x * t, Y = y * t (x and y from the middle of the picture in half picture heights, t = tan(vertical field of view / 2)) was, one frame ago, at
//     x + A (1 + q x^2) + B q x y - C y + w (Tx + x Tz)
//     y + B (1 + q y^2) + A q x y + C x + w (Ty + y Tz)
// with A = d cos(p) / t, B the turn up / t, C = d sin(p), q = t^2, w the point's nearness (1 / distance) and T the camera's own movement. Taken at the point halfway
// between the two places, this holds for turns of several degrees. So tan(p) = C / (A t).
#pragma once

#include <algorithm>
#include <cmath>

namespace hsf::reflex2 {

struct TurnPoint {
    float x, y;    // now, from the middle to the right and up, in half picture heights
    float dx, dy;  // where it was one frame ago, minus now
    float w;       // its nearness, any scale
};

struct TurnView {
    bool ok = false;
    float a = 0.0f, b = 0.0f, c = 0.0f;  // A, B and C above
    float q = 0.0f;                      // from this turn alone
    float q_weight = 0.0f;               // 1 / the error to expect of q; 0: this turn says nothing about it
    float c_error = 1.0f;                // the error to expect of c
    float fits = 0.0f;                   // the share of the points it explains
};

// Least squares in which points that do not fit (things that move by themselves, the hands and the weapon, glitches of the flow) count less and less.
// `q0`: the best q so far. `pixel`: the size of a pixel in half picture heights.
inline TurnView SolveTurn(const TurnPoint* points, int n, float q0, float pixel) {
    constexpr int kP = 7;  // A, B, C, Tx, Ty, Tz, q
    constexpr float kQLow = 0.05f, kQHigh = 1.5f;
    TurnView r;
    if (n < 200) return r;
    float most_w = 1e-9f;
    for (int i = 0; i < n; ++i) most_w = std::max(most_w, points[i].w);
    double p[kP] = {0, 0, 0, 0, 0, 0, q0};
    {
        // Start from the middle of the points' motion, so that a big part of the picture that moves by itself does not lead the fit astray.
        constexpr int kMost = 4096;
        static thread_local float dx[kMost], dy[kMost];
        int m = 0;
        for (int i = 0; i < n && m < kMost; ++i)
            if (std::fabs(points[i].x) < 0.6f && std::fabs(points[i].y) < 0.6f) dx[m] = points[i].dx, dy[m] = points[i].dy, ++m;
        if (m < 40) return r;
        std::nth_element(dx, dx + m / 2, dx + m);
        std::nth_element(dy, dy + m / 2, dy + m);
        p[0] = dx[m / 2];
        p[1] = dy[m / 2];
    }
    double inverse[kP][kP] = {}, noise = 0.0;
    for (int round = 0; round < 10; ++round) {
        // Wide open at first, then down to what the flow is good for: about a pixel, more in a fast turn.
        const double turn = std::hypot(p[0], p[1]);
        const double scale = std::max({1.0 * double(pixel), 0.04 * turn, 0.4 * turn * std::pow(0.5, round)});
        double m[kP][kP] = {}, v[kP] = {}, rest = 0.0, weight = 0.0;
        int good = 0;
        for (int i = 0; i < n; ++i) {
            const TurnPoint& o = points[i];
            const double x = o.x + 0.5 * o.dx, y = o.y + 0.5 * o.dy, w = o.w / most_w;
            const double q = p[6];
            const double jx[kP] = {1 + q * x * x, q * x * y, -y, w, 0, w * x, p[0] * x * x + p[1] * x * y};
            const double jy[kP] = {q * x * y, 1 + q * y * y, x, 0, w, w * y, p[1] * y * y + p[0] * x * y};
            double ex = o.dx, ey = o.dy;
            for (int k = 0; k < kP - 1; ++k) ex -= jx[k] * p[k], ey -= jy[k] * p[k];
            const double e2 = (ex * ex + ey * ey) / (scale * scale);
            if (e2 < 4.0) ++good;
            const double u = 1.0 / ((1.0 + e2) * (1.0 + e2));
            rest += u * (ex * ex + ey * ey);
            weight += u;
            for (int k = 0; k < kP; ++k) {
                if (jx[k] == 0 && jy[k] == 0) continue;
                v[k] += u * (jx[k] * ex + jy[k] * ey);
                for (int l = 0; l <= k; ++l) m[k][l] += u * (jx[k] * jx[l] + jy[k] * jy[l]);
            }
        }
        if (!(weight > 50.0)) return r;
        for (int k = 0; k < kP; ++k)
            for (int l = k + 1; l < kP; ++l) m[k][l] = m[l][k];
        // The camera's movement only as far as the points really show it: in front of a flat wall it looks like a turn. And q not far from what is known, unless
        // the turn is clear enough to say otherwise.
        for (int k = 3; k < 6; ++k) m[k][k] += 0.002 * weight, v[k] -= 0.002 * weight * p[k];
        const double hold = 0.25 * weight * double(pixel) * double(pixel);
        m[6][6] += hold;
        v[6] -= hold * (p[6] - q0);
        // Gauss-Jordan with a pivot search; the inverse also gives the errors to expect.
        double s[kP][2 * kP];
        for (int k = 0; k < kP; ++k)
            for (int l = 0; l < kP; ++l) s[k][l] = m[k][l], s[k][l + kP] = k == l ? 1.0 : 0.0;
        for (int k = 0; k < kP; ++k) {
            int best = k;
            for (int l = k + 1; l < kP; ++l)
                if (std::fabs(s[l][k]) > std::fabs(s[best][k])) best = l;
            if (!(std::fabs(s[best][k]) > 1e-15)) return r;
            if (best != k)
                for (int l = 0; l < 2 * kP; ++l) std::swap(s[k][l], s[best][l]);
            const double by = 1.0 / s[k][k];
            for (int l = 0; l < 2 * kP; ++l) s[k][l] *= by;
            for (int o = 0; o < kP; ++o) {
                if (o == k) continue;
                const double f = s[o][k];
                if (f == 0.0) continue;
                for (int l = 0; l < 2 * kP; ++l) s[o][l] -= f * s[k][l];
            }
        }
        for (int k = 0; k < kP; ++k)
            for (int l = 0; l < kP; ++l) inverse[k][l] = s[k][l + kP];
        for (int k = 0; k < kP; ++k)
            for (int l = 0; l < kP; ++l) p[k] += inverse[k][l] * v[l];
        p[6] = std::clamp(p[6], double(kQLow), double(kQHigh));
        noise = rest / weight;
        r.fits = float(good) / float(n);
    }
    // The flow's errors come in patches, not point by point: as if one point in 16 counted.
    noise = 16.0 * (noise + 0.01 * double(pixel) * double(pixel));
    r.a = float(p[0]);
    r.b = float(p[1]);
    r.c = float(p[2]);
    r.q = float(p[6]);
    r.c_error = float(std::sqrt(noise * inverse[2][2]));
    const float q_error = float(std::sqrt(noise * inverse[6][6]));
    r.q_weight = p[6] <= kQLow * 1.01 || p[6] >= kQHigh * 0.99 || !(q_error > 0.0f) ? 0.0f : 1.0f / std::max(q_error, 0.01f);
    r.ok = r.fits >= 0.4f && std::isfinite(r.a) && std::isfinite(r.b) && std::isfinite(r.c) && std::isfinite(r.q);
    return r;
}

// Puts the turns together. The field of view: the middle one of the last turns. The pitch: what a turn shows of it, less what the mouse adds up to at that moment;
// that difference stays the same until the game moves the camera itself (a cutscene, the end of the way up or down).
class ViewBook {
public:
    static constexpr float kStartTan = 0.57735027f;  // 60 degrees, until measured

    // `mouse_pitch`: what the mouse (or the stick) added up to when the turn was made, radians.
    void Turn(const TurnView& v, float mouse_pitch, float pixel) {
        if (!v.ok) return;
        const float px = std::hypot(v.a, v.b) / pixel;
        // The flow finds less than the real motion when that is large, and the sides move much more than the middle.
        if (px >= 6.0f && px <= 45.0f && v.q_weight > 0.0f) {
            Add(q_, q_n_, q_next_, kTurns, v.q, std::min(v.q_weight, 40.0f));
            if (q_n_ >= kTurnsForView) {
                const float t = std::sqrt(Middle(q_, q_n_));
                if (!view_ok_ || std::fabs(std::atan(t) - std::atan(tan_)) > 0.012f) tan_ = t;  // less than about 1.4 degrees is no news
                view_ok_ = true;
            }
        }
        if (std::fabs(v.a) < 6.0f * pixel || !(v.c_error < 0.15f * std::fabs(v.a) * tan_)) return;
        const float seen = std::atan(v.c / (v.a * tan_));
        if (std::fabs(seen) > 1.45f) return;
        const float off = seen - mouse_pitch;
        // Three in a row that agree with each other and not with the rest: the game moved the camera itself. Only they count from now on.
        away_ = pitch_ok_ && std::fabs(off - offset_) > kAway && (away_ == 0 || std::fabs(off - last_off_) < kAway) ? away_ + 1 : 0;
        last_off_ = off;
        Add(off_, off_n_, off_next_, kLooks, off, std::min(std::fabs(v.a) / pixel, 60.0f));
        if (away_ >= 3) {
            Entry last[3];
            for (int i = 0; i < 3; ++i) last[i] = off_[(off_next_ + kLooks - 1 - i) % kLooks];
            std::copy(last, last + 3, off_);
            off_n_ = off_next_ = 3;
            away_ = 0;
        }
        if (off_n_ >= 3) {
            offset_ = Middle(off_, off_n_);
            pitch_ok_ = true;
        }
    }

    bool view_ok() const { return view_ok_; }
    float tan_half() const { return tan_; }
    void Start(float tan_half) { tan_ = tan_half; }  // measured in an earlier session: used until measured again
    bool pitch_ok() const { return pitch_ok_; }
    // How far the camera looks up. 0 until measured: then a turn to the side has no roll, which is right for a camera that looks straight ahead.
    float Pitch(float mouse_pitch) const { return pitch_ok_ ? std::clamp(mouse_pitch + offset_, -1.4f, 1.4f) : 0.0f; }
    int view_turns() const { return q_n_; }
    int pitch_turns() const { return off_n_; }

private:
    struct Entry { float value, weight; };
    static constexpr int kTurns = 48, kTurnsForView = 12, kLooks = 12;
    static constexpr float kAway = 0.14f;  // 8 degrees
    static void Add(Entry* list, int& n, int& next, int room, float value, float weight) {
        list[next] = {value, weight};
        next = (next + 1) % room;
        n = std::min(n + 1, room);
    }
    static float Middle(const Entry* list, int n) {
        Entry s[kTurns];
        std::copy(list, list + n, s);
        std::sort(s, s + n, [](const Entry& a, const Entry& b) { return a.value < b.value; });
        float all = 0.0f, sum = 0.0f;
        for (int i = 0; i < n; ++i) all += s[i].weight;
        for (int i = 0; i < n; ++i)
            if ((sum += s[i].weight) >= 0.5f * all) return s[i].value;
        return s[n - 1].value;
    }
    Entry q_[kTurns] = {}, off_[kLooks] = {};
    int q_n_ = 0, q_next_ = 0, off_n_ = 0, off_next_ = 0, away_ = 0;
    float tan_ = kStartTan, offset_ = 0.0f, last_off_ = 0.0f;
    bool view_ok_ = false, pitch_ok_ = false;
};

}  // namespace hsf::reflex2
