#include "session.h"

#include <windows.h>

#include <shlobj.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>

namespace hsf::session {
namespace {

// After the head the file is a row of records.
struct Record {
  uint32_t type = 0;
  uint32_t bytes = 0;  // what follows this
  uint32_t at_ms = 0;  // from the start
  uint32_t reserved = 0;
};
enum : uint32_t { FRAMES = 1, COMPUTER = 2, CHANGED = 3, SUMMARY = 4 };
constexpr uint32_t MOST_BYTES = 1u << 20;  // no record is near this: more is a broken file

// Hitches closer together than this are one, with the longest frame's length.
constexpr double ONE_HITCH = 0.5;

bool ReadWhole(const std::wstring& path, std::vector<uint8_t>* data) {
  const HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
  if (file == INVALID_HANDLE_VALUE) return false;
  LARGE_INTEGER size{};
  DWORD got = 0;
  bool ok = GetFileSizeEx(file, &size) != 0 && size.QuadPart >= static_cast<LONGLONG>(sizeof(Head)) && size.QuadPart < (1ll << 31);
  if (ok) {
    data->resize(static_cast<size_t>(size.QuadPart));
    ok = ReadFile(file, data->data(), static_cast<DWORD>(data->size()), &got, nullptr) != 0 && got == data->size();
  }
  CloseHandle(file);
  return ok;
}

bool GoodHead(Head* head) {
  head->game[63] = head->gpu[63] = head->cpu[63] = L'\0';
  head->api[sizeof(head->api) - 1] = '\0';
  return std::memcmp(head->magic, "HSFS", 4) == 0 && head->version == 1 && head->bytes >= sizeof(Head) && head->bytes < 65536;
}

// Copies as much as both sides have; the rest keeps what an older file could not say.
template <typename T>
T Take(const uint8_t* from, size_t bytes) {
  T value{};
  std::memcpy(&value, from, std::min(bytes, sizeof(T)));
  return value;
}

float Percentile(std::vector<float>* values, double part) {
  if (values->empty()) return 0.f;
  const size_t i = std::min(static_cast<size_t>(part * static_cast<double>(values->size() - 1) + 0.5), values->size() - 1);
  std::nth_element(values->begin(), values->begin() + static_cast<ptrdiff_t>(i), values->end());
  return (*values)[i];
}

// The reading nearest to a moment; nullptr when the closest is over two seconds away.
const Pc* Nearest(const Session& s, double at) {
  const auto after = std::lower_bound(s.pc.begin(), s.pc.end(), at, [](const PcAt& p, double t) { return p.at < t; });
  const PcAt* best = after != s.pc.end() ? &*after : nullptr;
  if (after != s.pc.begin() && (best == nullptr || at - (after - 1)->at < best->at - at)) best = &*(after - 1);
  return best != nullptr && std::fabs(best->at - at) < 2. ? &best->pc : nullptr;
}

// A hitch is a frame over twice the usual one around it, as in HSF's menu, and at least 4 ms longer, so a game at hundreds of frames a second is
// not full of them.
void FindHitches(Session* s) {
  const size_t count = s->ms.size();
  s->is_hitch.assign(count, 0);
  constexpr size_t AROUND = 120, STEP = 32;
  std::vector<float> around;
  float median = 0.f;
  for (size_t i = 0; i < count; ++i) {
    if (i % STEP == 0) {
      around.clear();
      for (size_t k = i > AROUND ? i - AROUND : 0; k < std::min(i + AROUND, count); ++k)
        if (s->ms[k] < BREAK_MS) around.push_back(s->ms[k]);
      median = Percentile(&around, 0.5);
    }
    const float ms = s->ms[i];
    if (ms >= BREAK_MS || median <= 0.f || ms <= median * 2.f || ms - median < 4.f) continue;
    s->is_hitch[i] = 1;
    const double at = s->at[i];
    if (!s->hitches.empty() && at - s->hitches.back().at < ONE_HITCH) {
      if (ms > s->hitches.back().ms) s->hitches.back() = {at, ms};
    } else {
      s->hitches.push_back({at, ms});
    }
  }
  for (Hitch& hitch : s->hitches) {
    if (const Pc* const pc = Nearest(*s, hitch.at)) {
      hitch.gpu_load = pc->gpu_load;
      hitch.cpu_load = pc->cpu_load;
      hitch.cpu_top = pc->cpu_top;
    }
  }
}

void WorkOut(Session* s, const std::vector<std::pair<double, State>>& states, double end) {
  Summary& sum = s->summary;
  sum.seconds = end;
  std::vector<float> good;
  good.reserve(s->ms.size());
  double total = 0.;
  for (const float ms : s->ms) {
    if (ms >= BREAK_MS) continue;
    good.push_back(ms);
    total += ms;
    sum.worst_ms = std::max(sum.worst_ms, ms);
  }
  sum.frames = s->ms.size();
  if (!good.empty() && total > 0.) {
    sum.average_ms = static_cast<float>(total / static_cast<double>(good.size()));
    sum.base_fps = 1000.f / sum.average_ms;
    sum.p99_ms = Percentile(&good, 0.99);
    sum.p999_ms = Percentile(&good, 0.999);
    // As HSF's menu and overlays count them.
    sum.low_fps = 1000.f / sum.p99_ms;
    sum.low01_fps = 1000.f / sum.p999_ms;
  }
  FindHitches(s);
  sum.hitches = static_cast<uint32_t>(s->hitches.size());

  double out = 0.;
  int outs = 0;
  for (const PcAt& p : s->pc)
    if (p.pc.out_fps > 0.f) {
      out += p.pc.out_fps;
      ++outs;
    }
  if (outs > 0) sum.out_fps = static_cast<float>(out / outs);

  std::map<std::pair<std::string, uint32_t>, double> used;
  for (size_t i = 0; i < states.size(); ++i) {
    const State& state = states[i].second;
    const double until = i + 1 < states.size() ? states[i + 1].first : end;
    std::pair<std::string, uint32_t> what;
    if (state.generating != 0) what = {state.engine, state.multiplier};
    used[what] += until - states[i].first;
  }
  const auto most = std::max_element(used.begin(), used.end(), [](const auto& a, const auto& b) { return a.second < b.second; });
  if (most != used.end() && !most->first.first.empty()) {
    sum.generating = 1;
    sum.multiplier = most->first.second;
    strncpy_s(sum.engine, most->first.first.c_str(), _TRUNCATE);
  }
}

bool Parse(const std::vector<uint8_t>& d, Session* out) {
  *out = {};
  if (d.size() < sizeof(Head)) return false;
  out->head = Take<Head>(d.data(), sizeof(Head));
  if (!GoodHead(&out->head) || out->head.bytes < sizeof(Head) || out->head.bytes > d.size()) return false;
  std::vector<std::pair<double, State>> states;
  double end = 0.;
  for (size_t at = out->head.bytes; at + sizeof(Record) <= d.size();) {
    const Record record = Take<Record>(d.data() + at, sizeof(Record));
    at += sizeof(Record);
    if (record.type == 0 || record.bytes > MOST_BYTES || at + record.bytes > d.size()) break;  // cut short here
    const uint8_t* const body = d.data() + at;
    const double when = record.at_ms / 1000.;
    if (record.type == FRAMES && record.bytes >= 4) {
      out->summary.lost += Take<uint32_t>(body, 4);
      const size_t first = out->ms.size(), count = (record.bytes - 4) / sizeof(float);
      out->ms.resize(first + count);
      out->at.resize(first + count);
      if (count > 0) std::memcpy(out->ms.data() + first, body + 4, count * sizeof(float));
      // The record says when its last frame ended; the others count back from there.
      double ended = when;
      const double before = first > 0 ? out->at[first - 1] : 0.;
      for (size_t i = first + count; i-- > first;) {
        float& ms = out->ms[i];
        if (!(ms > 0.01f)) ms = 0.01f;  // also what is no number
        out->at[i] = std::max(ended, before);
        ended -= ms / 1000.;
      }
    } else if (record.type == COMPUTER) {
      if (out->pc.empty() || when >= out->pc.back().at) out->pc.push_back({when, Take<Pc>(body, record.bytes)});
    } else if (record.type == CHANGED) {
      State state = Take<State>(body, record.bytes);
      state.engine[sizeof(state.engine) - 1] = state.motion[sizeof(state.motion) - 1] = '\0';
      states.push_back({when, state});
    }
    if (record.type != SUMMARY) end = std::max(end, when);
    at += record.bytes;
  }
  if (out->ms.empty()) return false;
  WorkOut(out, states, end);
  return true;
}

// The head, and the summary a finished file ends with.
bool Peek(const std::wstring& path, Entry* out) {
  struct Tail {
    Record record;
    Summary summary;
  } last;
  const HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
  if (file == INVALID_HANDLE_VALUE) return false;
  LARGE_INTEGER size{}, tail{};
  DWORD got = 0;
  bool ok = GetFileSizeEx(file, &size) != 0 && size.QuadPart > static_cast<LONGLONG>(sizeof(Head) + sizeof(Tail)) &&
            ReadFile(file, &out->head, sizeof(Head), &got, nullptr) != 0 && got == sizeof(Head) && GoodHead(&out->head);
  if (ok) {
    tail.QuadPart = size.QuadPart - static_cast<LONGLONG>(sizeof(Tail));
    ok = SetFilePointerEx(file, tail, nullptr, FILE_BEGIN) != 0 && ReadFile(file, &last, sizeof(last), &got, nullptr) != 0 && got == sizeof(last) &&
         last.record.type == SUMMARY && last.record.bytes == sizeof(Summary);
  }
  CloseHandle(file);
  if (!ok) return false;
  last.summary.engine[sizeof(last.summary.engine) - 1] = '\0';
  out->path = path;
  out->summary = last.summary;
  out->bytes = static_cast<uint64_t>(size.QuadPart);
  return true;
}

bool AddSummary(const std::wstring& path, const Summary& summary) {
  const HANDLE file = CreateFileW(path.c_str(), FILE_APPEND_DATA, 0, nullptr, OPEN_EXISTING, 0, nullptr);
  if (file == INVALID_HANDLE_VALUE) return false;
  const Record record{SUMMARY, sizeof(Summary), static_cast<uint32_t>(summary.seconds * 1000.), 0};
  uint8_t all[sizeof(Record) + sizeof(Summary)];
  std::memcpy(all, &record, sizeof(record));
  std::memcpy(all + sizeof(record), &summary, sizeof(summary));
  DWORD wrote = 0;
  const bool ok = WriteFile(file, all, sizeof(all), &wrote, nullptr) != 0 && wrote == sizeof(all);
  CloseHandle(file);
  return ok;
}

bool EndsWith(const std::wstring& text, const wchar_t* end) {
  const size_t length = wcslen(end);
  return text.size() > length && _wcsicmp(text.c_str() + text.size() - length, end) == 0;
}

// The first and one past the last frame that ended between two moments.
std::pair<size_t, size_t> FramesBetween(const Session& s, double from, double to) {
  const auto first = std::lower_bound(s.at.begin(), s.at.end(), from), last = std::upper_bound(first, s.at.end(), to);
  return {static_cast<size_t>(first - s.at.begin()), static_cast<size_t>(last - s.at.begin())};
}

float Reading(const Pc& pc, float Pc::*field, float Pc::*of) {
  const float value = pc.*field;
  if (of == nullptr || value < 0.f) return value;
  return pc.*of > 0.f ? value / (pc.*of) * 100.f : NONE;
}

}  // namespace

// ---- Writing ----

bool Writer::Open(const std::wstring& folder, const Head& head) {
  Close();
  const FILETIME utc{static_cast<DWORD>(head.started), static_cast<DWORD>(head.started >> 32)};
  SYSTEMTIME universal{}, t{};
  FileTimeToSystemTime(&utc, &universal);
  SystemTimeToTzSpecificLocalTime(nullptr, &universal, &t);
  wchar_t name[64];
  swprintf_s(name, L"%04d-%02d-%02d %02d-%02d-%02d ", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
  std::wstring game = head.game;
  for (wchar_t& c : game)
    if (c < 32 || wcschr(L"<>:\"/\\|?*.", c) != nullptr) c = L'_';
  path_ = folder + L"\\" + name + game + L".hsfs.part";
  // Others may read it while it is written, but nobody can finish it: that needs to write.
  const HANDLE file = CreateFileW(path_.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ, nullptr, CREATE_NEW, 0, nullptr);
  if (file == INVALID_HANDLE_VALUE) return false;
  file_ = file;
  DWORD wrote = 0;
  if (WriteFile(file, &head, sizeof(head), &wrote, nullptr) == 0 || wrote != sizeof(head)) {
    Close();
    DeleteFileW(path_.c_str());
    return false;
  }
  return true;
}

bool Writer::Write(uint32_t type, uint32_t at_ms, const void* a, uint32_t a_bytes, const void* b, uint32_t b_bytes) {
  if (file_ == nullptr || uint64_t{a_bytes} + b_bytes > MOST_BYTES) return false;
  const Record record{type, a_bytes + b_bytes, at_ms, 0};
  // In one write, so a file that is cut off ends between records or inside the last one.
  std::vector<uint8_t> all(sizeof(record) + a_bytes + b_bytes);
  std::memcpy(all.data(), &record, sizeof(record));
  std::memcpy(all.data() + sizeof(record), a, a_bytes);
  if (b_bytes > 0) std::memcpy(all.data() + sizeof(record) + a_bytes, b, b_bytes);
  DWORD wrote = 0;
  return WriteFile(file_, all.data(), static_cast<DWORD>(all.size()), &wrote, nullptr) != 0 && wrote == all.size();
}

bool Writer::Frames(uint32_t at_ms, const float* ms, uint32_t count, uint32_t lost) { return Write(FRAMES, at_ms, &lost, 4, ms, count * 4); }
bool Writer::Computer(uint32_t at_ms, const Pc& pc) { return Write(COMPUTER, at_ms, &pc, sizeof(pc)); }
bool Writer::Changed(uint32_t at_ms, const State& state) { return Write(CHANGED, at_ms, &state, sizeof(state)); }

void Writer::Close() {
  if (file_ != nullptr) CloseHandle(file_);
  file_ = nullptr;
}

std::wstring Folder() {
  PWSTR local = nullptr;
  std::wstring folder;
  if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &local))) {
    folder = std::wstring(local) + L"\\HSF";
    CreateDirectoryW(folder.c_str(), nullptr);
    folder += L"\\Sessions";
    CreateDirectoryW(folder.c_str(), nullptr);
  }
  CoTaskMemFree(local);
  return folder;
}

