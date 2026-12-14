// A small OpenGL program for bringing up HSF's OpenGL route without a game (build\<arch>\gl_scene.exe).
// A large textured "world" is panned across the window like a moving camera, with a red bar along its top edge to see which way up it is, and a
// sprite moves in a circle in front of it. Both write depth, so ReShade's Generic Depth has a depth buffer to find.
// ReShade (as opengl32.dll) and HSF are read from the exe's folder.
// Keys: Space pauses the motion, Esc quits. Options: --size WxH (default 1280x720), --seconds N (quit after N seconds), --fps N (draw at most N
// frames a second), --samples N (a multisampled window), --sync N (wglSwapInterval, default 0), --borderless (no frame, on the main monitor),
// --resize N (after N seconds the window becomes 1100x800), --targets N (draw into two framebuffers of N samples in turn, each with its own depth
// buffer, and copy the finished one to the window, as OpenMW does with post-processing on; not together with --resize).
#include <windows.h>

#include <GL/gl.h>

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <type_traits>
#include <vector>

namespace {

bool g_quit = false, g_paused = false;

LRESULT CALLBACK WindowProc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
  switch (message) {
    case WM_CLOSE: g_quit = true; return 0;
    case WM_KEYDOWN:
      if (wparam == VK_ESCAPE) g_quit = true;
      if (wparam == VK_SPACE) g_paused = !g_paused;
      return 0;
    default: return DefWindowProcW(window, message, wparam, lparam);
  }
}

constexpr int WORLD = 4096, STRIPS = 16;

// The framebuffer calls --targets needs; they are not in Windows' gl.h.
constexpr GLenum FRAMEBUFFER = 0x8D40, READ_FRAMEBUFFER = 0x8CA8, DRAW_FRAMEBUFFER = 0x8CA9, RENDERBUFFER = 0x8D41, COLOR_ATTACHMENT0 = 0x8CE0,
                 DEPTH_ATTACHMENT = 0x8D00, DEPTH_COMPONENT24 = 0x81A6, FRAMEBUFFER_COMPLETE = 0x8CD5;
struct Targets {
  GLuint framebuffers[2] = {};
  void(APIENTRY* bind)(GLenum, GLuint) = nullptr;
  void(APIENTRY* blit)(GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLbitfield, GLenum) = nullptr;

  bool Make(int width, int height, int samples) {
    void(APIENTRY * gen)(GLsizei, GLuint*) = nullptr;
    void(APIENTRY * gen_buffers)(GLsizei, GLuint*) = nullptr;
    void(APIENTRY * bind_buffer)(GLenum, GLuint) = nullptr;
    void(APIENTRY * storage)(GLenum, GLsizei, GLenum, GLsizei, GLsizei) = nullptr;
    void(APIENTRY * attach)(GLenum, GLenum, GLenum, GLuint) = nullptr;
    GLenum(APIENTRY * check)(GLenum) = nullptr;
    const auto load = [](auto& fn, const char* name) { return (fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(wglGetProcAddress(name))) != nullptr; };
    if (!load(bind, "glBindFramebuffer") || !load(blit, "glBlitFramebuffer") || !load(gen, "glGenFramebuffers") || !load(gen_buffers, "glGenRenderbuffers") ||
        !load(bind_buffer, "glBindRenderbuffer") || !load(storage, "glRenderbufferStorageMultisample") || !load(attach, "glFramebufferRenderbuffer") ||
        !load(check, "glCheckFramebufferStatus"))
      return false;
    gen(2, framebuffers);
    for (const GLuint framebuffer : framebuffers) {
      GLuint buffers[2] = {};
      gen_buffers(2, buffers);
      bind(FRAMEBUFFER, framebuffer);
      bind_buffer(RENDERBUFFER, buffers[0]);
      storage(RENDERBUFFER, samples, GL_RGBA8, width, height);
      attach(FRAMEBUFFER, COLOR_ATTACHMENT0, RENDERBUFFER, buffers[0]);
      bind_buffer(RENDERBUFFER, buffers[1]);
      storage(RENDERBUFFER, samples, DEPTH_COMPONENT24, width, height);
      attach(FRAMEBUFFER, DEPTH_ATTACHMENT, RENDERBUFFER, buffers[1]);
      if (check(FRAMEBUFFER) != FRAMEBUFFER_COMPLETE) return false;
    }
    bind(FRAMEBUFFER, 0);
    return true;
  }
};

