// Offline test of how Reflex 2 measures the camera's pitch and field of view from the picture (src/reflex2/turn_view.h), no game and no GPU. turn_view_test.exe; exit
// code 0 = passed. The cameras are built like the warp's own (warp.cpp view_cameras: DirectXMath, looking along yaw and pitch with the world's up), so a sign that
// differs between the two shows here.
#include "../src/reflex2/turn_view.h"

#include <DirectXMath.h>

#include <chrono>
#include <cstdio>
#include <random>
#include <vector>

using namespace DirectX;
using hsf::reflex2::SolveTurn;
using hsf::reflex2::TurnPoint;
using hsf::reflex2::TurnView;
using hsf::reflex2::ViewBook;

namespace {
constexpr float kDeg = 57.2957795f;
constexpr float kWidth = 3440, kHeight = 1440, kPixel = 2.0f / kHeight;
int g_failed = 0;
void Check(bool ok, const char* what, float got, float want) {
    std::printf("%s %s: %.2f (%.2f)\n", ok ? "ok  " : "FAIL", what, got, want);
    if (!ok) ++g_failed;
}

struct Scene {
    float vfov = 50, noise = 0.7f, hands = 0.10f, wrong = 0.05f;  // degrees; pixels; shares of the points
    float walk = 0.0f;       // units to the side per frame; the scenery is 2 to 60 units away
    bool wall = false;       // everything 4 units away
    float lost = 0.0f;       // the flow finds this share less than the real motion at 100 pixels, in proportion below
};

XMMATRIX View(float yaw, float pitch, XMVECTOR eye) {
    return XMMatrixLookToLH(eye, XMVectorSet(std::sin(yaw) * std::cos(pitch), std::sin(pitch), std::cos(yaw) * std::cos(pitch), 0), XMVectorSet(0, 1, 0, 0));
}

std::vector<TurnPoint> Shoot(const Scene& s, float yaw, float pitch, float dyaw, float dpitch, std::mt19937& random) {
    std::uniform_real_distribution<float> any(0.0f, 1.0f);
    std::normal_distribution<float> off(0.0f, s.noise);
    const float t = std::tan(0.5f * s.vfov / kDeg), aspect = kWidth / kHeight;
    const XMVECTOR eye = XMVectorSet(s.walk * std::cos(yaw), 0, -s.walk * std::sin(yaw), 0);
    const XMMATRIX now = View(yaw, pitch, eye), before = View(yaw - dyaw, pitch - dpitch, XMVectorZero());
    const XMMATRIX back = XMMatrixInverse(nullptr, now);
    std::vector<TurnPoint> out;
    for (int gy = 0; gy < 36; ++gy)
        for (int gx = 0; gx < 64; ++gx) {
            const float x = ((gx + 0.5f) / 32 - 1) * aspect, y = 1 - (gy + 0.5f) / 18;
            // A floor below, a wall far off, and things in between.
            const float z = s.wall ? 4.0f : std::min(60.0f, y < -0.1f ? 2.0f / -y : 5.0f + 55.0f * any(random));
            const XMVECTOR world = XMVector3TransformCoord(XMVectorSet(x * t * z, y * t * z, z, 1), back);
            XMFLOAT3 was;
            XMStoreFloat3(&was, XMVector3TransformCoord(world, before));
            float dx = was.x / was.z / t - x, dy = was.y / was.z / t - y;
            const float px = std::hypot(dx, dy) / kPixel, found = 1 - s.lost * std::min(px / 100, 1.0f);
            dx *= found, dy *= found;
            float w = 1 / z;
            if (y < -0.4f && x > 0.2f && x < 0.2f + 20 * s.hands) dx = dy = 0, w = 2;
            if (any(random) < s.wrong) dx = 0.2f * (any(random) - 0.5f), dy = 0.2f * (any(random) - 0.5f);
            out.push_back({x, y, dx + off(random) * kPixel, dy + off(random) * kPixel, w});
        }
    return out;
}

// The player looks around; the camera really looks `pitch` up when the mouse adds up to 0. Returns what the book says at the end.
struct Found { float vfov, pitch, want; };
Found Play(const Scene& s, float pitch, float swing, int turns, ViewBook& book, unsigned seed = 3) {
    std::mt19937 random(seed);
    std::uniform_real_distribution<float> any(-1.0f, 1.0f);
    float mouse = 0;
    for (int i = 0; i < turns; ++i) {
        const float dyaw = (any(random) > 0 ? 1.0f : -1.0f) * (0.6f + 0.8f * std::fabs(any(random))) / kDeg;
        const float next = swing / kDeg * std::sin(i * 0.3f), dpitch = next - mouse;
        mouse = next;
        const auto points = Shoot(s, 1.0f, pitch / kDeg + mouse, dyaw, dpitch, random);
        book.Turn(SolveTurn(points.data(), int(points.size()), book.tan_half() * book.tan_half(), kPixel), mouse, kPixel);
    }
    return {2 * std::atan(book.tan_half()) * kDeg, book.Pitch(mouse) * kDeg, pitch + mouse * kDeg};
}

void Case(const char* what, const Scene& s, float pitch, float swing, float fov_off, float pitch_off) {
    ViewBook book;
    const Found f = Play(s, pitch, swing, 60, book);
    std::printf("%s\n", what);
    Check(book.view_ok() && std::fabs(f.vfov - s.vfov) <= fov_off, "  field of view", f.vfov, s.vfov);
    Check(book.pitch_ok() && std::fabs(f.pitch - f.want) <= pitch_off, "  pitch", f.pitch, f.want);
}
}  // namespace

