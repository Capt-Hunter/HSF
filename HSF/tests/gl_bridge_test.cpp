// Offline test of the OpenGL bridge (gl_bridge.h) on an OpenGL window of its own, no game or ReShade needed. Every frame has its own colours, and
// what reaches D3D11 is read back and compared: the right frame, the right way up, with flow and depth, and the game's OpenGL state left alone.
// Then a new window size, and a signal left out on purpose: the bridge must let D3D11 go by itself and carry on.
// Usage: gl_bridge_test.exe [frames]. Runs with a plain window and with a multisampled one.
#include "../src/gl_bridge.h"

#include <windows.h>

#include <GL/gl.h>
#include <d3d11_4.h>
#include <wrl/client.h>

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

using Microsoft::WRL::ComPtr;

namespace {

constexpr GLenum MULTISAMPLE = 0x809D, FRAMEBUFFER_SRGB = 0x8DB9, READ_FRAMEBUFFER_BINDING = 0x8CAA, DRAW_FRAMEBUFFER_BINDING = 0x8CA6, SAMPLES = 0x80A9;
constexpr GLenum RG16F = 0x822F, R32F = 0x822E, RG = 0x8227, RED = 0x1903;

int g_failed = 0;
void Expect(bool ok, const char* what) {
  if (ok) return;
  ++g_failed;
  std::printf("FAIL: %s\n", what);
}

struct Window {
  HWND window = nullptr;
  HDC dc = nullptr;
  HGLRC context = nullptr;
};

LRESULT CALLBACK Proc(HWND w, UINT m, WPARAM a, LPARAM b) { return DefWindowProcW(w, m, a, b); }

Window MakeWindow(int width, int height, int samples) {
  static const bool registered = [] {
    WNDCLASSW c{};
    c.style = CS_OWNDC;
    c.lpfnWndProc = Proc;
    c.lpszClassName = L"hsf gl_bridge_test";
    return RegisterClassW(&c) != 0;
  }();
  (void)registered;
  const auto open = [&] { return CreateWindowExW(WS_EX_NOACTIVATE, L"hsf gl_bridge_test", L"", WS_POPUP, 0, 0, width, height, nullptr, nullptr, nullptr, nullptr); };
  PIXELFORMATDESCRIPTOR format{sizeof(format), 1, PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER, PFD_TYPE_RGBA, 32};
  Window out;
  out.window = open();
  out.dc = GetDC(out.window);
  SetPixelFormat(out.dc, ChoosePixelFormat(out.dc, &format), &format);
  out.context = wglCreateContext(out.dc);
  wglMakeCurrent(out.dc, out.context);
  if (samples <= 1) return out;
  // A multisampled format can only be asked for with a context current, and a window takes one format in its life: so a second window.
  using ChooseFn = BOOL(WINAPI*)(HDC, const int*, const FLOAT*, UINT, int*, UINT*);
  const auto choose = reinterpret_cast<ChooseFn>(wglGetProcAddress("wglChoosePixelFormatARB"));
  const int wanted[] = {0x2001, 1, 0x2010, 1, 0x2011, 1, 0x2013, 0x202B, 0x2014, 32, 0x2041, 1, 0x2042, samples, 0};
  int picked = 0;
  UINT count = 0;
  if (choose == nullptr || !choose(out.dc, wanted, nullptr, 1, &picked, &count) || count == 0) return Window{};
  Window ms;
  ms.window = open();
  ms.dc = GetDC(ms.window);
  SetPixelFormat(ms.dc, picked, &format);
  ms.context = wglCreateContext(ms.dc);
  wglMakeCurrent(ms.dc, ms.context);
  wglDeleteContext(out.context);
  DestroyWindow(out.window);
  return ms;
}

void CloseWindowOf(Window& w) {
  wglMakeCurrent(nullptr, nullptr);
  wglDeleteContext(w.context);
  DestroyWindow(w.window);
  w = Window{};
}

// One pixel of a D3D11 texture, as bytes.
struct Reader {
  ComPtr<ID3D11Texture2D> staging;
  D3D11_MAPPED_SUBRESOURCE mapped{};
  ComPtr<ID3D11DeviceContext> context;
  explicit Reader(ID3D11Texture2D* texture) {
    if (texture == nullptr) return;
    ComPtr<ID3D11Device> device;
    texture->GetDevice(&device);
    device->GetImmediateContext(&context);
    D3D11_TEXTURE2D_DESC d{};
    texture->GetDesc(&d);
    d.Usage = D3D11_USAGE_STAGING;
    d.BindFlags = d.MiscFlags = 0;
    d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (FAILED(device->CreateTexture2D(&d, nullptr, &staging))) return;
    context->CopyResource(staging.Get(), texture);
    if (FAILED(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped))) mapped.pData = nullptr;
  }
  ~Reader() {
    if (mapped.pData != nullptr) context->Unmap(staging.Get(), 0);
  }
  const uint8_t* At(int x, int y, int bytes) const {
    return mapped.pData == nullptr ? nullptr : static_cast<const uint8_t*>(mapped.pData) + static_cast<size_t>(y) * mapped.RowPitch + static_cast<size_t>(x) * bytes;
  }
};

