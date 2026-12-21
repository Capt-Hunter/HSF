// Offline test of how Reflex 2's warp turns a picture of frame generation (src/reflex2/camera.cpp), no game and no GPU: made-up cameras, mouse and stick. Checks that a
// steady turn is carried on as before, that the guess past the newest camera shrinks when the turn slows down and ends when the mouse or the stick stops, and that a fast
// flick counts as a turn while a real cut does not. reflex2_turn_test.exe; exit code 0 = passed.
#include "../src/reflex2/camera.h"
#include "../src/reflex2/camera_input.h"
#include "../src/reflex2/feed.h"
#include "../src/reflex2/lead_book.h"
#include "../src/reflex2/mouse.h"
#include "../src/reflex2/settings.h"

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace hsf::reflex2 {
Settings g_settings;
Mouse g_input;
void logf(Log, const char*, ...) {}
namespace hooks {
Info g_info;
bool frame_ref(uint32_t, int64_t&, int64_t&, int64_t&) { return false; }
}  // namespace hooks
}  // namespace hsf::reflex2

using namespace hsf::reflex2;

namespace {

int g_failed = 0;
void Check(bool ok, const char* what, double got) {
  std::printf("  %s: %s (%.4f)\n", ok ? "ok" : "FAILED", what, got);
  if (!ok) ++g_failed;
}

constexpr float RAD = 3.14159265f / 180.f, ORBIT = 3.f;
int64_t Ms(double ms) { return int64_t(ms * double(qpc_freq()) / 1000.0); }

uint32_t g_index = 0;

// A third-person camera around a character that stands still, looking `yaw` degrees to the right.
camera::FrameCam Cam(int64_t t, float yaw, float x = 0.f) {
  camera::FrameCam c;
  c.valid = c.has_index = c.orientation_ok = c.position_ok = c.depth_ok = true;
  c.index = ++g_index;
  c.qpc = c.input_qpc = t;
  const float s = std::sin(yaw * RAD), k = std::cos(yaw * RAD);
  c.fwd[0] = s, c.fwd[2] = k;
  c.right[0] = k, c.right[2] = -s;
  c.up[1] = 1.f;
  c.pos[0] = x - ORBIT * s, c.pos[2] = -ORBIT * k;
  c.vfov = 1.f, c.aspect = 16.f / 9.f, c.near_dist = 0.1f;
  return c;
}

enum class Input { none, mouse, stick };

struct Result { float used, free; camera::Motion m; };

// Three cameras 40 ms apart at the given angles, then a guess `ahead` ms past the last one. The mouse or the stick turns evenly until `stop` ms after the last camera
// (below 0: before it), then goes on with `after` times its speed.
Result Guess(float a, float b, float c, double ahead, Input input, double stop, double after) {
  static int64_t start = qpc_now() - Ms(60000);
  start += Ms(2000);  // past every sample of the round before
  const int64_t t0 = start, last = t0 + Ms(80), aim = last + Ms(ahead);
  camera::on_constants(Cam(t0, a));
  camera::on_constants(Cam(t0 + Ms(40), b));
  const auto newest = Cam(last, c);
  camera::on_constants(newest);
  double moved = 0;
  for (double ms = -100; ms <= ahead; ms += 1) {
    const double speed = ms <= stop ? 1.0 : after;
    static int64_t total = 0;
    total += std::llround(3 * speed);
    moved += speed;
    if (input == Input::mouse) camera::record_mouse(last + Ms(ms), total, 0);
    if (input == Input::stick) camera::add_stick(last + Ms(ms), int(20000 * speed), 0);
  }
  camera::MotionOptions options;
  options.in_game = options.careful = true;
  options.orbit = ORBIT;
  Result r{};
  if (!camera::motion_at(aim, camera::pose_of(newest), true, r.m, options)) std::printf("  no motion\n"), ++g_failed;
  r.used = r.m.yaw / RAD, r.free = r.m.free_yaw / RAD;
  return r;
}

// A whole turn as a hand makes it: uneven, about 100 degrees a second at most, 30 real frames a second. The game answers `late` ms after the input and smooths it
// (`smooth`: how much of a frame's turn is left over from the frame before). `script`: the camera turns on its own while the mouse does something else.
// Returns the average error of the turn 16.7 ms past the newest camera, in hundredths of a degree: as used, held back only, and the plain guess.
struct Swing { double used = 0, held = 0, free = 0, by_input = 0; };
// `curve`: the game raises the stick's push to this power (1: not at all).
Swing Hand(Input input, double late, double smooth, bool script, double noise_ms = 0, double curve = 1) {
  static int64_t start = qpc_now() - Ms(300000);
  start += Ms(12000);
  const auto place = [](double ms) { const double t = ms / 1000; return 14 * std::sin(t * 4.1) + 6 * std::sin(t * 10.7 + 1) + 2 * std::sin(t * 23 + 2); };  // degrees
  static int64_t last_input = 0;
  static double sum = 0;
  double fed = -300, yaw = 0, rate = 0;
  // A pushed stick: outside the dead zone, through the curve, at most 220 degrees a second.
  const auto push = [&](double ms) { return std::clamp((place(ms) - place(ms - 1)) * 7, -1.0, 1.0); };
  const auto curved = [&](double from, double to) {
    double turned = 0;
    for (double ms = from; ms < to; ms += 1) turned += std::copysign(std::pow(std::fabs(push(ms)), curve), push(ms)) * 0.22;
    return turned;
  };
  const auto feed = [&](double to) {
    for (; fed <= to; fed += 1) {
      const double speed = (place(fed) - place(fed - 1));  // degrees in this millisecond
      sum += speed * 25;                                   // 25 counts a degree
      if (input == Input::mouse) camera::record_mouse(start + Ms(fed), std::llround(sum), 0);
      const double held = push(fed);
      if (input == Input::stick && curve > 1) camera::add_stick(start + Ms(fed), int(std::copysign(8689 + std::fabs(held) * (32767 - 8689), held)), 0);
      else if (input == Input::stick) camera::add_stick(start + Ms(fed), int(std::clamp(speed * 200000, -32767.0, 32767.0)), 0);
    }
  };
  struct Kept { int64_t aim; float used, held, free; } kept{};
  Swing r;
  int n = 0;
  camera::FrameCam before{};
  const double frame = 1000.0 / 30;
  for (int i = 0; i < 300; ++i) {
    const double t = i * frame + noise_ms * std::sin(i * 2.4);
    feed(t + 3);
    const double fresh = !i ? 0 : curve > 1 ? curved(t - frame - late, t - late) : place(t - late) - place(t - frame - late);
    rate = smooth * rate + (1 - smooth) * fresh;
    yaw = script ? 20 * std::sin(i * 0.21) + 4 * std::sin(i * 0.5) : yaw + rate;
    const auto c = Cam(start + Ms(t), float(yaw));
    camera::on_constants(c);
    if (i > 60) {  // the turn that has come, against the guess
      const double half = (std::atan2(c.fwd[0], c.fwd[2]) - std::atan2(before.fwd[0], before.fwd[2])) / RAD * (double(kept.aim - before.input_qpc) / double(c.input_qpc - before.input_qpc));
      r.used += std::fabs(kept.used - half), r.held += std::fabs(kept.held - half), r.free += std::fabs(kept.free - half);
      ++n;
    }
    feed(t + 17);
    camera::Motion m;
    camera::MotionOptions options;
    options.in_game = options.careful = true;
    options.orbit = ORBIT;
    kept.aim = start + Ms(t + 16.67);
    if (!camera::motion_at(kept.aim, camera::pose_of(c), true, m, options)) std::printf("  no motion\n"), ++g_failed;
    kept.used = m.yaw / RAD, kept.held = m.held_yaw / RAD, kept.free = m.free_yaw / RAD;
    r.by_input += m.by_input / 3;
    before = c;
  }
  r.used *= 100.0 / n, r.held *= 100.0 / n, r.free *= 100.0 / n;
  const auto a = camera::answered();
  std::printf("  off by %.1f, without the input %.1f, plain %.1f; %.0f%% from the input; %.0f ms late, %.0f%% carried over, trusted %.0f%%\n", r.used, r.held, r.free, r.by_input, a.lag_ms[0],
              a.carry[0] * 100, a.share[0] * 100);
  return r;
}

bool Near(float a, float b, float by = 0.1f) { return std::fabs(a - b) <= by; }

}  // namespace

