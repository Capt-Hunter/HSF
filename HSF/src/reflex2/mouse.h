#pragma once
// Ported from Reflex2Warp v0.6.1 by JeanueOW (MIT, Copyright (c) 2026 JeanueOW; HSF/third_party/reflex2warp/LICENSE) and changed for HSF.
// The add-on's side of the mouse reader (see mouse_link.h).
#include "common.h"
#include "mouse_link.h"

namespace hsf::reflex2 {

class Mouse {
public:
    // Creates the shared block and starts the reader from `folder` (HSF_streamline). Once a run: a failure is in the log, and the warp then follows the game's
    // camera only, which is all a controller needs.
    void start(const wchar_t* folder);
    void stop();
    // Running sums of raw mouse counts (right/down positive).
    void read(int64_t& x, int64_t& y) const {
        const MouseShared* const s = shared_;
        x = s ? s->acc_x : 0;
        y = s ? s->acc_y : 0;
    }
    // A stick of a controller outside XInput is away from the middle. `kind`: pads::Kind + 1.
    bool pad_active(int& kind) const {
        const MouseShared* const s = shared_;
        kind = s ? s->pad_kind : 0;
        return s && s->pad_qpc && ms_since(s->pad_qpc) < 250.0;
    }
    // Where the right stick of that controller is now. False: none was used within the last second.
    bool right_stick(int& x, int& y) const {
        const MouseShared* const s = shared_;
        if (!s || !s->pad_qpc || ms_since(s->pad_qpc) > 1000.0) return false;
        x = s->right_x;
        y = s->right_y;
        return true;
    }
    bool alive();  // the reader's heartbeat moved within the last second

private:
    HANDLE mapping_ = nullptr;
    MouseShared* shared_ = nullptr;
    bool tried_ = false;
    int64_t last_beat_ = -1, last_beat_qpc_ = 0;
};

extern Mouse g_input;

}  // namespace hsf::reflex2
