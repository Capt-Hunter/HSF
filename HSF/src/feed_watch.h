// Whether DLSS-G gets the right data for each real frame, on the in-game route with the game's own frame generation off (HSF hands the data over itself).
// Judged where the game says a frame's present starts: was this frame's data there, and was it this frame's own. No Direct3D, so it is tested on its own.
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <mutex>

namespace hsf {

class FeedWatch {
 public:
  // The game's DLSS data number `serial` went to DLSS-G for real frame `frame`; it took `ms` on the thread that did it.
  void Fed(uint32_t frame, uint64_t serial, double ms) {
    std::lock_guard<std::mutex> lock(mutex_);
    ++feeds_;
    worst_feed_ms_ = std::max(worst_feed_ms_, ms);
    ring_[frame % RING] = {frame, serial, true};
  }
  // The same data for the same frame again: left out.
  void Skipped() {
    std::lock_guard<std::mutex> lock(mutex_);
    ++skipped_;
  }
  // The game starts to present real frame `frame`, with `latest` the newest DLSS data there is. False when this frame was seen already.
  bool PresentStart(uint32_t frame, uint64_t latest, double now_ms) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (seen_ && frame == last_frame_) return false;
    const Entry& e = ring_[frame % RING];
    if (!e.used || e.frame != frame) ++none_;
    else if (e.serial >= latest) ++own_;
    else ++late_;
    ++frames_;
    if (seen_) {
      const double ms = now_ms - last_ms_;
      // Uneven: half again as long as the frames around it.
      if (average_ms_ > 0 && ms > 1.5 * average_ms_) ++uneven_;
      average_ms_ = average_ms_ > 0 ? average_ms_ + (ms - average_ms_) * 0.05 : ms;
      worst_ms_ = std::max(worst_ms_, ms);
    }
    seen_ = true;
    last_frame_ = frame;
    last_ms_ = now_ms;
    return true;
  }
  // One line about the time since the last one, and starts again. False when there is nothing to say.
  bool Report(char* text, size_t size) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (frames_ == 0 && feeds_ == 0) return false;
    if (frames_ == 0) {
      std::snprintf(text, size, "feed: %u times, %u repeats left out, worst %.1f ms; the game does not say when it presents, so whose data each frame got is not known", feeds_, skipped_, worst_feed_ms_);
    } else {
      std::snprintf(text, size, "feed: %u real frames, %u with their own data, %u with an older frame's, %u with none; fed %u times, %u repeats left out, worst %.1f ms; real frame %.1f ms, worst %.1f, %u uneven",
                    frames_, own_, late_, none_, feeds_, skipped_, worst_feed_ms_, average_ms_, worst_ms_, uneven_);
    }
    frames_ = own_ = late_ = none_ = feeds_ = skipped_ = uneven_ = 0;
    worst_feed_ms_ = worst_ms_ = 0;
    return true;
  }

 private:
  static constexpr size_t RING = 16;
  struct Entry {
    uint32_t frame = 0;
    uint64_t serial = 0;
    bool used = false;
  };
  std::mutex mutex_;
  Entry ring_[RING];
  bool seen_ = false;
  uint32_t last_frame_ = 0;
  double last_ms_ = 0, average_ms_ = 0, worst_ms_ = 0, worst_feed_ms_ = 0;
  uint32_t frames_ = 0, own_ = 0, late_ = 0, none_ = 0, feeds_ = 0, skipped_ = 0, uneven_ = 0;
};

}  // namespace hsf
