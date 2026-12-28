// Whether plain shaders would be faster than the tensor cores on this card for XeMFG's network. Advice for the menu only: the tensor cores stay on
// whatever it says, and only the player turns them off (HSF.ini XemfgTensor=0). No Direct3D here, so the rule is tested on its own
// (tests/tensor_choice_test.cpp).
//
// For the test, every other real frame runs on shaders while the player plays: the picture is the same, value for value, so nothing is seen. XeFG's GPU time
// of each generated frame comes back from the timer in xmx.cpp. The first generated frame of a real frame costs more than the others, so the two
// kinds are kept apart, and medians keep a hitch out of the answer. Then every frame is on the tensor cores again. It starts over when the picture's size or the
// multiplier changes. Nothing is saved: a new driver, card or setting is measured like any other launch, in a few seconds.
#pragma once

#include <algorithm>
#include <cstdint>
#include <vector>

namespace hsf::xmx::tensor {

class Choice {
 public:
  static constexpr uint32_t kWarmUp = 30;    // real frames before the first that counts
  static constexpr uint32_t kSamples = 60;   // of each kind, on each of the two
  static constexpr uint32_t kGiveUp = 1200;  // real frames without an answer (no GPU times come): the test ends without one
  static constexpr double kWorthIt = 0.97;   // the shaders must take less than this much of the tensor cores' time to be called faster

  // A new real frame that gets `frames` generated ones of this size.
  void NextFrame(uint32_t width, uint32_t height, uint32_t frames) {
    if (width != width_ || height != height_ || frames != frames_) {
      width_ = width;
      height_ = height;
      frames_ = frames;
      Restart();
    }
    ++real_;
    if (real_ > kGiveUp) decided_ = true;
    tensor_ = decided_ || real_ <= kWarmUp || real_ % 2 == 0;
  }
  // What this real frame's generated ones run on: the tensor cores, but for the test's own shader frames.
  bool Tensor() const { return tensor_; }
  // The answer: shaders would be clearly faster here. False until decided.
  bool ShadersFaster() const { return shaders_faster_; }
  bool Decided() const { return decided_; }
  // Goes with a generated frame's time: what it ran on, and which measurement it belongs to. 0: not wanted.
  uint32_t Tag(bool first) const {
    if (decided_ || real_ <= kWarmUp) return 0;
    return run_ << 3 | (first ? 4u : 0u) | (tensor_ ? 2u : 0u) | 1u;
  }
  // A time that came back. True when it settled the answer.
  bool Add(uint32_t tag, uint64_t nanoseconds) {
    if ((tag & 1u) == 0 || tag >> 3 != run_ || decided_) return false;
    auto& list = times_[tag >> 1 & 1u][tag >> 2 & 1u];
    if (list.size() < kSamples) list.push_back(nanoseconds);
    for (const auto& side : times_)
      if (side[1].size() < kSamples || (frames_ > 1 && side[0].size() < kSamples)) return false;
    for (int i = 0; i < 2; ++i) milliseconds_[i] = PerFrame(i);
    shaders_faster_ = milliseconds_[0] < milliseconds_[1] * kWorthIt;
    tensor_ = true;
    return decided_ = true;
  }
  // GPU time of one generated frame, the first one's share included; 0 until decided.
  double Milliseconds(bool tensor) const { return milliseconds_[tensor ? 1 : 0]; }
  uint32_t Width() const { return width_; }
  uint32_t Height() const { return height_; }
  uint32_t Frames() const { return frames_; }
  void Restart() {
    run_ = (run_ + 1) & 0xFFFFFFu;
    real_ = 0;
    decided_ = shaders_faster_ = false;
    tensor_ = true;
    milliseconds_[0] = milliseconds_[1] = 0;
    for (auto& side : times_)
      for (auto& list : side) list.clear();
  }

 private:
  static double Median(std::vector<uint64_t>& list) {
    if (list.empty()) return 0;
    const auto middle = list.begin() + static_cast<ptrdiff_t>(list.size() / 2);
    std::nth_element(list.begin(), middle, list.end());
    return static_cast<double>(*middle);
  }
  double PerFrame(int side) { return frames_ == 0 ? 0.0 : (Median(times_[side][1]) + Median(times_[side][0]) * (frames_ - 1)) / frames_ / 1e6; }

  uint32_t width_ = 0, height_ = 0, frames_ = 0;
  uint32_t run_ = 0, real_ = 0;
  bool decided_ = false, tensor_ = true, shaders_faster_ = false;
  double milliseconds_[2]{};              // [shaders, tensor cores]
  std::vector<uint64_t> times_[2][2];  // [shaders, tensor cores][later frames, first frame]
};

}  // namespace hsf::xmx::tensor