bool Is(const uint8_t* p, int r, int g, int b) { return p != nullptr && std::abs(p[0] - r) <= 1 && std::abs(p[1] - g) <= 1 && std::abs(p[2] - b) <= 1; }

GLuint DataTexture(GLenum format, GLenum channels, int width, int height) {
  GLuint name = 0;
  glGenTextures(1, &name);
  glBindTexture(GL_TEXTURE_2D, name);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
  glTexImage2D(GL_TEXTURE_2D, 0, static_cast<GLint>(format), width, height, 0, channels, GL_FLOAT, nullptr);
  glBindTexture(GL_TEXTURE_2D, 0);
  return name;
}

void FillFirstRows(GLuint name, GLenum channels, int width, int height, float first, float rest) {
  const int parts = channels == RG ? 2 : 1;
  float* const pixels = new float[static_cast<size_t>(width) * height * parts];
  for (int y = 0; y < height; ++y)
    for (int x = 0; x < width * parts; ++x) pixels[(static_cast<size_t>(y) * width) * parts + x] = y < height / 2 ? first : rest;
  glBindTexture(GL_TEXTURE_2D, name);
  glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, width, height, channels, GL_FLOAT, pixels);
  glBindTexture(GL_TEXTURE_2D, 0);
  delete[] pixels;
}

