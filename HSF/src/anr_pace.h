// The wait at the start of a real frame while ANR makes the generated ones. Reflex times its own sleep by the work of the game's D3D12 device, and ANR works on a Vulkan
// device of its own, which Reflex does not count: it takes the GPU for half idle and never sleeps, frames queue up, and the game answers about one real frame later than
// with DLSS-G or XeMFG. So HSF waits itself, after Reflex, from what the driver says about the last frames: how long each one stood in the queue before the GPU began it.
// With the other engines nothing here runs. 64-bit only (Streamline). For the two D3D12 routes, on the thread that sleeps on Reflex. Not for the helper: it presents for a
// game in another process, so its report says nothing about that game's queue.
#pragma once

#include <windows.h>

#include <sl.h>
#include <sl_reflex.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>

namespace hsf::anr::pace {

// One real frame, in milliseconds. The driver's report runs on another clock than QueryPerformanceCounter, so only the last three are the report's, and are only ever
// compared with each other; `start` is HSF's own.
struct Frame {
  uint64_t id = 0;
  double start = 0;      // the game was let go to begin it (Starts)
  double handed = 0;     // its first work reached the queue
  double gpu_start = 0;  // the GPU began it
  double gpu_end = 0;
};

// The queue is kept this long, not empty: an empty one would leave the GPU waiting for the game, and that costs frames. DLSS-G under Reflex keeps about as much.
constexpr double QUEUE_MS = 2.0;
constexpr size_t FRAMES = 8;            // the newest ones looked at
constexpr uint64_t OLDEST_REPORT = 8;   // a report further behind than this many frames says nothing about now
constexpr double LONGEST_MS = 50.0;     // never hold the game longer

struct Plan {
  double wait = 0;      // milliseconds from `now`
  double queue = 0;     // how long the last frames stood in the queue
  double interval = 0;  // from one real frame to the next on the GPU
};

// frames: finished ones, oldest first. next: the number of the frame about to start.
// Each frame in the report foretells the queue of the next one: it stood `queue` long, the GPU takes `interval` a frame, so a frame begun `next - id` intervals later
// stands as long. Only time in which the GPU was still at the frame before counts as queue. A fixed delay before the GPU
// begins is none, and waiting for that to go away would slow the game down without end. Beginning it `queue - QUEUE_MS` later than that leaves QUEUE_MS. A game that does not fill the GPU has no queue, and gets no wait.
inline Plan Next(const Frame* frames, size_t count, uint64_t next, double now) {
  Plan plan;
  if (count > FRAMES) {
    frames += count - FRAMES;
    count = FRAMES;
  }
  if (count < 3) return plan;
  const Frame &first = frames[0], &last = frames[count - 1];
  if (next <= last.id || next - last.id > OLDEST_REPORT || last.id <= first.id) return plan;
  plan.interval = (last.gpu_end - first.gpu_end) / static_cast<double>(last.id - first.id);
  // The usual frame, not the average: after a hitch the average stays long for as many frames as are looked at, and the game would be held for a hitch that is over.
  double each[FRAMES] = {};
  for (size_t i = 1; i < count; ++i) each[i - 1] = (frames[i].gpu_end - frames[i - 1].gpu_end) / static_cast<double>(std::max<uint64_t>(frames[i].id - frames[i - 1].id, 1));
  std::sort(each, each + count - 1);
  plan.interval = std::min(plan.interval, each[(count - 1) / 2]);
  if (plan.interval <= 0 || plan.interval > 100) return plan;
  double start = 0;
  constexpr size_t NEWEST = 4;
  const size_t used = std::min(count, NEWEST);
  for (size_t i = count - used; i < count; ++i) {
    const double queue = i == 0 ? 0 : std::max(0.0, std::min(frames[i].gpu_start, frames[i - 1].gpu_end) - frames[i].handed);
    plan.queue += queue / static_cast<double>(used);
    start += (frames[i].start + static_cast<double>(next - frames[i].id) * plan.interval + queue - QUEUE_MS) / static_cast<double>(used);
  }
  plan.wait = std::clamp(start - now, 0.0, std::min(plan.interval, LONGEST_MS));
  return plan;
}

// Waiting must shorten the queue. When it does not, the report's numbers are not a queue, and waiting for them only slows the game down, more with every frame (seen with the
// helper: 20 fps). Then HSF lets go, and tries again later, each time twice as much later.
class Guard {
 public:
  // The wait this frame may have.
  double Allow(const Plan& plan, double now) {
    if (now < off_until_) return 0;
    if (plan.wait <= 0 || plan.queue <= QUEUE_MS + NEAR_MS) {
      above_ = 0;
      return plan.wait;
    }
    if (++above_ < PATIENCE) return plan.wait;
    above_ = 0;
    ++gave_up_;
    off_until_ = now + pause_;
    pause_ = std::min(pause_ * 2, 600000.0);
    return 0;
  }
  int GaveUp() const { return gave_up_; }

