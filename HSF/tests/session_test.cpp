// Offline test of HSF Monitor's recordings (src/monitor/session.h and recorder.h): every frame of a made-up game is kept once and in order, the
// numbers are right, and a file that was cut short still opens. No game or GPU needed (build\x64\session_test.exe).
// "session_test.exe sample <folder>" instead writes a few made-up sessions there, to look at the pages:
// hsf-monitor.exe --sessions <folder> --page report --picture <file>
#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "../src/monitor/recorder.h"
#include "../src/monitor/session.h"
#include "../src/monitor_link.h"

using namespace hsf::session;

namespace {

int g_failed = 0;
void Check(bool ok, const char* what) {
  std::printf("%s  %s\n", ok ? "ok  " : "FAIL", what);
  if (!ok) ++g_failed;
}
bool Near(double a, double b, double by) { return std::fabs(a - b) <= by; }

std::wstring TestFolder() {
  wchar_t temp[MAX_PATH] = L"";
  GetTempPathW(MAX_PATH, temp);
  const std::wstring folder = std::wstring(temp) + L"hsf_session_test_" + std::to_wstring(GetCurrentProcessId());
  CreateDirectoryW(folder.c_str(), nullptr);
  return folder;
}

void Empty(const std::wstring& folder) {
  WIN32_FIND_DATAW found{};
  const HANDLE search = FindFirstFileW((folder + L"\\*").c_str(), &found);
  if (search == INVALID_HANDLE_VALUE) return;
  do {
    if ((found.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0) DeleteFileW((folder + L"\\" + found.cFileName).c_str());
  } while (FindNextFileW(search, &found) != 0);
  FindClose(search);
}

Head MakeHead(const wchar_t* game, uint64_t minutes_ago) {
  Head head;
  FILETIME now{};
  GetSystemTimeAsFileTime(&now);
  head.started = (static_cast<uint64_t>(now.dwHighDateTime) << 32 | now.dwLowDateTime) - minutes_ago * 60ull * 10000000ull;
  wcscpy_s(head.game, game);
  strcpy_s(head.api, "D3D12");
  wcscpy_s(head.gpu, L"NVIDIA GeForce RTX 5080");
  wcscpy_s(head.cpu, L"AMD Ryzen 7 9800X3D");
  return head;
}

float Random() { return static_cast<float>(std::rand()) / static_cast<float>(RAND_MAX); }

// A made-up session of a game that runs at `fps`, written as the recorder would.
void Sample(const std::wstring& folder, const wchar_t* game, uint64_t minutes_ago, double minutes, float fps, const char* engine, uint32_t multiplier, int hitches, float gpu) {
  Writer file;
  if (!file.Open(folder, MakeHead(game, minutes_ago))) return;
  State state;
  state.generating = engine != nullptr ? 1 : 0;
  state.multiplier = multiplier;
  if (engine != nullptr) strcpy_s(state.engine, engine);
  strcpy_s(state.motion, "GAME DLSS (NGX)");
  file.Changed(0, state);
  const double end = minutes * 60.;
  std::vector<double> when;
  for (int i = 0; i < hitches; ++i) when.push_back(end * (0.06 + 0.9 * (i + Random() * 0.7) / hitches));
  double at = 0., sent = 0., read = 0.;
  std::vector<float> chunk;
  float slow = 0.f, cpu = 0.f;
  bool processor = false;
  double hitch_until = 0.;
  for (size_t next = 0; at < end;) {
    slow = slow * 0.9995f + (Random() - 0.5f) * 0.06f;
    float ms = 1000.f / fps * (1.f + slow * 0.2f) + (Random() - 0.5f) * 1.6f;
    if (next < when.size() && at > when[next]) {
      processor = next % 2 == 1;
      ms = 1000.f / fps * (2.3f + Random() * 3.2f);
      hitch_until = at + 1.;
      ++next;
    }
    at += ms / 1000.;
    chunk.push_back(ms);
    if (at - sent > 0.05) {
      file.Frames(static_cast<uint32_t>(at * 1000.), chunk.data(), static_cast<uint32_t>(chunk.size()), 0);
      chunk.clear();
      sent = at;
    }
    if (at - read > 0.5) {
      read = at;
      cpu = cpu * 0.93f + (Random() - 0.5f) * 14.f;
      const bool loading = at < hitch_until && processor;
      Pc pc;
      pc.gpu_load = loading ? 25.f + Random() * 10.f : std::min(gpu + (Random() - 0.5f) * 8.f, 100.f);
      pc.gpu_temp = 60.f + std::min(static_cast<float>(at) / 40.f, 8.f);
      pc.gpu_mhz = 2790.f;
      pc.gpu_watts = pc.gpu_load * 3.f;
      pc.vram_used = 11.4f + static_cast<float>(at / end) * 0.5f;
      pc.vram_total = 15.9f;
      pc.cpu_load = loading ? 92.f : std::clamp(40.f + cpu, 8.f, 85.f);
      pc.cpu_top = std::min(pc.cpu_load * 2.f, 100.f);
      pc.cpu_temp = 61.f;
      pc.cpu_mhz = 5050.f;
      pc.cpu_watts = 74.f;
      pc.ram_used = 19.4f;
      pc.ram_total = 31.9f;
      pc.out_fps = engine != nullptr ? fps * static_cast<float>(multiplier) : NONE;
      file.Computer(static_cast<uint32_t>(at * 1000.), pc);
    }
  }
  file.Close();
  std::wstring path;
  Summary summary;
  Finish(file.Path(), &path, &summary);
}

int Samples(const std::wstring& folder) {
  CreateDirectoryW(folder.c_str(), nullptr);
  std::srand(5);
  Sample(folder, L"Castlevania: Lords of Shadow 2", 50, 42.3, 61.f, "XEMFG", 4, 7, 94.f);
  Sample(folder, L"Resident Evil Village", 160, 68.7, 48.f, "XEMFG", 6, 12, 91.f);
  Sample(folder, L"Resident Evil Village", 1400, 55.2, 46.f, "DLSS-G", 6, 15, 96.f);
  Sample(folder, L"FINAL FANTASY VII REMAKE", 1800, 23.1, 59.f, "DLSS-G", 4, 40, 88.f);
  Sample(folder, L"Dead Space 2", 3000, 31.8, 118.f, nullptr, 1, 0, 70.f);
  return 0;
}

// The frames of the made-up game: each one's length says which it is.
float FrameMs(uint64_t n) { return 4.f + static_cast<float>(n % 4096) / 1024.f; }

// Plays `seconds` of a game at about `fps` through the shared memory, as HSF does, with the recorder listening.
void Play(const std::wstring& folder, double seconds, double fps, bool stall, Session* out, std::wstring* path, uint64_t* first, uint64_t* last, uint64_t* counted) {
  hsf::monitor::Writer link;
  hsf::monitor::Stats s;
  s.pid = GetCurrentProcessId();
  s.generating = s.enabled = 1;
  s.multiplier = 4;
  s.out_fps = 240.f;
  wcscpy_s(s.game, L"Test: Game?");
  strcpy_s(s.engine, "XEMFG");
  const auto write = [&](uint64_t frames) {
    s.tick = GetTickCount64();
    s.frames_total = frames;
    s.frame_count = static_cast<uint32_t>(std::min<uint64_t>(frames, hsf::monitor::FRAMES));
    for (uint32_t i = 0; i < s.frame_count; ++i) s.frames[i] = FrameMs(frames - s.frame_count + i);
    link.Write(s);
  };
  write(500);
  Recorder recorder;
  int readings = 0;
  Check(recorder.Start(s.pid, folder, L"Card", L"Processor", [&](Pc* pc) {
          if (++readings % 30 != 0) return false;
          pc->gpu_load = 50.f;
          return true;
        }),
        "a recording starts");
  Sleep(100);  // the first look is where it begins
  *first = 500;
  uint64_t frames = 500;
  const ULONGLONG began = GetTickCount64();
  for (ULONGLONG now = began; now - began < static_cast<ULONGLONG>(seconds * 1000.); now = GetTickCount64()) {
    frames = 500 + static_cast<uint64_t>(static_cast<double>(now - began) / 1000. * fps);
    write(frames);
    Sleep(stall && now - began > 1000 && now - began < 1100 ? 700 : 50);
  }
  *last = frames;
  Summary summary;
  Check(recorder.Stop(path, &summary), "and is kept");
  *counted = recorder.Frames();
  Check(Load(*path, out), "and opens");
}

bool InOrder(const Session& s, uint64_t first) {
  for (size_t i = 0; i < s.ms.size(); ++i)
    if (s.ms[i] != FrameMs(first + i)) return false;
  return std::is_sorted(s.at.begin(), s.at.end());
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
  if (argc >= 3 && std::wstring(argv[1]) == L"sample") return Samples(argv[2]);
  const std::wstring folder = TestFolder();

  // The numbers of a session made by hand: 60 s at 10 ms, two hitches, one of them of two frames, and a loading screen.
  {
    Writer file;
    Check(file.Open(folder, MakeHead(L"By Hand", 10)), "a file is made");
    State state;
    state.generating = 1;
    state.multiplier = 4;
    strcpy_s(state.engine, "DLSS-G");
    file.Changed(0, state);
    state.multiplier = 6;
    double at = 0.;
    for (int i = 0; i < 5900; ++i) {
      const float ms = i == 1000 ? 50.f : i == 3000 ? 30.f : i == 3005 ? 40.f : i == 5000 ? 1000.f : 10.f;
      at += ms;
      file.Frames(static_cast<uint32_t>(at), &ms, 1, 0);
      if (i % 50 == 0) {
        Pc pc;
        pc.gpu_load = i < 2000 ? 90.f : 50.f;
        pc.vram_used = 8.f;
        pc.vram_total = 16.f;
        pc.out_fps = 400.f;
        file.Computer(static_cast<uint32_t>(at), pc);
      }
      if (i == 5500) file.Changed(static_cast<uint32_t>(at), state);
    }
    file.Close();
    std::wstring path;
    Summary sum;
    Check(Finish(file.Path(), &path, &sum), "and finished");
    Session s;
    Check(Load(path, &s) && s.ms.size() == 5900, "every frame is in it");
    Check(Near(s.summary.average_ms, 10.015, 0.01) && Near(s.summary.base_fps, 99.85, 0.1), "average, without the loading screen");
    Check(Near(s.summary.low_fps, 100., 0.1) && Near(s.summary.worst_ms, 50., 0.01), "1% low and the longest frame");
    Check(s.hitches.size() == 2 && Near(s.hitches[0].at, 10.05, 0.02) && s.hitches[0].ms == 50.f && s.hitches[0].gpu_load == 90.f && s.hitches[1].ms == 40.f,
          "two hitches, with the card's load then");
    Check(s.summary.generating == 1 && s.summary.multiplier == 4 && Made(s.summary) == L"DLSS-G 4X" && Near(s.summary.out_fps, 400., 0.1), "the engine used longest");
    Check(Near(s.summary.seconds, 60.1, 0.1) && Length(s.summary.seconds) == L"1:00" && Length(4120.) == L"1:08:40", "its length");

    const std::vector<float> line = FrameLine(s, 0., s.summary.seconds, 100);
    Check(*std::max_element(line.begin(), line.end()) == 50.f && Near(line[5], 10., 0.01), "a hitch shows in the whole session's graph");
    const std::vector<float> near_by = FrameLine(s, 9.9, 10.2, 300);
    Check(std::count(near_by.begin(), near_by.end(), 50.f) >= 49 && std::find(near_by.begin(), near_by.end(), NONE) == near_by.end(), "close up it is as wide as it was long");
    Check(Near(PcLine(s, &Pc::vram_used, 0., 60., 200, &Pc::vram_total)[100], 50., 0.01) && PcAverage(s, &Pc::cpu_load, 0., 60.) == NONE, "the PC's readings, and one it has not");
    const Span span = FrameSpan(s, 9., 11.);
    Check(span.hitches == 1 && span.worst_ms == 50.f, "the numbers of a part");

    const std::wstring csv = folder + L"\\out.csv";
    FILE* in = nullptr;
    int lines = 0;
    if (SaveCsv(s, csv) && _wfopen_s(&in, csv.c_str(), L"rb") == 0 && in != nullptr) {
      for (int c = 0; (c = std::fgetc(in)) != EOF;) lines += c == '\n' ? 1 : 0;
      std::fclose(in);
    }
    Check(lines == 5901, "a line per frame for a spreadsheet");

    // Cut anywhere, as a power cut would.
    std::vector<uint8_t> bytes;
    if (_wfopen_s(&in, path.c_str(), L"rb") == 0 && in != nullptr) {
      bytes.resize(400000);
      bytes.resize(std::fread(bytes.data(), 1, bytes.size(), in));
      std::fclose(in);
    }
    int opened = 0, tried = 0;
    const std::wstring cut = folder + L"\\cut.hsfs.part";
    for (size_t size = 1; size < bytes.size(); size = size * 5 / 4 + 7) {
      FILE* part = nullptr;
      if (_wfopen_s(&part, cut.c_str(), L"wb") != 0 || part == nullptr) break;
      std::fwrite(bytes.data(), 1, size, part);
      std::fclose(part);
      Session less;
      ++tried;
      if (Load(cut, &less) && less.ms.size() <= 5900) ++opened;
    }
    Check(FrameLine(s, 0., 1., 0).empty() && FrameLine(s, 0., 1., -5).empty() &&
              PcLine(s, &Pc::gpu_load, 0., 1., 0).empty() && PcLine(s, &Pc::gpu_load, 0., 1., -5).empty(),
          "non-positive graph bucket count returns empty");
    const std::wstring tiny = folder + L"\\tiny.hsfs";
    FILE* tf = nullptr;
    if (_wfopen_s(&tf, tiny.c_str(), L"wb") == 0 && tf != nullptr) {
      const uint8_t four[4] = {1, 2, 3, 4};
      std::fwrite(four, 1, sizeof(four), tf);
      std::fclose(tf);
    }
    Session bad;
    Check(!Load(tiny, &bad), "file smaller than Head rejected cleanly");
    Check(tried > 20 && opened > 10 && opened < tried, "a file cut short opens as far as it goes");
    std::vector<Entry> all = List(folder);
    Check(all.size() == 2 && GetFileAttributesW(cut.c_str()) == INVALID_FILE_ATTRIBUTES, "the list finishes what a crash left");
    Check(!all.empty() && all[0].summary.hitches == 2 && std::wstring(all[0].head.game) == L"By Hand", "and knows the numbers");
  }
  Empty(folder);

  // Through the shared memory and the recorder's thread.
  Session s;
  std::wstring path;
  uint64_t first = 0, last = 0, counted = 0;
  Play(folder, 4., 400., false, &s, &path, &first, &last, &counted);
  std::printf("      %zu frames kept, %llu shown, %llu lost\n", s.ms.size(), last - first, s.summary.lost);
  Check(s.ms.size() == last - first && counted == s.ms.size() && s.summary.lost == 0, "no frame missed, none counted twice, at 400 a second");
  Check(InOrder(s, first), "and in order");
  Check(Made(s.summary) == L"XEMFG 4X" && Near(s.summary.out_fps, 240., 0.1) && !s.pc.empty() && std::wstring(s.head.cpu) == L"Processor", "with what made them, and the PC");
  Check(path.find(L'?') == std::wstring::npos && path.find(L"Test_ Game_") != std::wstring::npos, "a file name Windows takes");

  // A game that shows more frames between two writes than the link holds: they are counted as lost, not made up.
  Play(folder, 2.5, 400., true, &s, &path, &first, &last, &counted);
  std::printf("      %zu frames kept, %llu shown, %llu lost\n", s.ms.size(), last - first, s.summary.lost);
  Check(s.summary.lost > 0 && s.ms.size() + s.summary.lost == last - first, "frames that could not be seen are counted as lost");

  // The game closes while it is recorded.
  {
    hsf::monitor::Stats stats;
    stats.pid = GetCurrentProcessId();
    stats.tick = GetTickCount64();
    Recorder recorder;
    auto link = std::make_unique<hsf::monitor::Writer>();
    link->Write(stats);
    Check(!recorder.Start(stats.pid, folder, L"", L"", nullptr), "an older HSF, which does not count its frames, is not recorded");
    for (uint64_t n = 1; n < 40; ++n) {
      stats.tick = GetTickCount64();
      stats.frames_total = n * 10;
      stats.frame_count = 10;
      for (float& ms : stats.frames) ms = 5.f;
      link->Write(stats);
      if (n == 1) Check(recorder.Start(stats.pid, folder, L"", L"", nullptr), "a newer one is");
      Sleep(50);
    }
    Check(List(folder).size() == 2, "the one being recorded is not in the list yet");
    link.reset();
    for (int i = 0; i < 100 && !recorder.GameGone(); ++i) Sleep(50);
    Check(recorder.GameGone() && recorder.Stop(nullptr, nullptr) && List(folder).size() == 3, "a game that closes ends its recording, and it is kept");
  }
  Empty(folder);
  RemoveDirectoryW(folder.c_str());

  std::printf(g_failed == 0 ? "all passed\n" : "%d failed\n", g_failed);
  return g_failed == 0 ? 0 : 1;
}