// Discs of random size, place and colour on a smooth field: nothing repeats, so optical flow has one answer everywhere.
GLuint MakeWorld() {
  std::vector<uint8_t> pixels(static_cast<size_t>(WORLD) * WORLD * 4);
  for (int y = 0; y < WORLD; ++y)
    for (int x = 0; x < WORLD; ++x) {
      uint8_t* const p = &pixels[(static_cast<size_t>(y) * WORLD + x) * 4];
      p[0] = static_cast<uint8_t>(110 + 60 * std::sin(x * 0.0031f + y * 0.0012f));
      p[1] = static_cast<uint8_t>(100 + 60 * std::sin(y * 0.0027f + 0.4f));
      p[2] = static_cast<uint8_t>(120 + 60 * std::sin((x + y) * 0.0023f + 2.1f));
      p[3] = 255;
    }
  std::srand(7);
  for (int i = 0; i < 4000; ++i) {
    const int cx = std::rand() % WORLD, cy = std::rand() % WORLD, r = 8 + std::rand() % 34;
    const uint8_t color[3] = {static_cast<uint8_t>(std::rand()), static_cast<uint8_t>(std::rand()), static_cast<uint8_t>(std::rand())};
    for (int y = cy - r; y <= cy + r; ++y)
      for (int x = cx - r; x <= cx + r; ++x) {
        if (x < 0 || y < 0 || x >= WORLD || y >= WORLD) continue;
        const int d = (x - cx) * (x - cx) + (y - cy) * (y - cy);
        if (d > r * r) continue;
        for (int c = 0; c < 3; ++c) pixels[(static_cast<size_t>(y) * WORLD + x) * 4 + c] = d > (r - 3) * (r - 3) ? uint8_t{20} : color[c];
      }
  }
  GLuint name = 0;
  glGenTextures(1, &name);
  glBindTexture(GL_TEXTURE_2D, name);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
  glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, WORLD, WORLD, 0, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
  return name;
}