 private:
  static constexpr double NEAR_MS = 1.0;
  static constexpr int PATIENCE = 20;  // frames in a row; the report is two or three behind, and a queue is gone within about eight
  int above_ = 0, gave_up_ = 0;
  double off_until_ = 0, pause_ = 10000;
};

// When HSF let each of the last frames go, by its number.
class Starts {
 public:
  void Add(uint64_t id, double at) { ring_[id % SIZE] = {id, at}; }
  double Of(uint64_t id) const { return ring_[id % SIZE].id == id ? ring_[id % SIZE].at : 0; }  // 0: not known

 private:
  static constexpr size_t SIZE = 64;  // as many as the report holds
  struct {
    uint64_t id = 0;
    double at = 0;
  } ring_[SIZE];
};

// The finished frames of Streamline's report, oldest first, up to `most` of the newest. Frames numbered `next` or later are not the game's: the driver sends some.
inline size_t Finished(const sl::ReflexState& state, const Starts& starts, uint64_t next, Frame* out, size_t most) {
  size_t count = 0;
  if (!state.latencyReportAvailable) return 0;
  for (const sl::ReflexReport& r : state.frameReport) {
    if (r.frameID == 0 || r.frameID >= next || r.osRenderQueueStartTime == 0 || r.gpuRenderStartTime == 0 || r.gpuRenderEndTime < r.gpuRenderStartTime) continue;
    const double start = starts.Of(r.frameID);
    if (start == 0) continue;
    const Frame frame{r.frameID, start, static_cast<double>(r.osRenderQueueStartTime) / 1000.0, static_cast<double>(r.gpuRenderStartTime) / 1000.0,
                      static_cast<double>(r.gpuRenderEndTime) / 1000.0};
    size_t at = count;
    while (at > 0 && out[at - 1].id > frame.id) --at;
    if (count == most) {
      if (at == 0) continue;  // older than all of them
      std::move(out + 1, out + at, out);
      out[at - 1] = frame;
    } else {
      std::move_backward(out + at, out + count, out + count + 1);
      out[at] = frame;
      ++count;
    }
  }
  return count;
}

inline double NowMs() {
  static const double to_ms = [] {
    LARGE_INTEGER frequency;
    QueryPerformanceFrequency(&frequency);
    return 1000.0 / static_cast<double>(frequency.QuadPart);
  }();
  LARGE_INTEGER counter;
  QueryPerformanceCounter(&counter);
  return static_cast<double>(counter.QuadPart) * to_ms;
}

inline void WaitMs(double ms) {
  static const HANDLE timer = [] {
    const HANDLE fine = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    return fine != nullptr ? fine : CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_ALL_ACCESS);  // before Windows 10 1803
  }();
  LARGE_INTEGER due;
  due.QuadPart = -static_cast<LONGLONG>(ms * 10000.0);
  if (timer != nullptr && SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE)) WaitForSingleObject(timer, static_cast<DWORD>(LONGEST_MS) + 10);
}

// Right after slReflexSleep and before the frame's simulation start marker, only while ANR makes the frames (anr::Making). next: the number of that frame's token.
// Always the same thread. `log` gets a line every 5 s.
inline void Hold(PFun_slReflexGetState* get_state, uint64_t next, void (*log)(const char* text)) {
  if (get_state == nullptr) return;
  static sl::ReflexState state;  // large: not on the stack
  static Starts starts;
  static Guard guard;
  static double said = 0, queue = 0, waited = 0, asked = 0;
  static uint32_t frames = 0, planned = 0;
  const double before = NowMs();
  state = {};
  Frame finished[FRAMES];
  const size_t count = get_state(state) == sl::Result::eOk ? Finished(state, starts, next, finished, FRAMES) : 0;
  const double now = NowMs();
  const Plan plan = Next(finished, count, next, now);
  const double wait = guard.Allow(plan, now);
  if (wait > 0.05) WaitMs(wait);
  const double after = NowMs();
  starts.Add(next, after);
  ++frames;
  planned += plan.interval > 0;
  queue += plan.queue;
  asked += now - before;
  waited += after - now;
  if (said == 0) said = after;
  if (after - said < 5000) return;
  char text[300];
  std::snprintf(text, sizeof(text), "ANR: HSF holds the real frames back, as Reflex does not see ANR's work: %.1f ms a frame on average, queue before the GPU %.1f ms, %u of %u frames planned, asking takes %.2f ms, let go %d times as it did not help",
                waited / frames, queue / std::max(planned, 1u), planned, frames, asked / frames, guard.GaveUp());
  if (log != nullptr) log(text);
  said = after;
  queue = waited = asked = 0;
  frames = planned = 0;
}

}  // namespace hsf::anr::pace