// The pause check: `seconds` of a game at 30 frames a second. The mouse swings left and right `hz` times a second, the camera follows it `late` ms later (0 degrees a count:
// not at all) or turns on its own at `own` degrees a second. Returns the share of the second half in which the player counts as turning the camera.
double Follows(double hz, double late, double degrees, double own, bool stick, double up_limit = 0) {
  camera::input::FollowState state;
  const double step = 1000.0 / 30.0;
  const auto mouse = [&](double t) { return hz > 0 ? 400.0 * std::sin(2.0 * 3.14159265 * hz * t / 1000.0) : 0.0; };
  int yes = 0, n = 0;
  for (int i = 1; i < 120; ++i) {
    const double t = i * step;
    camera::input::Step s;
    s.qpc = Ms(1000.0 + t);
    s.dx = mouse(t) - mouse(t - step);
    s.yaw = degrees * (mouse(t - late) - mouse(t - step - late)) + own * step / 1000.0;
    if (up_limit > 0) s.dy = up_limit;  // pushing up against the limit: the camera does not go up
    s.degrees = std::fabs(s.yaw);
    const int follow = state.observe(s, qpc_freq(), 0.03, -0.03, false, stick, stick);
    if (i >= 60) ++n, yes += follow == 1;
  }
  return double(yes) / n;
}