// ---- Reading ----

bool Load(const std::wstring& path, Session* out) {
  std::vector<uint8_t> data;
  return ReadWhole(path, &data) && Parse(data, out);
}

bool Finish(const std::wstring& part, std::wstring* path, Summary* summary) {
  if (!EndsWith(part, L".part")) return false;
  std::vector<uint8_t> data;
  if (!ReadWhole(part, &data)) {
    // Nothing but a piece of the head. Anything else that could not be read is left alone.
    WIN32_FILE_ATTRIBUTE_DATA info{};
    if (GetFileAttributesExW(part.c_str(), GetFileExInfoStandard, &info) != 0 && info.nFileSizeHigh == 0 && info.nFileSizeLow < sizeof(Head)) DeleteFileW(part.c_str());
    return false;
  }
  Session s;
  if (!Parse(data, &s) || s.summary.seconds < 1.) {
    DeleteFileW(part.c_str());
    return false;
  }
  *path = part.substr(0, part.size() - 5);
  *summary = s.summary;
  if (!AddSummary(part, s.summary)) return false;
  return MoveFileExW(part.c_str(), path->c_str(), 0) != 0;
}

std::vector<Entry> List(const std::wstring& folder) {
  std::vector<std::wstring> paths;
  WIN32_FIND_DATAW found{};
  const HANDLE search = FindFirstFileW((folder + L"\\*.hsfs*").c_str(), &found);
  if (search != INVALID_HANDLE_VALUE) {
    do {
      if ((found.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0) paths.push_back(folder + L"\\" + found.cFileName);
    } while (FindNextFileW(search, &found) != 0);
    FindClose(search);
  }
  std::vector<Entry> all;
  for (std::wstring path : paths) {
    Entry entry;
    if (EndsWith(path, L".part")) {
      // Still being recorded when nobody else may write to it.
      const HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
      if (file == INVALID_HANDLE_VALUE) continue;
      CloseHandle(file);
      std::wstring done;
      Summary summary;
      if (!Finish(path, &done, &summary)) continue;
      path = done;
    } else if (!EndsWith(path, L".hsfs")) {
      continue;
    }
    if (!Peek(path, &entry)) {
      // Without its summary, or with that of another version: worked out again.
      Session s;
      if (!Load(path, &s) || !AddSummary(path, s.summary) || !Peek(path, &entry)) continue;
    }
    all.push_back(std::move(entry));
  }
  std::sort(all.begin(), all.end(), [](const Entry& a, const Entry& b) { return a.head.started > b.head.started; });
  return all;
}

bool SaveCsv(const Session& s, const std::wstring& path) {
  FILE* file = nullptr;
  if (_wfopen_s(&file, path.c_str(), L"wb") != 0 || file == nullptr) return false;
  std::fputs(
      "seconds,frame_ms,fps,hitch,fps_on_screen,gpu_load,gpu_temp,gpu_mhz,gpu_watts,vram_gb,cpu_load,cpu_busiest_thread,cpu_temp,cpu_mhz,cpu_watts,ram_gb\r\n", file);
  size_t k = 0;
  for (size_t i = 0; i < s.ms.size(); ++i) {
    while (k + 1 < s.pc.size() && s.pc[k + 1].at <= s.at[i]) ++k;
    std::fprintf(file, "%.4f,%.3f,%.1f,%d", s.at[i], s.ms[i], 1000.f / s.ms[i], s.is_hitch[i]);
    const Pc p = s.pc.empty() ? Pc{} : s.pc[k].pc;
    // A reading the PC does not have stays empty.
    for (const float v : {p.out_fps, p.gpu_load, p.gpu_temp, p.gpu_mhz, p.gpu_watts, p.vram_used, p.cpu_load, p.cpu_top, p.cpu_temp, p.cpu_mhz, p.cpu_watts, p.ram_used}) {
      if (v >= 0.f) std::fprintf(file, ",%.1f", v);
      else std::fputc(',', file);
    }
    std::fputs("\r\n", file);
  }
  const bool ok = std::ferror(file) == 0;
  return std::fclose(file) == 0 && ok;
}

// ---- For the graphs ----

std::vector<float> FrameLine(const Session& s, double from, double to, int places) {
  if (places <= 0) return {};
  std::vector<float> line(static_cast<size_t>(places), NONE);
  if (to <= from) return line;
  struct Place {
    double sum = 0.;
    float longest = 0.f;
    int count = 0;
  };
  std::vector<Place> all(line.size());
  const double per = (to - from) / places;
  // One frame more at the end: it may have started inside.
  const auto [first, last] = FramesBetween(s, from, to);
  for (size_t i = first; i < std::min(last + 1, s.ms.size()); ++i) {
    const float ms = s.ms[i];
    if (ms >= BREAK_MS) continue;
    double began = s.at[i] - ms / 1000.;
    // Frames come in small groups with the time they were read, so a few ms between two groups are no pause.
    if (i > 0 && began > s.at[i - 1] && began - s.at[i - 1] < 0.1) began = s.at[i - 1];
    const double start = (began - from) / per, end = (s.at[i] - from) / per;
    const int a = static_cast<int>(std::max(std::floor(start), 0.)), b = static_cast<int>(std::min(std::floor(end), places - 1.));
    for (int k = a; k <= b; ++k) {
      Place& p = all[static_cast<size_t>(k)];
      p.sum += ms;
      ++p.count;
      if (s.is_hitch[i] != 0) p.longest = std::max(p.longest, ms);
    }
  }
  for (size_t k = 0; k < all.size(); ++k)
    if (all[k].count > 0) line[k] = all[k].longest > 0.f ? all[k].longest : static_cast<float>(all[k].sum / all[k].count);
  return line;
}

std::vector<float> PcLine(const Session& s, float Pc::*field, double from, double to, int places, float Pc::*of) {
  if (places <= 0) return {};
  std::vector<float> line(static_cast<size_t>(places), NONE);
  if (to <= from || s.pc.empty()) return line;
  const double per = (to - from) / places;
  size_t i = static_cast<size_t>(std::lower_bound(s.pc.begin(), s.pc.end(), from, [](const PcAt& p, double t) { return p.at < t; }) - s.pc.begin());
  for (int k = 0; k < places; ++k) {
    const double start = from + per * k, end = start + per;
    double sum = 0.;
    int count = 0;
    for (; i < s.pc.size() && s.pc[i].at < end; ++i) {
      const float value = Reading(s.pc[i].pc, field, of);
      if (value < 0.f) continue;
      sum += value;
      ++count;
    }
    float& out = line[static_cast<size_t>(k)];
    if (count > 0) {
      out = static_cast<float>(sum / count);
    } else if (i > 0 && i < s.pc.size() && s.pc[i].at - s.pc[i - 1].at < 3.) {
      // Between two readings.
      const float a = Reading(s.pc[i - 1].pc, field, of), b = Reading(s.pc[i].pc, field, of);
      const double part = (start + per * 0.5 - s.pc[i - 1].at) / std::max(s.pc[i].at - s.pc[i - 1].at, 0.001);
      if (a >= 0.f && b >= 0.f) out = static_cast<float>(a + (b - a) * std::clamp(part, 0., 1.));
    }
  }
  return line;
}

float PcAverage(const Session& s, float Pc::*field, double from, double to, float Pc::*of) {
  double sum = 0.;
  int count = 0;
  for (const PcAt& p : s.pc) {
    const float value = Reading(p.pc, field, of);
    if (p.at < from || p.at > to || value < 0.f) continue;
    sum += value;
    ++count;
  }
  return count > 0 ? static_cast<float>(sum / count) : NONE;
}

float PcMost(const Session& s, float Pc::*field, double from, double to) {
  float most = NONE;
  for (const PcAt& p : s.pc)
    if (p.at >= from && p.at <= to) most = std::max(most, p.pc.*field);
  return most;
}

Span FrameSpan(const Session& s, double from, double to) {
  Span span;
  const auto [first, last] = FramesBetween(s, from, to);
  std::vector<float> good;
  double sum = 0.;
  for (size_t i = first; i < last; ++i) {
    if (s.ms[i] >= BREAK_MS) continue;
    good.push_back(s.ms[i]);
    sum += s.ms[i];
    span.worst_ms = std::max(span.worst_ms, s.ms[i]);
  }
  span.frames = good.size();
  if (good.empty()) return span;
  span.average_ms = static_cast<float>(sum / static_cast<double>(good.size()));
  span.p99_ms = Percentile(&good, 0.99);
  for (const Hitch& hitch : s.hitches) span.hitches += hitch.at >= from && hitch.at <= to ? 1 : 0;
  return span;
}

std::wstring Made(const Summary& s) {
  if (s.generating == 0) return L"NO FRAME GEN";
  return std::wstring(s.engine, s.engine + strnlen(s.engine, sizeof(s.engine))) + L" " + std::to_wstring(s.multiplier) + L"X";
}

std::wstring Hitches(uint32_t count) { return std::to_wstring(count) + (count == 1 ? L" HITCH" : L" HITCHES"); }

std::wstring Length(double seconds) {
  const int all = static_cast<int>(std::max(seconds, 0.));
  wchar_t text[32];
  if (all >= 3600) swprintf_s(text, L"%d:%02d:%02d", all / 3600, all / 60 % 60, all % 60);
  else swprintf_s(text, L"%d:%02d", all / 60, all % 60);
  return text;
}

}  // namespace hsf::session
