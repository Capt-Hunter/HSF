#include "canvas.h"

#include <cmath>
#include <cstdio>
#include <unordered_map>

#include "monitor_res.h"

namespace hsf::canvas {

bool AddFont(IDWriteFontSetBuilder1* builder, int id) {
  const HRSRC found = FindResourceW(nullptr, MAKEINTRESOURCEW(id), RT_RCDATA);
  if (found == nullptr) return false;
  const HGLOBAL resource = LoadResource(nullptr, found);
  const void* const data = resource != nullptr ? LockResource(resource) : nullptr;
  const DWORD size = SizeofResource(nullptr, found);
  if (data == nullptr || size == 0) return false;
  ComPtr<IDWriteFontFile> file;
  return SUCCEEDED(g.loader->CreateInMemoryFontFileReference(g.dwrite.Get(), data, size, nullptr, &file)) &&
         SUCCEEDED(builder->AddFontFile(file.Get()));
}

bool StartDrawing() {
  if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, g.d2d.GetAddressOf()))) return false;
  if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory5), reinterpret_cast<IUnknown**>(g.dwrite.GetAddressOf())))) return false;
  // Barlow Condensed from this program's own resources. Without it the window still works, in a Windows font.
  ComPtr<IDWriteFontSetBuilder1> builder;
  ComPtr<IDWriteFontSet> set;
  if (SUCCEEDED(g.dwrite->CreateInMemoryFontFileLoader(&g.loader)) && SUCCEEDED(g.dwrite->RegisterFontFileLoader(g.loader.Get())) &&
      SUCCEEDED(g.dwrite->CreateFontSetBuilder(&builder)) && AddFont(builder.Get(), IDR_FONT_REGULAR) && AddFont(builder.Get(), IDR_FONT_MEDIUM) &&
      SUCCEEDED(builder->CreateFontSet(&set)))
    g.dwrite->CreateFontCollectionFromFontSet(set.Get(), &g.fonts);
  const D2D1_RENDER_TARGET_PROPERTIES properties =
      D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_SOFTWARE, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE), 96.f, 96.f);
  if (FAILED(g.d2d->CreateDCRenderTarget(&properties, &g.target))) return false;
  if (FAILED(g.target->CreateSolidColorBrush(D2D1::ColorF(0), &g.brush))) return false;
  const float pattern[] = {1.f, 3.f};
  g.d2d->CreateStrokeStyle(D2D1::StrokeStyleProperties(D2D1_CAP_STYLE_FLAT, D2D1_CAP_STYLE_FLAT, D2D1_CAP_STYLE_FLAT, D2D1_LINE_JOIN_MITER, 10.f, D2D1_DASH_STYLE_CUSTOM),
                           pattern, 2, &g.dots);
  g.target->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
  g.dc = CreateCompatibleDC(nullptr);
  return g.dc != nullptr;
}

bool SizeCanvas(int width, int height) {
  if (g.bitmap != nullptr && g.width == width && g.height == height) return true;
  BITMAPINFO info{};
  info.bmiHeader = {sizeof(BITMAPINFOHEADER), width, -height, 1, 32, BI_RGB};
  void* pixels = nullptr;
  const HBITMAP bitmap = CreateDIBSection(nullptr, &info, DIB_RGB_COLORS, &pixels, nullptr, 0);
  if (bitmap == nullptr) return false;
  SelectObject(g.dc, bitmap);
  if (g.bitmap != nullptr) DeleteObject(g.bitmap);
  g.bitmap = bitmap;
  g.pixels = pixels;
  g.width = width;
  g.height = height;
  return true;
}

ID2D1SolidColorBrush* Colour(uint32_t rgb, float alpha) {
  g.brush->SetColor(D2D1::ColorF(rgb, alpha));
  return g.brush.Get();
}

void Line(float x0, float y0, float x1, float y1, uint32_t rgb, float thick, float alpha) {
  g.target->DrawLine({x0, y0}, {x1, y1}, Colour(rgb, alpha), thick);
}