int main() {
    Case("looking straight ahead", {}, 0, 0, 3, 2);
    Case("looking down 30 degrees", {}, -30, 0, 3, 3);
    Case("looking up 25 degrees and around", {}, 25, 12, 3, 3);
    { Scene s; s.vfov = 75; Case("a wide field of view", s, -20, 8, 4, 3); }
    { Scene s; s.vfov = 38; Case("a narrow field of view", s, -20, 8, 4, 4); }
    { Scene s; s.walk = 0.03f; Case("walking to the side all the time", s, -20, 8, 4, 4); }
    { Scene s; s.wall = true; Case("a wall in front", s, -20, 8, 4, 4); }
    { Scene s; s.noise = 2; s.wrong = 0.2f; s.hands = 0.12f; Case("bad flow", s, -20, 8, 4, 4); }
    { Scene s; s.lost = 0.15f; Case("flow that finds too little in fast parts", s, -20, 8, 9, 5); }
    {
        // A cutscene leaves the camera looking elsewhere: the next turns say so.
        ViewBook book;
        Play({}, -20, 5, 40, book);
        const Found f = Play({}, 15, 5, 6, book, 9);
        Check(std::fabs(f.pitch - f.want) < 5, "the game moved the camera itself, six turns later", f.pitch, f.want);
    }
    {
        ViewBook book;
        Check(!book.pitch_ok() && book.Pitch(0.5f) == 0.0f, "nothing measured yet: no roll", book.Pitch(0.5f), 0);
        std::mt19937 random(1);
        std::vector<TurnPoint> junk;
        std::uniform_real_distribution<float> any(-1.0f, 1.0f);
        for (int i = 0; i < 60; ++i) {
            junk.clear();
            for (int k = 0; k < 2304; ++k) junk.push_back({2.39f * any(random), any(random), 0.05f * any(random), 0.05f * any(random), std::fabs(any(random))});
            book.Turn(SolveTurn(junk.data(), int(junk.size()), 0.33f, kPixel), 0, kPixel);
        }
        Check(!book.pitch_ok() && !book.view_ok(), "random motion says nothing", float(book.view_turns()), 0);
    }
    {
        std::mt19937 random(1);
        const auto points = Shoot({}, 1, -0.3f, 0.015f, 0, random);
        const auto from = std::chrono::steady_clock::now();
        float sum = 0;
        for (int i = 0; i < 50; ++i) sum += SolveTurn(points.data(), int(points.size()), 0.33f, kPixel).q;
        std::printf("one turn takes %.3f ms (%.1f)\n", std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - from).count() / 50, sum);
    }
    std::printf(g_failed ? "%d FAILED\n" : "passed\n", g_failed);
    return g_failed ? 1 : 0;
}