// Draw ahead: the same hand, a game that answers 20 ms late, and its input moved ahead or not. How much is left to the warp 12.5 ms past the newest camera, and how far
// the view that is shown is from the mouse's (degrees, on average).
struct Led { double warp = 0, error = 0; };
Led Ahead(bool on) {
  static int64_t start = qpc_now() - Ms(150000);
  start += Ms(12000);
  const auto place = [](double ms) { const double t = ms / 1000; return 14 * std::sin(t * 4.1) + 6 * std::sin(t * 10.7 + 1) + 2 * std::sin(t * 23 + 2); };
  constexpr double COUNTS = 25, LATE = 20, FRAME = 1000.0 / 60, AIM = 12.5;
  static double base = 0;
  static LeadBook book;
  LeadRules rules;
  rules.radians = 1 / COUNTS * RAD;
  rules.ahead_ms = AIM;
  double fed = -300;
  const auto counts = [&](double ms) { return base + (place(ms) - place(-300)) * COUNTS; };
  Led r;
  int n = 0;
  struct { bool on = false; double aim, yaw, drawn; } kept;
  for (int i = 0; i < 400; ++i) {
    const double t = i * FRAME;
    for (; fed <= t + 3; fed += 1) {
      camera::record_mouse(start + Ms(fed), std::llround(counts(fed)), 0);
      const int64_t before = book.Lent(), want = on ? LeadTarget(rules, counts(fed) - counts(fed - 12), 12, before) : 0;
      if (book.Take(want)) camera::record_lead(start + Ms(fed), before, want);
    }
    if (kept.on) {  // where the mouse has the camera at that moment, against what was shown
      r.warp += std::fabs(kept.yaw);
      r.error += std::fabs(kept.drawn + kept.yaw - place(kept.aim - LATE));
      ++n;
    }
    const double drawn = place(t - LATE) + double(camera::lead_at(start + Ms(t - LATE))) / COUNTS;
    const auto c = Cam(start + Ms(t), float(drawn));
    camera::on_constants(c);
    camera::MotionOptions options;
    options.in_game = options.careful = true;
    options.orbit = ORBIT;
    camera::Motion m;
    kept.on = i > 100 && camera::motion_at(c.input_qpc + Ms(AIM), camera::pose_of(c), true, m, options);
    kept.aim = t + AIM, kept.yaw = m.yaw / RAD, kept.drawn = drawn;
  }
  if (const int64_t lent = book.Lent(); book.Take(0)) camera::record_lead(start + Ms(fed), lent, 0);  // the mouse rests
  base = counts(400 * FRAME);
  if (n) r.warp /= n, r.error /= n;
  return r;
}

