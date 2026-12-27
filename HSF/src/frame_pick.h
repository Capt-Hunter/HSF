// Which of the game's Streamline frames is being drawn right now, on the in-game route. No Direct3D.
// The threads of a game ask for frame tokens at different times: Gothic 1 Remake's game thread is one or two frames ahead of the thread that draws, and asked for frame 2694 before that one
// asked for 2693. So the newest token asked for says nothing certain. The game's own marker for the start of a present does: what is drawn after frame N's present
// is the next frame. That is the lowest token asked for above N.
#pragma once

#include <cstddef>
#include <cstdint>

namespace hsf {

class FramePick {
 public:
  static constexpr size_t KEPT = 8;
  static constexpr uint32_t MOST_AHEAD = KEPT;  // further above the last present: left over from before the game started counting again
  static constexpr uint64_t GONE_MS = 250;      // no present for this long: not known

  void Asked(const void* token, uint32_t index) {
    if (token == nullptr || index == UINT32_MAX) return;
    for (Entry& e : asked_)
      if (e.token != nullptr && e.index == index) {
        e.token = token;
        return;
      }
    asked_[next_++ % KEPT] = {token, index};
  }
  // At the game's marker, after everything meant for frame `index` itself.
  void Presented(uint32_t index, uint64_t now_ms) {
    if (index == UINT32_MAX) return;
    presented_ = index;
    presented_at_ = now_ms;
    known_ = true;
  }
  // The token of the frame being drawn, and its number. Null: not known.
  const void* Drawn(uint64_t now_ms, uint32_t* index) const {
    if (!known_ || now_ms - presented_at_ > GONE_MS) return nullptr;
    const Entry* pick = nullptr;
    for (const Entry& e : asked_) {
      if (e.token == nullptr || e.index <= presented_ || e.index - presented_ > MOST_AHEAD) continue;
      if (pick == nullptr || e.index < pick->index) pick = &e;
    }
    if (pick == nullptr) return nullptr;
    *index = pick->index;
    return pick->token;
  }
  void Reset() { *this = FramePick{}; }

 private:
  struct Entry {
    const void* token = nullptr;
    uint32_t index = 0;
  };
  Entry asked_[KEPT];
  size_t next_ = 0;
  uint32_t presented_ = 0;
  uint64_t presented_at_ = 0;
  bool known_ = false;
};

}  // namespace hsf