// One line of text, ready to draw. `limit`: the most width it may take (0 = any), then it is cut with "...".
bool LayOut(const std::wstring& text, float size, bool medium, float limit, ComPtr<IDWriteTextLayout>* out, float* out_width, float* baseline) {
  ComPtr<IDWriteTextLayout>& layout = *out;
  ComPtr<IDWriteTextFormat> format;
  if (FAILED(g.dwrite->CreateTextFormat(g.fonts ? L"Barlow" : L"Segoe UI", g.fonts.Get(), medium ? DWRITE_FONT_WEIGHT_MEDIUM : DWRITE_FONT_WEIGHT_NORMAL,
                                        DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_CONDENSED, size, L"en-us", &format)))
    return false;
  format->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
  if (FAILED(g.dwrite->CreateTextLayout(text.c_str(), static_cast<UINT32>(text.size()), format.Get(), 4000.f, 400.f, layout.ReleaseAndGetAddressOf()))) return false;
  ComPtr<IDWriteTextLayout1> spaced;
  if (SUCCEEDED(layout.As(&spaced))) spaced->SetCharacterSpacing(0.f, size > 24.f ? 0.f : 0.5f, 0.f, {0, static_cast<UINT32>(text.size())});
  DWRITE_TEXT_METRICS metrics{};
  layout->GetMetrics(&metrics);
  float width = metrics.widthIncludingTrailingWhitespace;
  if (limit > 0.f && width > limit) {
    ComPtr<IDWriteInlineObject> sign;
    g.dwrite->CreateEllipsisTrimmingSign(format.Get(), &sign);
    const DWRITE_TRIMMING trimming{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
    layout->SetTrimming(&trimming, sign.Get());
    layout->SetMaxWidth(limit);
    layout->GetMetrics(&metrics);
    width = std::min(metrics.widthIncludingTrailingWhitespace, limit);
  }
  DWRITE_LINE_METRICS line{};
  UINT32 lines = 0;
  if (FAILED(layout->GetLineMetrics(&line, 1, &lines)) || lines == 0) return false;
  *out_width = width;
  *baseline = line.baseline;
  return true;
}

// Text with its baseline on `y`; returns its width. `limit`: the most width it may take, then it is cut with "...". `draw` false only measures.
float Text(const std::wstring& text, float x, float y, float size, uint32_t rgb, bool medium, At at, float limit, bool draw) {
  if (text.empty()) return 0.f;
  // Laid out once and kept: the same few texts are drawn 20 times a second.
  struct Kept {
    ComPtr<IDWriteTextLayout> layout;
    float width = 0.f, baseline = 0.f;
  };
  static std::unordered_map<std::wstring, Kept> s_kept;
  if (s_kept.size() > 1500) s_kept.clear();
  wchar_t look[48];
  swprintf_s(look, L"|%.1f|%d|%.1f", size, medium ? 1 : 0, limit);
  Kept& kept = s_kept[text + look];
  if (kept.layout == nullptr && !LayOut(text, size, medium, limit, &kept.layout, &kept.width, &kept.baseline)) return 0.f;
  if (!draw) return kept.width;
  const float left = at == At::left ? x : at == At::right ? x - kept.width : x - kept.width * 0.5f;
  g.target->DrawTextLayout({left, y - kept.baseline}, kept.layout.Get(), Colour(rgb), D2D1_DRAW_TEXT_OPTIONS_NONE);
  return kept.width;
}

float TextWidth(const std::wstring& text, float size, bool medium) { return Text(text, 0.f, 0.f, size, 0, medium, At::left, 0.f, false); }

// Text in a thin outlined box, its left edge on `x` and its text's baseline on `y`; returns the box's width.
float Box(const std::wstring& text, float x, float y, float size, uint32_t rgb, bool draw) {
  const float side = size * 0.6f, width = TextWidth(text, size, true) + side * 2.f;
  if (!draw) return width;
  g.target->DrawRectangle({x + 0.5f, y - size * 0.95f, x + width - 0.5f, y + size * 0.26f}, Colour(rgb), 1.f);
  Text(text, x + side, y, size, rgb, true);
  return width;
}

// A big number whose digits stand `height` high on the baseline `y`; returns its width. In the player's number style: HSF's segment digits
// (ui.cpp, SegmentText) or the HUD font's.
float Number(const std::wstring& text, float x, float y, float height, uint32_t rgb, bool draw) {
  if (g_look.hud || text.find_first_not_of(L"0123456789OF.") != std::wstring::npos) return Text(text, x, y, height / 0.7f, rgb, true, At::left, 0.f, draw);
  static constexpr uint8_t SEGMENTS[10] = {0x3F, 0x06, 0x5B, 0x4F, 0x66, 0x6D, 0x7D, 0x07, 0x7F, 0x6F};
  const float w = height * 0.48f, t = height * 0.105f, gap = t * 0.18f, mid = height * 0.5f, top = y - height;
  ID2D1SolidColorBrush* const brush = Colour(rgb);
  const float start = x;
  for (const wchar_t c : text) {
    if (c == L'.') {
      if (draw) g.target->FillRectangle({x, y - t, x + t, y}, brush);
      x += t * 2.3f;
      continue;
    }
    const uint8_t s = c == L'O' ? SEGMENTS[0] : c == L'F' ? 0x71 : SEGMENTS[c - L'0'];
    const auto bar = [&](int bit, float x0, float y0, float x1, float y1) {
      if (draw && (s >> bit & 1) != 0) g.target->FillRectangle({x + x0, top + y0, x + x1, top + y1}, brush);
    };
    bar(0, t + gap, 0.f, w - t - gap, t);
    bar(1, w - t, t + gap, w, mid - gap);
    bar(2, w - t, mid + gap, w, height - t - gap);
    bar(3, t + gap, height - t, w - t - gap, height);
    bar(4, 0.f, mid + gap, t, height - t - gap);
    bar(5, 0.f, t + gap, t, mid - gap);
    bar(6, t + gap, mid - t * 0.5f, w - t - gap, mid + t * 0.5f);
    x += w + t * 1.3f;
  }
  return x - start;
}

std::wstring Wide(const char* text) {
  wchar_t wide[256] = L"";
  MultiByteToWideChar(CP_UTF8, 0, text, -1, wide, 255);
  return wide;
}

std::wstring Upper(std::wstring text) {
  if (!text.empty()) CharUpperBuffW(text.data(), static_cast<DWORD>(text.size()));
  return text;
}

void Outline(const D2D1_RECT_F& at, uint32_t rgb) { g.target->DrawRectangle({at.left + 0.5f, at.top + 0.5f, at.right - 0.5f, at.bottom - 0.5f}, Colour(rgb), 1.f); }

void DrawLoad(const std::vector<float>& line, const D2D1_RECT_F& at, uint32_t rgb, float most, float fill, size_t places) {
  Line(at.left, at.bottom, at.right, at.bottom, g_look.line);
  if (!(most > 0.f) || !std::isfinite(most)) return;
  const float step = (at.right - at.left) / static_cast<float>(std::max<size_t>(places, 2) - 1), height = at.bottom - at.top;
  const float x0 = at.right - step * static_cast<float>(line.size()) + step;
  const auto point = [&](size_t i) { return D2D1_POINT_2F{x0 + step * static_cast<float>(i), at.bottom - std::clamp(line[i] / most, 0.f, 1.f) * height}; };
  const auto shape = [&](size_t from, size_t to, bool closed) {
    ComPtr<ID2D1PathGeometry> path;
    ComPtr<ID2D1GeometrySink> sink;
    if (FAILED(g.d2d->CreatePathGeometry(&path)) || FAILED(path->Open(&sink))) return ComPtr<ID2D1PathGeometry>();
    sink->BeginFigure(closed ? D2D1_POINT_2F{point(from).x, at.bottom} : point(from), closed ? D2D1_FIGURE_BEGIN_FILLED : D2D1_FIGURE_BEGIN_HOLLOW);
    for (size_t i = closed ? from : from + 1; i < to; ++i) sink->AddLine(point(i));
    if (closed) sink->AddLine({point(to - 1).x, at.bottom});
    sink->EndFigure(closed ? D2D1_FIGURE_END_CLOSED : D2D1_FIGURE_END_OPEN);
    sink->Close();
    return path;
  };
  for (size_t from = 0; from < line.size();) {
    size_t to = from;
    while (to < line.size() && std::isfinite(line[to]) && line[to] >= 0.f) ++to;
    if (to - from >= 2) {
      if (const auto under = fill > 0.f ? shape(from, to, true) : nullptr) g.target->FillGeometry(under.Get(), Colour(rgb, fill));
      if (const auto over = shape(from, to, false)) g.target->DrawGeometry(over.Get(), Colour(rgb), 1.2f);
    }
    from = to + 1;
  }
}

}  // namespace hsf::canvas
