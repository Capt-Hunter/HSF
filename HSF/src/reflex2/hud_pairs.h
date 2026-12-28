// Which copy of the picture before the HUD belongs to which copy with it, and to which of the game's frames (Warp::capture_foreign). Header only and without
// Direct3D, so tests/hud_pairs_test.cpp checks it with no game.
//
// Both copies are recorded on one command list of the game's, so a pair is known by that list and never by a frame number: a game that records the next frame
// before it shows the last one (RE Village through HSF's own Streamline) gave two frames' copies the same number, and the "before" of one frame was compared
// with the "with HUD" of another: next to no difference standing still, a third of the screen while the camera turned (2026-12-20). The frame number comes
// later: the lists of a frame have gone to the queue when the game shows it.
#pragma once

#include <cstdint>

namespace hsf::reflex2 {

template <int Slots>
class PairBook {
public:
    struct Pair {
        const void* list = nullptr;
        bool used = false, before = false, after = false, submitted = false, numbered = false, taken = false;
        uint32_t said = 0;   // the frame number at recording time
        uint32_t index = 0;  // the game frame it belongs to, once numbered
        uint64_t order = 0, read_until = 0;
        int64_t time = 0;
    };

    // The picture before the HUD is copied on `list` now: the slot for it, -1 when all are in use. `done`: the GPU has finished reading up to here. `oldest`: pairs
    // made before this time are given up.
    int Begin(const void* list, uint32_t said, int64_t now, int64_t oldest, uint64_t done) {
        int slot = -1;
        // The list's earlier run, not sent yet: what was blended then was not the HUD (or the list was recorded anew). Its slot is free, as the copies on one list run in order.
        for (int i = 0; i < Slots && slot < 0; ++i)
            if (pairs_[i].used && pairs_[i].list == list && !pairs_[i].submitted) slot = i;
        for (int i = 0; i < Slots && slot < 0; ++i)
            if (!pairs_[i].used) slot = i;
        for (int i = 0; i < Slots && slot < 0; ++i) {
            const Pair& p = pairs_[i];
            if (p.read_until > done) continue;
            if (p.taken || p.time < oldest || (p.numbered && int32_t(newest_ - p.index) >= 2)) slot = i;
        }
        if (slot < 0) return -1;
        pairs_[slot] = Pair{};
        Pair& p = pairs_[slot];
        p.used = p.before = true;
        p.list = list;
        p.said = said;
        p.time = now;
        p.order = ++order_;
        return slot;
    }

    // The picture with its HUD is copied on `list` now: the slot whose "before" came earlier on the same list, -1: none.
    int End(const void* list) {
        for (int i = 0; i < Slots; ++i) {
            Pair& p = pairs_[i];
            if (p.used && p.list == list && p.before && !p.after && !p.submitted) {
                p.after = true;
                return i;
            }
        }
        return -1;
    }

    void Drop(int slot) { pairs_[slot] = Pair{}; }

    // The picture was drawn over on `list` after its copy before the HUD: that copy was not the one.
    void Cancel(const void* list) {
        for (Pair& p : pairs_)
            if (p.used && p.list == list && !p.after && !p.submitted) p = Pair{};
    }

    // `list` goes to the queue. `number_now`: the number from recording time is right (the game's own frame tokens).
    void Submit(const void* list, bool number_now) {
        for (Pair& p : pairs_) {
            if (!p.used || p.submitted || p.list != list) continue;
            if (!p.after) {
                p = Pair{};  // no HUD came after it
                continue;
            }
            p.submitted = true;
            if (number_now) Number(p, p.said);
        }
    }

    // The game shows frame `index` now: the newest pair sent since the last one is its own. Returns the slot, -1: none.
    int Show(uint32_t index) {
        int best = -1;
        for (int i = 0; i < Slots; ++i)
            if (pairs_[i].submitted && !pairs_[i].numbered && (best < 0 || pairs_[i].order > pairs_[best].order)) best = i;
        for (int i = 0; i < Slots; ++i)
            if (i != best && pairs_[i].submitted && !pairs_[i].numbered) pairs_[i] = Pair{};
        if (best >= 0) Number(pairs_[best], index);
        return best;
    }

    // Frame `index`'s pair, read by the GPU until `read_until`; -1: none.
    int Take(uint32_t index, int64_t oldest, uint64_t read_until) {
        for (int i = 0; i < Slots; ++i) {
            Pair& p = pairs_[i];
            if (!p.numbered || p.index != index || p.time < oldest) continue;
            p.taken = true;
            p.read_until = read_until;
            return i;
        }
        return -1;
    }

    const Pair& operator[](int slot) const { return pairs_[slot]; }
    void Clear() {
        for (Pair& p : pairs_) p = Pair{};
    }

private:
    void Number(Pair& p, uint32_t index) {
        // A number that comes again (a level load may start the count anew): the older pair is no longer the frame's.
        for (Pair& o : pairs_)
            if (&o != &p && o.numbered && o.index == index) o.numbered = false, o.taken = true;
        p.numbered = true;
        p.index = newest_ = index;
    }

    Pair pairs_[Slots];
    uint64_t order_ = 0;
    uint32_t newest_ = 0;
};

}  // namespace hsf::reflex2