void Run(int samples, int frames) {
  std::printf("-- window with %d sample(s)\n", samples);
  int width = 640, height = 360;
  Window w = MakeWindow(width, height, samples);
  if (w.context == nullptr) {
    Expect(false, "no window with that many samples");
    return;
  }
  GLint real_samples = 0;
  glGetIntegerv(SAMPLES, &real_samples);
  std::printf("OpenGL %s, %d sample(s)\n", reinterpret_cast<const char*>(glGetString(GL_VERSION)), real_samples);
  Expect(samples <= 1 ? real_samples <= 1 : real_samples > 1, "the window's sample count");
  if (samples > 1) glEnable(MULTISAMPLE);

  char error[320] = "";
  const int owner = 0;
  if (!hsf::gl::Start(&owner, error, sizeof(error))) {
    std::printf("%s\n", error);
    Expect(false, "the bridge starts");
    CloseWindowOf(w);
    return;
  }
  std::printf("shared fences: %s\n", hsf::gl::SameFrame() ? "yes" : "no");
  Expect(hsf::gl::SameFrame(), "shared fences");
  Expect(hsf::gl::Follows(&owner) && !hsf::gl::Follows(&width), "Follows");

  GLuint flow = DataTexture(RG16F, RG, width, height), depth = DataTexture(R32F, RED, width, height);
  int wrong_color = 0, wrong_way = 0, wrong_hudless = 0, wrong_flow = 0, wrong_depth = 0, missing = 0, state_lost = 0;
  double worst_ms = 0, total_ms = 0;
  LARGE_INTEGER rate;
  QueryPerformanceFrequency(&rate);
  for (int i = 0; i < frames; ++i) {
    if (i == frames / 2) {  // a new window size half way
      width = 800, height = 450;
      SetWindowPos(w.window, nullptr, 0, 0, width, height, SWP_NOZORDER | SWP_NOACTIVATE);
      SwapBuffers(w.dc);  // the driver follows the window's size at a present
      glDeleteTextures(1, &flow);
      glDeleteTextures(1, &depth);
      flow = DataTexture(RG16F, RG, width, height), depth = DataTexture(R32F, RED, width, height);
    }
    const int c = 1 + (i * 37) % 250;
    // The picture's top half is (c, 40, 200), its bottom half (c, 200, 40): OpenGL counts rows from the bottom.
    glDisable(FRAMEBUFFER_SRGB);
    glEnable(GL_SCISSOR_TEST);
    glScissor(0, height / 2, width, height / 2);
    glClearColor(c / 255.f, 40 / 255.f, 200 / 255.f, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    glScissor(0, 0, width, height / 2);
    glClearColor(c / 255.f, 200 / 255.f, 40 / 255.f, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    FillFirstRows(flow, RG, width, height, static_cast<float>(c), -1.f);
    FillFirstRows(depth, RED, width, height, c / 256.f, 0.5f);
    // State a game may leave: a tiny scissor box, sRGB writes on, the front buffer to read from.
    glScissor(3, 5, 7, 9);
    glEnable(FRAMEBUFFER_SRGB);
    glReadBuffer(GL_FRONT);

    namespace api = reshade::api;
    const uint32_t w32 = static_cast<uint32_t>(width), h32 = static_cast<uint32_t>(height);
    const hsf::gl::Source picture{hsf::gl::WINDOW_TARGET, GL_BACK, w32, h32, static_cast<uint32_t>(real_samples > 1 ? real_samples : 1), api::format::b8g8r8a8_unorm};
    const hsf::gl::Source motion{GL_TEXTURE_2D, flow, w32, h32, 1, api::format::r16g16_float};
    const hsf::gl::Source real_depth{GL_TEXTURE_2D, depth, w32, h32, 1, api::format::r32_float};
    LARGE_INTEGER from, to;
    QueryPerformanceCounter(&from);
    hsf::gl::BridgeHudless(picture);
    const hsf::vk::Frame f = hsf::gl::Bridge(picture, motion, real_depth);
    QueryPerformanceCounter(&to);
    const double ms = static_cast<double>(to.QuadPart - from.QuadPart) * 1000.0 / static_cast<double>(rate.QuadPart);
    total_ms += ms;
    if (i > 3 && i != frames / 2 && i != frames / 2 + 1 && i != frames / 2 + 2 && ms > worst_ms) worst_ms = ms;

    GLint read_buffer = 0, read_bound = -1, draw_bound = -1, box[4] = {};
    glGetIntegerv(GL_READ_BUFFER, &read_buffer);
    glGetIntegerv(READ_FRAMEBUFFER_BINDING, &read_bound);
    glGetIntegerv(DRAW_FRAMEBUFFER_BINDING, &draw_bound);
    glGetIntegerv(GL_SCISSOR_BOX, box);
    if (!glIsEnabled(GL_SCISSOR_TEST) || !glIsEnabled(FRAMEBUFFER_SRGB) || read_buffer != GL_FRONT || read_bound != 0 || draw_bound != 0 || box[0] != 3 || box[3] != 9 ||
        glGetError() != GL_NO_ERROR)
      ++state_lost;
    glReadBuffer(GL_BACK);

    if (f.color == nullptr || f.motion == nullptr || f.depth == nullptr || f.hudless == nullptr) {
      ++missing;
    } else {
      const int x = width - 2, last = height - 1;
      {
        const Reader r(f.color);
        const uint8_t *top = r.At(x, 0, 4), *bottom = r.At(x, last, 4);
        if (top == nullptr || top[0] != c) ++wrong_color;
        if (!Is(top, c, 40, 200) || !Is(bottom, c, 200, 40)) ++wrong_way;
      }
      {
        const Reader r(f.hudless);
        if (!Is(r.At(x, 0, 4), c, 40, 200) || !Is(r.At(x, last, 4), c, 200, 40)) ++wrong_hudless;
      }
      {
        const Reader r(f.depth);
        const auto *top = reinterpret_cast<const float*>(r.At(x, 0, 4)), *bottom = reinterpret_cast<const float*>(r.At(x, last, 4));
        if (top == nullptr || *top != c / 256.f || *bottom != 0.5f) ++wrong_depth;
      }
      {
        // Half floats: -1 is 0xBC00, and whole numbers up to 250 are exact.
        const Reader r(f.motion);
        const auto *top = reinterpret_cast<const uint16_t*>(r.At(x, 0, 4)), *bottom = reinterpret_cast<const uint16_t*>(r.At(x, last, 4));
        const float value = top == nullptr ? -1.f : std::ldexp(1.f + static_cast<float>(top[0] & 1023) / 1024.f, (top[0] >> 10) - 15);
        if (top == nullptr || value != static_cast<float>(c) || bottom[0] != 0xBC00) ++wrong_flow;
      }
    }
    hsf::gl::Handed(f);
    glDisable(FRAMEBUFFER_SRGB);
    SwapBuffers(w.dc);
  }
  std::printf("%d frames: %d missing, %d of another frame, %d the wrong way up, %d hudless, %d flow, %d depth, %d with state changed; %.3f ms each, worst %.3f\n", frames,
              missing, wrong_color, wrong_way, wrong_hudless, wrong_flow, wrong_depth, state_lost, total_ms / frames, worst_ms);
  Expect(missing == 0, "every frame goes over");
  Expect(wrong_color == 0 && wrong_way == 0, "the picture");
  Expect(wrong_hudless == 0, "the picture from before the overlays");
  Expect(wrong_flow == 0, "the flow");
  Expect(wrong_depth == 0, "the depth");
  Expect(state_lost == 0, "the game's state");

  // One signal left out: D3D11 waits on it, so the sets run out. Within three seconds HSF must let it go, and frames must come again.
  const hsf::gl::Source picture{hsf::gl::WINDOW_TARGET, GL_BACK, static_cast<uint32_t>(width), static_cast<uint32_t>(height),
                                static_cast<uint32_t>(real_samples > 1 ? real_samples : 1), reshade::api::format::b8g8r8a8_unorm};
  // Both the last signals before the sets run out have to be lost: a later one would let the earlier wait go too.
  hsf::gl::LoseSignals(3);
  const ULONGLONG began = GetTickCount64();
  int held = 0, after = 0;
  while (GetTickCount64() - began < 5000 && after < 10) {
    const hsf::vk::Frame f = hsf::gl::Bridge(picture, {}, {});
    if (f.color == nullptr) ++held;
    else if (held > 0) ++after;
    hsf::gl::Handed(f);
    Sleep(5);
  }
  const ULONGLONG took = GetTickCount64() - began;
  std::printf("lost signals: %d frames held back, then %d went over, after %llu ms in all (%s)\n", held, after, took, hsf::gl::TakeStats().problem);
  Expect(held > 0, "the lost signal was noticed at all");
  Expect(after == 10, "frames come again after a lost signal");

  // Unbridgeable r32g32_float (D3D11 rejects SHARED_NTHANDLE for it) and GL_RENDERBUFFER (0x8D41) fail gracefully with no GL error.
  {
    constexpr GLenum RG32F = 0x8230, RENDERBUFFER = 0x8D41;
    const uint32_t w32 = static_cast<uint32_t>(width), h32 = static_cast<uint32_t>(height);
    const GLuint flow32 = DataTexture(RG32F, RG, width, height);
    const hsf::gl::Source motion32{GL_TEXTURE_2D, flow32, w32, h32, 1, reshade::api::format::r32g32_float};
    const hsf::gl::Source rb_pic{RENDERBUFFER, 1, w32, h32, 1, reshade::api::format::b8g8r8a8_unorm};
    hsf::gl::BridgeHudless(rb_pic);
    const hsf::vk::Frame f = hsf::gl::Bridge(picture, motion32, {});
    Expect(f.color != nullptr && f.motion == nullptr && glGetError() == GL_NO_ERROR, "unbridgeable r32g32_float and renderbuffer handled cleanly");
    hsf::gl::Handed(f);
    glDeleteTextures(1, &flow32);
  }

  hsf::gl::Stop();
  Expect(hsf::gl::Device() == nullptr, "Stop");
  Expect(glGetError() == GL_NO_ERROR, "no OpenGL error left behind");
  CloseWindowOf(w);
}

}  // namespace

int main(int argc, char** argv) {
  const int frames = argc > 1 ? std::atoi(argv[1]) : 200;
  Run(1, frames);
  Run(4, frames);
  std::printf(g_failed == 0 ? "all passed\n" : "%d check(s) FAILED\n", g_failed);
  return g_failed == 0 ? 0 : 1;
}
