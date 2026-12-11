#pragma once
// What HSF Monitor draws with: Direct2D's software target over a plain bitmap, the player's colours, text, big numbers and graphs. One window, one
// thread. Everything is in units; the target's transform scales them to pixels.
#include <windows.h>

#include <d2d1.h>
#include <dwrite_3.h>
#include <wrl/client.h>

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

#include "../monitor_link.h"

namespace hsf::canvas {

using Microsoft::WRL::ComPtr;

constexpr float PAD = 16.f;

// The colours that carry meaning are HSF's menu's and stay as they are. The panel and the accent are the player's (HSF's COLOURS section).
constexpr uint32_t TEXT = 0xE8ECE6, DIM = 0x9AA69F, RED = 0xF05246, AMBER = 0xFFB428, GREEN = 0x8FD17A;

struct Look {
  uint32_t panel = 0, accent = 0, border = 0, line = 0, lane = 0;
  bool hud = true;  // the HUD digits, else the segment ones
  void SetColours(uint32_t panel_rgb, uint32_t accent_rgb) {
    panel = panel_rgb & 0xFFFFFF;
    accent = accent_rgb & 0xFFFFFF;
    // The same steps from the panel's colour as in HSF's menu (ui.cpp, ThemeApply).
    const auto lighter = [&](uint32_t r, uint32_t g, uint32_t b) {
      return std::min((panel >> 16) + r, 255u) << 16 | std::min((panel >> 8 & 255u) + g, 255u) << 8 | std::min((panel & 255u) + b, 255u);
    };
    border = lighter(54, 62, 56);
    line = lighter(30, 36, 32);
    lane = lighter(9, 11, 10);
  }
  Look() { SetColours(hsf::monitor::COLOURS[0][0], hsf::monitor::COLOURS[0][1]); }
};
inline Look g_look;

struct Canvas {
  ComPtr<ID2D1Factory> d2d;
  ComPtr<IDWriteFactory5> dwrite;
  ComPtr<IDWriteInMemoryFontFileLoader> loader;
  ComPtr<IDWriteFontCollection1> fonts;
  ComPtr<ID2D1DCRenderTarget> target;
  ComPtr<ID2D1SolidColorBrush> brush;
  ComPtr<ID2D1StrokeStyle> dots;
  HDC dc = nullptr;
  HBITMAP bitmap = nullptr;
  void* pixels = nullptr;
  int width = 0, height = 0;
};
inline Canvas g;

enum class At { left, centre, right };

bool StartDrawing();
// The picture the window is copied from, `width` x `height` pixels.
bool SizeCanvas(int width, int height);

ID2D1SolidColorBrush* Colour(uint32_t rgb, float alpha = 1.f);
void Line(float x0, float y0, float x1, float y1, uint32_t rgb, float thick = 1.f, float alpha = 1.f);
void Outline(const D2D1_RECT_F& at, uint32_t rgb);
// Text with its baseline on `y`; returns its width. `limit`: the most width it may take, then it is cut with "...". `draw` false only measures.
float Text(const std::wstring& text, float x, float y, float size, uint32_t rgb, bool medium = false, At at = At::left, float limit = 0.f, bool draw = true);
float TextWidth(const std::wstring& text, float size, bool medium = false);
// Text in a thin outlined box, its left edge on `x` and its text's baseline on `y`; returns the box's width.
float Box(const std::wstring& text, float x, float y, float size, uint32_t rgb, bool draw = true);
// A big number whose digits stand `height` high on the baseline `y`; returns its width. In the player's number style.
float Number(const std::wstring& text, float x, float y, float height, uint32_t rgb, bool draw = true);
// A line of values, filled under it, the newest at the right edge of a graph that has room for `places` of them. `most` is the value at the top;
// where there is no reading (below 0) the line has a gap. `fill` 0: the line alone.
void DrawLoad(const std::vector<float>& line, const D2D1_RECT_F& at, uint32_t rgb, float most, float fill, size_t places);

std::wstring Wide(const char* text);
std::wstring Upper(std::wstring text);
template <typename... T>
std::wstring Format(const wchar_t* format, T... values) {
  wchar_t text[128];
  _snwprintf_s(text, _TRUNCATE, format, values...);
  return text;
}

}  // namespace hsf::canvas
