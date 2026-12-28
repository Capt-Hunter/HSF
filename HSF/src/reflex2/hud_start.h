// Where in a frame the picture is copied before the game draws its HUD onto it, for a picture in the game's own colours (hud_capture.cpp, Warp::capture_foreign). Header
// only and without Direct3D, so tests/hud_start_test.cpp checks it with no game.
//
// The draws on the picture come in groups (runs of draws with the same pixel shader and blending). The copy is made before the first of them since the picture was last
// drawn over, so that no HUD piece is missed; which of the things drawn after it are HUD is told by the picture itself (shaders.h kHudSteady). Looking for the one group
// the HUD starts with did not work (2026-12-22, RE Village): the game draws the HUD and markers over things in the world in turns and with the same shaders, so sooner
// or later every place had something behind it that goes with the scenery, and the HUD moved again.
//
// One thing spoils that: an effect over most of the screen (a vignette) that is always there, as nothing new can be told from it. So a group with something that big behind
// it for a while is ruled out, and the copy is made after it. After some time it gets another chance.
#pragma once

#include <algorithm>
#include <cstdint>

namespace hsf::reflex2 {

class HudStart {
public:
    static constexpr int kGroups = 96;   // groups of one frame that are looked at
    static constexpr int kPlaces = 160;  // places remembered

    struct Place {
        uint64_t key = 0, last = 0, back = 0;  // back: when it gets another chance, 0: it is not ruled out
        float from_end = 0.0f, share = 0.0f;
        int seen = 0, wide = 0, failed = 0;
        bool RuledOut() const { return back != 0; }
    };

    // The game has drawn the picture: its groups in order, since its last full-screen overwrite.
    void Frame(const uint64_t* groups, int n) {
        ++frame_;
        n = std::min(n, kGroups);
        Place* last = nullptr;
        bool all_out = true;
        for (int i = 0; i < n; ++i) {
            Place* p = Get(groups[i]);
            if (!p) continue;
            const float from_end = float(n - i);
            p->from_end = p->seen ? p->from_end + (from_end - p->from_end) * 0.05f : from_end;
            ++p->seen;
            p->last = frame_;
            if (p->back && p->back < frame_) p->back = 0;
            all_out = all_out && p->back;
            last = p;
        }
        // No place is left: the last one is better than none, as what is known to be HUD by now stays known.
        if (last && all_out) last->back = 0, last->wide = 0;
    }

    // What was drawn after the copy before this group covers `share` of the screen, 0 to 1. The caller only asks while the camera turns: a menu does not count.
    void Judge(uint64_t key, float share) {
        Place* p = Find(key);
        if (!p) return;
        p->share = share;
        if (share <= kMostShare) {
            p->wide = std::max(0, p->wide - 2);
            return;
        }
        if (++p->wide < kWideFrames) return;
        p->wide = 0;
        p->failed = std::min(p->failed + 1, 8);
        p->back = frame_ + kRetry * uint64_t(p->failed);
    }

    // The groups the picture is not to be copied before, of those drawn lately. Returns how many.
    int RuledOut(uint64_t* keys, int most) const {
        int n = 0;
        for (const Place& p : places_)
            if (p.key && p.back && p.last + 600 >= frame_ && n < most) keys[n++] = p.key;
        return n;
    }

    // For the log: the places drawn lately, the first in the frame first.
    int Lately(const Place** out, int most) const {
        int n = 0;
        for (const Place& p : places_)
            if (p.key && p.last + 240 >= frame_ && n < most) out[n++] = &p;
        std::sort(out, out + n, [](const Place* a, const Place* b) { return a->from_end > b->from_end; });
        return n;
    }

private:
    static constexpr float kMostShare = 0.6f;  // more of the screen than this is not HUD
    static constexpr int kWideFrames = 200;     // patient: under a short veil (a hit, a flash) the HUD known by then stays known
    static constexpr uint64_t kRetry = 600;    // frames, longer each time it fails

    Place* Find(uint64_t key) {
        if (!key) return nullptr;
        for (Place& p : places_)
            if (p.key == key) return &p;
        return nullptr;
    }
    Place* Get(uint64_t key) {
        if (!key) return nullptr;
        if (Place* p = Find(key)) return p;
        Place* old = &places_[0];
        for (Place& p : places_) {
            if (!p.key) {
                old = &p;
                break;
            }
            if (p.last < old->last) old = &p;
        }
        *old = Place{};
        old->key = key;
        return old;
    }

    Place places_[kPlaces];
    uint64_t frame_ = 0;
};

}  // namespace hsf::reflex2