// From an array, not with glBegin: ReShade does not count glBegin's drawing, and its Generic Depth takes no depth buffer that nothing drew to.
void Quad(float left, float bottom, float right, float top, float z_bottom, float z_top, float u0, float v0, float u1, float v1) {
  const float vertices[] = {u0, v0, left, bottom, z_bottom, u1, v0, right, bottom, z_bottom, u1, v1, right, top, z_top,
                            u0, v0, left, bottom, z_bottom, u1, v1, right, top, z_top,      u0, v1, left, top, z_top};
  glInterleavedArrays(GL_T2F_V3F, 0, vertices);
  glDrawArrays(GL_TRIANGLES, 0, 6);
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
  int width = 1280, height = 720, samples = 1, sync = 0, target_samples = 0;
  double seconds = 0, fps = 0, resize = 0;
  bool borderless = false;
  for (int i = 1; i < argc; ++i) {
    if (std::wcscmp(argv[i], L"--size") == 0 && i + 1 < argc) swscanf_s(argv[++i], L"%dx%d", &width, &height);
    else if (std::wcscmp(argv[i], L"--seconds") == 0 && i + 1 < argc) seconds = _wtof(argv[++i]);
    else if (std::wcscmp(argv[i], L"--fps") == 0 && i + 1 < argc) fps = _wtof(argv[++i]);
    else if (std::wcscmp(argv[i], L"--samples") == 0 && i + 1 < argc) samples = _wtoi(argv[++i]);
    else if (std::wcscmp(argv[i], L"--sync") == 0 && i + 1 < argc) sync = _wtoi(argv[++i]);
    else if (std::wcscmp(argv[i], L"--resize") == 0 && i + 1 < argc) resize = _wtof(argv[++i]);
    else if (std::wcscmp(argv[i], L"--targets") == 0 && i + 1 < argc) target_samples = _wtoi(argv[++i]);
    else if (std::wcscmp(argv[i], L"--borderless") == 0) borderless = true;
  }
  WNDCLASSW window_class{};
  window_class.style = CS_OWNDC;
  window_class.lpfnWndProc = WindowProc;
  window_class.hInstance = GetModuleHandleW(nullptr);
  window_class.hCursor = LoadCursorW(nullptr, IDC_ARROW);
  window_class.lpszClassName = L"HSF gl_scene";
  RegisterClassW(&window_class);
  const DWORD style = borderless ? WS_POPUP : WS_OVERLAPPEDWINDOW;
  if (borderless) width = GetSystemMetrics(SM_CXSCREEN), height = GetSystemMetrics(SM_CYSCREEN);
  RECT rect{0, 0, width, height};
  AdjustWindowRect(&rect, style, FALSE);
  const auto open = [&](const wchar_t* title) {
    return CreateWindowExW(0, window_class.lpszClassName, title, style, borderless ? 0 : CW_USEDEFAULT, borderless ? 0 : CW_USEDEFAULT, rect.right - rect.left,
                           rect.bottom - rect.top, nullptr, nullptr, window_class.hInstance, nullptr);
  };
  PIXELFORMATDESCRIPTOR format{sizeof(format), 1, PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER, PFD_TYPE_RGBA, 32};
  format.cDepthBits = 24;
  // As games do: a first context on a hidden window to ask for the real one's format, then the window that is played on.
  const HWND probe = open(L"");
  const HDC probe_dc = GetDC(probe);
  SetPixelFormat(probe_dc, ChoosePixelFormat(probe_dc, &format), &format);
  const HGLRC probe_context = wglCreateContext(probe_dc);
  wglMakeCurrent(probe_dc, probe_context);
  using ChooseFn = BOOL(WINAPI*)(HDC, const int*, const FLOAT*, UINT, int*, UINT*);
  const auto choose = reinterpret_cast<ChooseFn>(wglGetProcAddress("wglChoosePixelFormatARB"));
  const int wanted[] = {0x2001, 1, 0x2010, 1, 0x2011, 1, 0x2013, 0x202B, 0x2014, 32, 0x2022, 24, 0x2041, samples > 1 ? 1 : 0, 0x2042, samples > 1 ? samples : 0, 0};
  int picked = 0;
  UINT count = 0;
  if (choose == nullptr || !choose(probe_dc, wanted, nullptr, 1, &picked, &count) || count == 0) {
    std::fprintf(stderr, "gl_scene: no pixel format with %d sample(s)\n", samples);
    return 1;
  }
  wglMakeCurrent(nullptr, nullptr);
  wglDeleteContext(probe_context);
  DestroyWindow(probe);

  const HWND window = open(L"HSF gl_scene");
  const HDC dc = GetDC(window);
  SetPixelFormat(dc, picked, &format);
  const HGLRC context = wglCreateContext(dc);
  if (context == nullptr || !wglMakeCurrent(dc, context)) {
    std::fprintf(stderr, "gl_scene: no OpenGL context\n");
    return 1;
  }
  ShowWindow(window, SW_SHOW);
  SetForegroundWindow(window);
  std::printf("gl_scene: OpenGL %s on %s\n", reinterpret_cast<const char*>(glGetString(GL_VERSION)), reinterpret_cast<const char*>(glGetString(GL_RENDERER)));
  using IntervalFn = BOOL(WINAPI*)(int);
  if (const auto interval = reinterpret_cast<IntervalFn>(wglGetProcAddress("wglSwapIntervalEXT"))) interval(sync);

  const GLuint world = MakeWorld();
  Targets targets;
  if (target_samples > 0 && !targets.Make(width, height, target_samples)) {
    std::fprintf(stderr, "gl_scene: no framebuffers with %d sample(s)\n", target_samples);
    return 1;
  }
  unsigned turn = 0;
  glEnable(GL_DEPTH_TEST);
  glEnable(GL_TEXTURE_2D);
  LARGE_INTEGER rate, start;
  QueryPerformanceFrequency(&rate);
  QueryPerformanceCounter(&start);
  const auto now = [&] {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return static_cast<double>(t.QuadPart - start.QuadPart) / static_cast<double>(rate.QuadPart);
  };
  double motion = 0, previous = 0, next = 0, counted_from = 0;
  int frames = 0, errors = 0;
  while (!g_quit) {
    MSG message;
    while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
      TranslateMessage(&message);
      DispatchMessageW(&message);
    }
    double t = now();
    if (fps > 0) {
      while ((t = now()) < next) Sleep(next - t > 0.003 ? 1 : 0);
      next = t - next > 0.1 ? t + 1 / fps : next + 1 / fps;
    }
    if (seconds > 0 && t > seconds) break;
    if (resize > 0 && t > resize) {
      resize = 0;
      SetWindowPos(window, nullptr, 0, 0, 1100, 800, SWP_NOMOVE | SWP_NOZORDER);
      std::printf("resized; the window %s in front\n", GetForegroundWindow() == window ? "is" : "is NOT");
    }
    if (!g_paused) motion += t - previous;
    previous = t;

    RECT client{};
    GetClientRect(window, &client);
    if (client.right > 0 && client.bottom > 0) {
      const GLuint target = targets.framebuffers[++turn % 2];
      if (target != 0) targets.bind(FRAMEBUFFER, target);
      glViewport(0, 0, client.right, client.bottom);
      glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
      const float aspect = static_cast<float>(client.right) / static_cast<float>(client.bottom);
      const float pan_u = 0.25f + 0.2f * static_cast<float>(std::sin(motion * 0.5)), pan_v = 0.25f + 0.1f * static_cast<float>(std::cos(motion * 0.37));
      const float span_v = 0.25f, span_u = span_v * aspect > 0.5f ? 0.5f : span_v * aspect;
      glBindTexture(GL_TEXTURE_2D, world);
      glColor3f(1, 1, 1);
      // Strips from near at the bottom to far at the top, like a floor. More than eight draws, or Generic Depth takes the window for a menu.
      for (int i = 0; i < STRIPS; ++i) {
        const float a = static_cast<float>(i) / STRIPS, b = static_cast<float>(i + 1) / STRIPS;
        Quad(-1, a * 2 - 1, 1, b * 2 - 1, 0.1f + 0.85f * a, 0.1f + 0.85f * b, pan_u, pan_v + span_v * a, pan_u + span_u, pan_v + span_v * b);
      }
      const float x = 0.5f * static_cast<float>(std::cos(motion * 1.7)), y = 0.5f * static_cast<float>(std::sin(motion * 1.7)), size = 0.12f;
      glBindTexture(GL_TEXTURE_2D, 0);
      glColor3f(0.95f, 0.8f, 0.1f);
      Quad(x - size / aspect, y - size, x + size / aspect, y + size, -0.4f, -0.4f, 0, 0, 0, 0);
      glColor3f(0.9f, 0.1f, 0.1f);
      Quad(-1, 0.94f, 1, 1, -0.6f, -0.6f, 0, 0, 0, 0);  // the top edge
      if (target != 0) {
        targets.bind(READ_FRAMEBUFFER, target);
        targets.bind(DRAW_FRAMEBUFFER, 0);
        targets.blit(0, 0, width, height, 0, 0, width, height, GL_COLOR_BUFFER_BIT, GL_NEAREST);
        targets.bind(FRAMEBUFFER, 0);
      }
    }
    SwapBuffers(dc);
    if (glGetError() != GL_NO_ERROR) ++errors;
    ++frames;
    if (t - counted_from > 2) {
      std::printf("%.1f fps, %d frames with an OpenGL error so far\n", frames / (t - counted_from), errors);
      std::fflush(stdout);
      counted_from = t;
      frames = 0;
    }
  }
  glDeleteTextures(1, &world);
  wglMakeCurrent(nullptr, nullptr);
  wglDeleteContext(context);
  DestroyWindow(window);
  std::printf("gl_scene: ended, %d frames with an OpenGL error\n", errors);
  return 0;
}
