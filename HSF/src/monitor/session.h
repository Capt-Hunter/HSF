#pragma once
// A recorded play session: the file HSF Monitor writes while REC is on, and what is worked out from it for the pages (session_view.h).
// No window and no drawing in here, and no game needed: tests/session_test.cpp runs all of it.
//
// One file per session in %LOCALAPPDATA%\HSF\Sessions, about 2 MB for an hour at 120 real frames a second. It is written as the game runs, so it
// survives a crash. While it is written its name ends in .part; Finish works out the numbers, adds them at the end and gives it its real name.
// A file that stayed .part is finished the next time the list is read.
#include <cstdint>
#include <string>
#include <vector>

namespace hsf::session {

constexpr float NONE = -1.f;         // no such reading, as in pc_stats.h
// HSF counts no frame longer than a second: such a one is a loading screen or a pause, and is left out of every number.
constexpr float BREAK_MS = 999.f;

// What the file starts with.
struct Head {
  char magic[4] = {'H', 'S', 'F', 'S'};
  uint32_t version = 1;
  uint32_t bytes = sizeof(Head);
  uint32_t reserved = 0;
  uint64_t started = 0;              // FILETIME, UTC
  wchar_t game[64] = {};
  char api[16] = {};
  wchar_t gpu[64] = {};
  wchar_t cpu[64] = {};
};

// The PC at one moment, about twice a second. New fields go at the end; an older file leaves them at NONE.
struct Pc {
  float gpu_load = NONE, gpu_temp = NONE, gpu_mhz = NONE, gpu_watts = NONE;
  float vram_used = NONE, vram_total = NONE;
  float cpu_load = NONE, cpu_top = NONE, cpu_temp = NONE, cpu_mhz = NONE, cpu_watts = NONE;
  float ram_used = NONE, ram_total = NONE;
  float out_fps = NONE;              // frames on screen, NONE while nothing is generated
};

// What made the frames, written when it changes.
struct State {
  uint32_t generating = 0;
  uint32_t multiplier = 1;
  char engine[24] = {};
  char motion[40] = {};
};

// The numbers of a whole session, also the last thing in a finished file so the list opens fast.
struct Summary {
  double seconds = 0.;               // by the clock, pauses included
  uint64_t frames = 0;
  uint64_t lost = 0;                 // real frames the recorder never saw
  float average_ms = 0.f, p99_ms = 0.f, p999_ms = 0.f, worst_ms = 0.f;
  float base_fps = 0.f, low_fps = 0.f, low01_fps = 0.f;
  float out_fps = NONE;              // the average while frames were generated
  uint32_t hitches = 0;
  uint32_t multiplier = 1;           // the one used longest, and its engine
  uint32_t generating = 0;
  char engine[24] = {};
};

struct Hitch {
  double at = 0.;                    // seconds from the start
  float ms = 0.f;
  float gpu_load = NONE, cpu_load = NONE, cpu_top = NONE;
};

struct PcAt {
  double at = 0.;
  Pc pc;
};

struct Session {
  Head head;
  Summary summary;
  std::vector<float> ms;             // every real frame
  std::vector<double> at;            // when each ended, in seconds from the start
  std::vector<uint8_t> is_hitch;     // one per frame
  std::vector<PcAt> pc;
  std::vector<Hitch> hitches;        // in order of time
};

// Writes one session. Used from one thread at a time.
class Writer {
 public:
  ~Writer() { Close(); }
  // `folder` must exist. False when the file cannot be made.
  bool Open(const std::wstring& folder, const Head& head);
  // `ms`: `count` new frames, the last of which ended at `at_ms` from the start. `lost`: frames missing before them.
  bool Frames(uint32_t at_ms, const float* ms, uint32_t count, uint32_t lost);
  bool Computer(uint32_t at_ms, const Pc& pc);
  bool Changed(uint32_t at_ms, const State& state);
  void Close();
  const std::wstring& Path() const { return path_; }

 private:
  bool Write(uint32_t type, uint32_t at_ms, const void* a, uint32_t a_bytes, const void* b = nullptr, uint32_t b_bytes = 0);
  void* file_ = nullptr;
  std::wstring path_;
};

// %LOCALAPPDATA%\HSF\Sessions, made when it is not there. Empty when Windows has no such place.
std::wstring Folder();

// A whole file with everything worked out. False when it is no session, or an empty one. A file cut short gives what it holds.
bool Load(const std::wstring& path, Session* out);
// Ends a .part file: adds the summary and takes the .part off its name. Gives the new path and the numbers. A recording with hardly anything in it
// (less than a second) is deleted, and this gives false.
bool Finish(const std::wstring& part, std::wstring* path, Summary* summary);

struct Entry {
  std::wstring path;
  Head head;
  Summary summary;
  uint64_t bytes = 0;
};
// Every session in `folder`, newest first. Finishes what a crash left behind.
std::vector<Entry> List(const std::wstring& folder);

// One line per real frame, for a spreadsheet. False when the file cannot be written.
bool SaveCsv(const Session& session, const std::wstring& path);

// ---- For the graphs ----

// `places` values between two moments, each the average frame time of its part, or the longest frame where there is a hitch, so a hitch is never
// hidden however far the graph is zoomed out. NONE where no frame was.
std::vector<float> FrameLine(const Session& session, double from, double to, int places);
// The same for one of the PC's readings. With `of`, the first as a share of the second, in %.
std::vector<float> PcLine(const Session& session, float Pc::*field, double from, double to, int places, float Pc::*of = nullptr);
// One reading's average, or its highest value, between two moments; NONE when there was none.
float PcAverage(const Session& session, float Pc::*field, double from, double to, float Pc::*of = nullptr);
float PcMost(const Session& session, float Pc::*field, double from, double to);
// The frames between two moments.
struct Span {
  size_t frames = 0;
  float average_ms = 0.f, p99_ms = 0.f, worst_ms = 0.f;
  int hitches = 0;
};
Span FrameSpan(const Session& session, double from, double to);

// "XEMFG 4X", or "NO FRAME GEN".
std::wstring Made(const Summary& summary);
// "1 HITCH", "7 HITCHES".
std::wstring Hitches(uint32_t count);
// "42:18", "1:08:40".
std::wstring Length(double seconds);

}  // namespace hsf::session
