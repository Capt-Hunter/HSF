#pragma once
// Ported from Reflex2Warp v0.6.1 by JeanueOW (MIT, Copyright (c) 2026 JeanueOW; HSF/third_party/reflex2warp/LICENSE), which builds on Warp Lab and
// reflex2-framewarp-reshade by chasmlol (MIT). Only its "in the game's frames" mode is here: no presenter and no overlay window. The layout and names are kept
// close to the original, so that its fixes can be taken over.

#include <cstdint>

namespace hsf::reflex2::fg {

// Count complete groups of presents between successive Reflex markers. The first
// group can be partial. One short group should not change the next frame's timing.
struct Cadence {
    uint32_t index = 0, place = 0, size = 0;
    uint32_t candidate = 0, repeats = 0;
    bool have_index = false, complete = false;

    uint32_t next(uint32_t frame) {
        if (have_index && frame == index) {
            ++place;
            return 0;
        }
        const bool adjacent = have_index && frame == index + 1;
        const uint32_t count = adjacent && complete ? place + 1 : 0;
        if (count && count <= 8) {
            repeats = count == candidate ? repeats + 1 : 1;
            candidate = count;
            if (repeats >= 2) size = count;
        } else {
            repeats = 0;
            if (!adjacent) size = 0;
        }
        complete = adjacent;
        have_index = true;
        index = frame;
        place = 0;
        return count;
    }

    bool generated() const { return place + 1 < size; }
    bool original() const { return size && place + 1 == size; }
    float fraction() const { return generated() ? float(place + 1) / float(size) : 1.0f; }
};

// Only the game's alpha mask can confirm a menu under FG. A difference
// between interpolated and rendered colour can cover the entire scene.
struct Menu {
    uint32_t index = 0;
    unsigned high = 0, low = 0;
    bool paused = false;

    void observe(uint32_t frame, bool large) {
        if ((high || low) && frame == index) return;
        if (frame != index + 1) *this = {};
        index = frame;
        if (large) {
            low = 0;
            if (++high >= 3) paused = true;
        } else {
            high = 0;
            if (++low >= 2) paused = false;
        }
    }
};

}  // namespace hsf::reflex2::fg