int main() {
  // First, as these are the oldest moments: the input history only goes forward.
  std::printf("The input that makes the next turn (errors in hundredths of a degree)\n");
  const auto better = [](const char* what, const Swing& s, double part) { Check(s.used <= s.held * part, what, s.used / s.held); };
  better("a game that answers at once", Hand(Input::mouse, 0, 0, false), 0.6);
  better("a game that answers 20 ms late", Hand(Input::mouse, 20, 0, false), 0.4);
  better("a game that answers 50 ms late", Hand(Input::mouse, 50, 0, false), 0.4);
  better("a game that smooths the turn", Hand(Input::mouse, 10, 0.5, false), 0.6);
  better("uneven frames", Hand(Input::mouse, 30, 0, false, 4), 0.6);
  better("the stick, 30 ms late and smoothed", Hand(Input::stick, 30, 0.4, false), 0.7);
  better("the stick through a curve, cubed, 30 ms late", Hand(Input::stick, 30, 0, false, 0, 3), 0.6);
  Check(camera::answered().curve[0] >= 2, "  the curve is found", camera::answered().curve[0]);
  better("a camera that turns on its own: no worse", Hand(Input::mouse, 0, 0, true), 1.1);

  std::printf("Draw ahead (degrees on average)\n");
  g_settings.sens_auto = false;
  g_settings.sens_yaw = 1 / 25.f;
  const Led plain = Ahead(false), led = Ahead(true);
  std::printf("  without: the warp turns %.3f, off by %.3f; with: %.3f, off by %.3f\n", plain.warp, plain.error, led.warp, led.error);
  Check(led.warp < 0.55 * plain.warp, "the warp has about a third left to turn", led.warp / plain.warp);
  Check(led.error < plain.error * 1.3 + 0.01, "and the view that is shown is as right as before", led.error / plain.error);
  g_settings.sens_auto = true;

  std::printf("Menu or game (share of the time the player counts as turning the camera)\n");
  const auto share = [](const char* what, double got, double wanted) { Check(std::fabs(got - wanted) < 0.001, what, got); };
  share("slow swings, 30 ms late", Follows(0.5, 30, 0.03, 0, false), 1);
  share("quick swings, 30 ms late", Follows(3, 30, 0.03, 0, false), 1);
  share("quick swings, 60 ms late", Follows(3, 60, 0.03, 0, false), 1);
  share("quick swings while pushing against the upper limit", Follows(3, 30, 0.03, 0, false, 20), 1);
  share("the stick turns the camera", Follows(0, 0, 0, 60, true), 1);
  share("a menu: the mouse moves, the camera does not", Follows(1, 0, 0, 0, false), 0);
  share("a cutscene: the camera turns on its own", Follows(0, 0, 0, 20, false), 0);
  share("a cutscene while the mouse moves", Follows(1, 0, 0, 20, false), 0);

  std::printf("The guess past the newest camera (a turn of 8 degrees in 40 ms, 15 ms ahead: 3 degrees)\n");
  Result r = Guess(0, 8, 16, 15, Input::none, 0, 0);
  Check(r.m.guessed && Near(r.used, 3) && Near(r.free, 3), "a steady turn goes on, no input known", r.used);
  r = Guess(0, 8, 16, 15, Input::mouse, 100, 1);
  Check(Near(r.used, 3), "a steady turn goes on, the mouse too", r.used);
  r = Guess(0, 8, 16, 15, Input::stick, 100, 1);
  Check(Near(r.used, 3), "a steady turn goes on, the stick too", r.used);
  r = Guess(0, 8, 12, 15, Input::none, 0, 0);
  Check(Near(r.free, 1.5f) && r.used > 0.6f && r.used < 1.0f, "a slowing turn: about half", r.used);
  r = Guess(0, 4, 12, 15, Input::none, 0, 0);
  Check(Near(r.used, 3), "a turn that speeds up is not held back", r.used);
  r = Guess(0, 8, 16, 15, Input::mouse, -1, 0);
  Check(Near(r.used, 0) && Near(r.free, 3), "the mouse stopped: no guess", r.used);
  r = Guess(0, 8, 16, 15, Input::mouse, 0, -1);
  Check(Near(r.used, 0, 0.25f), "the mouse went back: no guess", r.used);
  r = Guess(0, 8, 16, 5, Input::mouse, 0, 0);
  Check(Near(r.used, 0), "the mouse stopped with the newest camera, 5 ms ahead: no guess", r.used);
  r = Guess(0, 8, 16, 15, Input::stick, -1, 0);
  Check(Near(r.used, 0), "the stick was let go: no guess", r.used);
  r = Guess(0, 8, 16, 15, Input::stick, 0, -1);
  Check(Near(r.used, 0, 0.25f), "the stick went the other way: no guess", r.used);
  r = Guess(0, 8, 4, 15, Input::none, 0, 0);
  Check(Near(r.free, -1.5f) && Near(r.used, -0.75f), "just turned back: half", r.used);

  std::printf("Fast flicks and cuts\n");
  const int64_t t = qpc_now();
  const auto pose = [&](double ms, float yaw, float x = 0.f) { return camera::pose_of(Cam(t + Ms(ms), yaw, x)); };
  const auto from = pose(0, 0);
  Check(camera::continuous(from, pose(40, 20), ORBIT), "20 degrees: a turn", 20);
  Check(camera::continuous(from, pose(40, 49), ORBIT), "49 degrees around the character: a turn", 49);
  Check(camera::continuous(from, pose(40, 49, 0.6f), ORBIT), "49 degrees while walking: a turn", 49);
  Check(!camera::continuous(from, pose(40, 49, 2.f), ORBIT), "49 degrees with the camera elsewhere: a cut", 49);
  Check(!camera::continuous(from, pose(40, 70), ORBIT), "70 degrees: a cut", 70);
  const auto middle = camera::lerp_pose(from, pose(40, 48), 0.25f, ORBIT);
  Check(Near(std::atan2(middle.fwd[0], middle.fwd[2]) / RAD, 12, 0.05f), "a quarter of a 48 degree flick is 12 degrees", std::atan2(middle.fwd[0], middle.fwd[2]) / RAD);
  r = Guess(0, 8, 48, 15, Input::none, 0, 0);
  Check(Near(r.used, 15), "a flick of 40 degrees is carried on", r.used);

  std::printf(g_failed ? "%d FAILED\n" : "passed\n", g_failed);
  return g_failed ? 1 : 0;
}
