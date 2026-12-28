// The wait HSF adds while ANR makes the frames (src/anr_pace.h), on a small model of a game and a GPU: the queue must go, and the frame rate must stay.
#include "../src/anr_pace.h"

#include <cstdio>
#include <functional>
#include <memory>
#include <vector>

namespace pace = hsf::anr::pace;

namespace {
int g_failures = 0;
void Check(bool ok, const char* what) {
  std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
  if (!ok) ++g_failures;
}

struct Result {
  double fps, lag, queue, wait, worst_lag;
  int gave_up;
};
// A game that needs cpu(n) ms a frame before its work reaches the queue, a GPU that needs gpu(n), and a driver that lets three frames stand in line.
// The report of a frame is there once the GPU is done with it. late: the GPU never begins a frame sooner than this after its work arrives.
// misleading: the report also has the GPU busy until then. Numbers are over the frames from `from` on.
Result Run(bool hold, int frames, int from, const std::function<double(int)>& cpu, const std::function<double(int)>& gpu, double late = 0, bool misleading = false) {
  std::vector<pace::Frame> all(1);
  double now = 1000;
  Result r{};
  double began = 0;
  pace::Guard guard;
  for (int n = 1; n <= frames; ++n) {
    if (n > 3) now = std::max(now, all[n - 3].gpu_end);
    double wait = 0;
    if (hold) {
      std::vector<pace::Frame> done;
      for (int i = std::max(1, n - 60); i < n - (misleading ? 1 : 0); ++i)
        if (all[i].gpu_end <= now) done.push_back(all[i]);
      if (misleading)
        for (pace::Frame& f : done) f.gpu_end = all[f.id + 1].gpu_start;
      wait = guard.Allow(pace::Next(done.data(), done.size(), static_cast<uint64_t>(n), now), now);
    }
    now += wait;
    pace::Frame f;
    f.id = static_cast<uint64_t>(n);
    f.start = now;
    f.handed = now + cpu(n);
    f.gpu_start = std::max(f.handed + late, all[n - 1].gpu_end);
    f.gpu_end = f.gpu_start + gpu(n);
    now = f.handed;
    all.push_back(f);
    if (n == from) began = f.gpu_end;
    if (n > from) {
      r.lag += f.gpu_end - f.start;
      r.worst_lag = std::max(r.worst_lag, f.gpu_end - f.start);
      r.queue += f.gpu_start - f.handed;
      r.wait += wait;
    }
  }
  const double count = frames - from;
  r.fps = 1000 * count / (all.back().gpu_end - began);
  r.gave_up = guard.GaveUp();
  r.lag /= count, r.queue /= count, r.wait /= count;
  return r;
}
void Say(const char* what, const Result& off, const Result& on) {
  std::printf("     %s: %.1f to %.1f fps, lag %.1f to %.1f ms (worst %.1f to %.1f), queue %.1f to %.1f ms, wait %.2f ms, gave up %d\n", what, off.fps, on.fps, off.lag, on.lag, off.worst_lag, on.worst_lag, off.queue, on.queue, on.wait, on.gave_up);
}
double Noise(int n, double size) { return size * (static_cast<double>((n * 7919 + n * n * 31) % 1000) / 500.0 - 1.0); }

void TheModel() {
  const auto fixed = [](double ms) { return [ms](int) { return ms; }; };
  const auto noisy = [](double ms, double by) { return [ms, by](int n) { return ms + Noise(n, by); }; };
  {
    const Result off = Run(false, 600, 100, fixed(2), fixed(10)), on = Run(true, 600, 100, fixed(2), fixed(10));
    Say("GPU at its limit", off, on);
    Check(on.fps > off.fps * 0.995, "a GPU at its limit keeps its frame rate");
    Check(on.lag < off.lag - 8 && on.queue < 3, "and the queue is gone");
  }
  {
    const Result off = Run(false, 2000, 100, noisy(3, 1), noisy(10, 1)), on = Run(true, 2000, 100, noisy(3, 1), noisy(10, 1));
    Say("uneven frames", off, on);
    Check(on.gave_up == 0 && on.fps > off.fps * 0.97 && on.lag < off.lag * 0.75, "uneven frames: under 3% slower, a quarter less lag");
  }
  {
    const Result off = Run(false, 600, 100, fixed(12), fixed(6)), on = Run(true, 600, 100, fixed(12), fixed(6));
    Say("CPU at its limit", off, on);
    Check(on.fps > off.fps * 0.995 && on.wait < 0.1, "a game at its CPU limit is not held");
  }
  {
    const Result off = Run(false, 600, 100, fixed(12), fixed(2), 5), on = Run(true, 600, 100, fixed(12), fixed(2), 5);
    Say("GPU always 5 ms late, but idle", off, on);
    Check(on.fps > off.fps * 0.995 && on.wait < 0.1, "a fixed delay before the GPU is no queue: not held");
  }
  {
    const Result off = Run(false, 3000, 1, fixed(12), fixed(2), 5, true), on = Run(true, 3000, 1, fixed(12), fixed(2), 5, true);
    Say("the same, and the report calls it busy", off, on);
    Check(on.gave_up > 0 && on.gave_up < 4 && on.fps > off.fps * 0.97, "waiting that does not help is given up, and hardly tried again");
  }
  {
    const auto spiky = [](int n) { return n % 60 < 3 ? 25.0 : 10.0; };
    const Result off = Run(false, 3000, 100, fixed(2), spiky), on = Run(true, 3000, 100, fixed(2), spiky);
    Say("a spike a second", off, on);
    Check(on.gave_up == 0 && on.fps > off.fps * 0.97 && on.lag < off.lag * 0.75, "spikes do not make it give up");
  }
  {
    const auto heavier = [](int n) { return n < 300 ? 5.0 : 15.0; };
    const Result on = Run(true, 700, 330, fixed(2), heavier), off = Run(false, 700, 330, fixed(2), heavier);
    Say("30 frames after the GPU's work tripled", off, on);
    Check(on.gave_up == 0 && on.queue < 3 && on.fps > off.fps * 0.99, "work that triples: settled 30 frames later");
  }
  {
    const auto lighter = [](int n) { return n < 300 ? 15.0 : 5.0; };
    const Result on = Run(true, 700, 330, fixed(2), lighter), off = Run(false, 700, 330, fixed(2), lighter);
    Say("30 frames after it fell to a third", off, on);
    Check(on.fps > off.fps * 0.97, "work that falls to a third: full speed 30 frames later");
  }
}

void TheReport() {
  const auto state = std::make_unique<sl::ReflexState>();
  pace::Frame out[pace::FRAMES];
  pace::Starts starts;
  for (uint64_t id = 50; id < 70; ++id) starts.Add(id, 1000.0 + static_cast<double>(id - 50) * 10);
  Check(pace::Finished(*state, starts, 100, out, pace::FRAMES) == 0, "no report: no frames");
  state->latencyReportAvailable = true;
  // Out of order, as the driver's ring is; one frame unfinished, one with a number the game never gave.
  for (int i = 0; i < 20; ++i) {
    sl::ReflexReport& r = state->frameReport[(i * 7) % 20];
    r.frameID = 50 + i;
    r.simStartTime = 1798493871000000 + i * 10000;  // the driver's clock, nothing like HSF's
    r.osRenderQueueStartTime = r.simStartTime + 1000;
    r.gpuRenderStartTime = r.simStartTime + 6000;
    r.gpuRenderEndTime = i == 19 ? 0 : r.simStartTime + 16000;
  }
  state->frameReport[30] = state->frameReport[0];
  state->frameReport[30].frameID = 4000000000;
  const size_t count = pace::Finished(*state, starts, 72, out, pace::FRAMES);
  bool in_order = count == pace::FRAMES;
  for (size_t i = 0; i < count; ++i) in_order = in_order && out[i].id == 61 + i;
  Check(in_order, "the newest finished frames, oldest first, without the unfinished and the foreign one");
  const pace::Plan plan = pace::Next(out, count, 72, 1218);
  Check(plan.interval > 9.99 && plan.interval < 10.01 && plan.queue > 4.99 && plan.queue < 5.01, "10 ms a frame, 5 ms in the queue");
  Check(plan.wait > 4.99 && plan.wait < 5.01, "waits for what is over 2 ms of queue");
  Check(pace::Finished(*state, pace::Starts{}, 72, out, pace::FRAMES) == 0, "frames HSF did not let go itself are left out");
  Check(pace::Finished(*state, starts, 72, out, pace::FRAMES) == count, "and the others are there again");
  Check(pace::Next(out, count, 90, 1218).wait == 0, "reports far behind: no wait");
  Check(pace::Next(out, 2, 72, 1218).wait == 0, "two frames are not enough");
  Check(pace::Next(out, count, 72, 0).wait <= 10.01, "never longer than a frame");
}
}  // namespace

int main() {
  TheModel();
  TheReport();
  std::printf(g_failures == 0 ? "all passed\n" : "%d failed\n", g_failures);
  return g_failures == 0 ? 0 : 1;
}
