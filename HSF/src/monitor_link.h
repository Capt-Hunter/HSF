#pragma once
// What HSF and HSF Monitor (src/monitor/monitor.cpp), the pop-out stats window, tell each other through small pieces of shared memory.
// The game side writes its numbers about 20 times a second and never waits for anybody. The monitor never opens the game's process.
// The way back (SetBlock below) carries the settings clicked in the monitor; HSF checks each one before it uses it.
//
// One block per game, under the first free name Local\HSF.Monitor.0 to .7. The game holds its block open while it runs, the monitor only for
// the moment of a read, so Windows itself removes the block of a game that closed or crashed.
//
// The layout is the same in 32-bit and 64-bit. New fields go at the END of Stats, and nothing is ever moved or removed: a monitor and an HSF
// of different versions (two games on one PC) still understand each other, and what the older one does not know reads as zero.
#include <windows.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <cwchar>

namespace hsf::monitor {

constexpr uint32_t MAGIC = 0x4D465348;  // "HSFM"
constexpr int MAX_GAMES = 8;
constexpr uint32_t FRAMES = 120;
constexpr const wchar_t* EXE = L"hsf-monitor.exe";            // in HSF_streamline
constexpr const wchar_t* WINDOW_CLASS = L"HsfMonitorWindow";
constexpr const wchar_t* OPEN_MUTEX = L"Local\\HSF.Monitor.Open";  // exists while a monitor is open
constexpr uint64_t WRITE_EVERY_MS = 50;

enum class Note : uint32_t { none = 0, waiting = 1, problem = 2 };
// HSF's colour presets (DEFAULT, CRIMSON, NAVY, VIOLET, MONO): the panel and the accent, 0xRRGGBB. One list for HSF's menu and the monitor.
constexpr uint32_t COLOURS[][2] = {{0x141C17, 0xFF6E28}, {0x2A0F10, 0xFF9A3C}, {0x0E1626, 0x3CC8FF}, {0x1B1226, 0xE46CFF}, {0x111111, 0xE8E8E8}};
constexpr int COLOUR_COUNT = 5;

enum class Pace : uint32_t { unknown = 0, smooth = 1, uneven = 2, hitching = 3 };

struct Stats {
  uint64_t tick = 0;          // GetTickCount64 at the write
  uint32_t pid = 0;
  uint32_t enabled = 0;       // frame generation is on in HSF's menu
  uint32_t generating = 0;
  uint32_t multiplier = 1;    // frames shown per real frame now, 1 while nothing is generated
  uint32_t max_multiplier = 0;  // what this PC can do, 0 = not known yet
  uint32_t fps_cap = 0;       // 0 = none
  float out_fps = 0.f, base_fps = 0.f;
  Note note_kind = Note::none;
  Pace pace = Pace::unknown;
  uint32_t frame_count = 0;   // how many of `frames` are filled
  float frames[FRAMES] = {};  // the game's own frame times in ms, oldest first
  wchar_t game[64] = {};
  char api[16] = {};
  char route[48] = {};
  char engine[24] = {};
  char motion[40] = {};
  char note[240] = {};        // why nothing is generated, or what is wrong

  // The settings, as HSF has them now. In the `_off` fields bit i is choice i, which cannot be picked in this game or on this PC.
  uint32_t controls = 0;      // 1: this HSF takes settings from the monitor (SetBlock); 0 from an older one, and all below is empty
  float low_fps = 0.f;        // 1% low of `frames`
  uint32_t multiplier_pick = 0, multiplier_off = 0;  // 2 to 6; bit 0 is 2X
  uint32_t multiplier_elsewhere = 0;                 // MFG-Unlocker sets it, not HSF
  uint32_t engine_pick = 0, engine_running = 0;      // 0 DLSS-G, 1 XeMFG, 2 ANR; they differ when a pick waits for a restart
  uint32_t motion_pick = 0, motion_off = 0;          // 0 AUTO, 1 DLSS, 2 FLOW
  uint32_t motion_luma = 0;                          // choice 1 is called LUMA
  uint32_t reflex_pick = 0, reflex_off = 0;          // 0 OFF, 1 ON, 2 ON+BOOST
  uint32_t overlay_pick = 0;                         // 0 OFF, 1 MINI, 2 SIMPLE, 3 ADVANCED
  uint32_t cap_min = 0, cap_max = 0;                 // the cap bar's ends
  uint32_t monitor_hz = 0;                           // the main monitor's, 0 = not known
  uint32_t panel_rgb = 0, accent_rgb = 0;
  uint32_t hud_numbers = 0;                          // 0 SEGMENT, 1 HUD
  // The monitor comes and goes with this game (HSF.ini Monitor): GetTickCount64 of when HSF started it, 1 when it was open already. 0 = it does not.
  uint64_t monitor_asked = 0;
  // Every real frame since the game started: the newest is the last of `frames`. A recording (monitor/recorder.h) knows from it which ones are new,
  // and whether any were lost. 0 from an older HSF, which cannot be recorded.
  uint64_t frames_total = 0;
  uint32_t engine_off = 0;    // as the `_off` fields above, for engine_pick
  uint32_t reserved = 0;
};

// A monitor is open, whoever started it.
inline bool IsOpen() {
  const HANDLE mutex = OpenMutexW(SYNCHRONIZE, FALSE, OPEN_MUTEX);
  if (mutex == nullptr) return false;
  CloseHandle(mutex);
  return true;
}

struct Block {
  uint32_t magic = 0;
  uint32_t size = 0;          // sizeof(Stats) of the HSF that writes
  volatile LONG serial = 0;   // odd while a write is under way
  uint32_t reserved = 0;
  Stats stats;
};
static_assert(sizeof(wchar_t) == 2 && offsetof(Block, stats) == 16 && offsetof(Stats, frames) == 52 && offsetof(Stats, game) == 532 && offsetof(Stats, controls) == 1028 && offsetof(Stats, frames_total) == 1112 && offsetof(Stats, engine_off) == 1120 && sizeof(Stats) == 1128,
              "the shared layout changed: only add fields at the end of Stats, then update the size here");

inline void BlockName(int index, wchar_t (&name)[32]) {
  wcscpy_s(name, L"Local\\HSF.Monitor.0");
  name[wcslen(name) - 1] = static_cast<wchar_t>(L'0' + index);
}

// The game's side. Used from one thread at a time.
class Writer {
 public:
  ~Writer() { Close(); }
  // False while there is no block (all names taken): it looks again at the next call.
  bool Write(const Stats& stats) {
    if (block_ == nullptr && !Open()) return false;
    InterlockedIncrement(&block_->serial);
    std::memcpy(&block_->stats, &stats, sizeof(stats));
    InterlockedIncrement(&block_->serial);
    return true;
  }
  void Close() {
    if (block_ != nullptr) UnmapViewOfFile(block_);
    if (mapping_ != nullptr) CloseHandle(mapping_);
    block_ = nullptr;
    mapping_ = nullptr;
  }

 private:
  bool Open() {
    for (int i = 0; i < MAX_GAMES; ++i) {
      wchar_t name[32];
      BlockName(i, name);
      mapping_ = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(Block), name);
      const bool taken = mapping_ != nullptr && GetLastError() == ERROR_ALREADY_EXISTS;
      if (mapping_ != nullptr && !taken) block_ = static_cast<Block*>(MapViewOfFile(mapping_, FILE_MAP_WRITE, 0, 0, sizeof(Block)));
      if (block_ != nullptr) {
        block_->size = sizeof(Stats);
        block_->magic = MAGIC;
        return true;
      }
      if (mapping_ != nullptr) CloseHandle(mapping_);
      mapping_ = nullptr;
    }
    return false;
  }
  HANDLE mapping_ = nullptr;
  Block* block_ = nullptr;
};

// The monitor's side: one whole, untorn copy of game `index`'s numbers. False when there is no such game.
inline bool Read(int index, Stats* out) {
  wchar_t name[32];
  BlockName(index, name);
  const HANDLE mapping = OpenFileMappingW(FILE_MAP_READ, FALSE, name);
  if (mapping == nullptr) return false;
  bool ok = false;
  if (const void* const view = MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, 0)) {
    MEMORY_BASIC_INFORMATION info{};
    const bool big_enough = VirtualQuery(view, &info, sizeof(info)) != 0 && info.RegionSize > offsetof(Block, stats);
    const Block* const block = static_cast<const Block*>(view);
    if (big_enough && block->magic == MAGIC) {
      // Never past the block's own end, whatever it says about its size.
      size_t size = block->size < sizeof(Stats) ? block->size : sizeof(Stats);
      if (size > info.RegionSize - offsetof(Block, stats)) size = info.RegionSize - offsetof(Block, stats);
      for (int tries = 0; tries < 100 && !ok; ++tries) {
        const LONG before = block->serial;
        MemoryBarrier();
        if ((before & 1) != 0 || before == 0) {
          YieldProcessor();
          continue;
        }
        *out = Stats{};
        std::memcpy(out, &block->stats, size);
        MemoryBarrier();
        ok = block->serial == before;
      }
    }
    UnmapViewOfFile(view);
  }
  CloseHandle(mapping);
  if (!ok) return false;
  // The texts end inside their arrays, and the counts stay in range, whoever wrote them.
  out->game[63] = L'\0';
  out->api[sizeof(out->api) - 1] = out->route[sizeof(out->route) - 1] = out->engine[sizeof(out->engine) - 1] = '\0';
  out->motion[sizeof(out->motion) - 1] = out->note[sizeof(out->note) - 1] = '\0';
  if (out->frame_count > FRAMES) out->frame_count = FRAMES;
  return true;
}

// ---- The way back ----

// A setting clicked in the monitor. The numbers stay as they are: an HSF and a monitor of different versions may meet.
enum class Set : uint32_t {
  enabled = 1,     // 0, 1
  multiplier = 2,  // 2 to 6
  engine = 3,      // as Stats::engine_pick, and so on
  motion = 4,
  reflex = 5,
  cap = 6,         // frames on screen, 0 = none; while the bar is dragged, not saved
  cap_keep = 7,    // the same when the bar is let go: saved
  overlay = 8,
  colours = 9,     // a line of COLOURS
  hud_numbers = 10,
  monitor = 11,    // 0 only: the player closed the monitor, so it does not come with the game any more
};

// One per game, Local\HSF.Monitor.Set.<process number>, made by the game. The monitor adds to the ring, the game takes from it every frame.
struct SetBlock {
  static constexpr uint32_t SLOTS = 16;
  uint32_t magic = 0;
  volatile LONG count = 0;  // settings written so far; the newest is slots[(count - 1) % SLOTS]
  struct Slot {
    uint32_t what = 0;
    int32_t value = 0;
  } slots[SLOTS];
};
static_assert(sizeof(SetBlock) == 136);

inline void SetBlockName(uint32_t pid, wchar_t (&name)[48]) { swprintf_s(name, L"Local\\HSF.Monitor.Set.%u", pid); }

// The game's side. Used from one thread at a time.
class SetReader {
 public:
  ~SetReader() {
    if (block_ != nullptr) UnmapViewOfFile(block_);
    if (mapping_ != nullptr) CloseHandle(mapping_);
  }
  // Hands every setting that came since the last call to `take(Set, int)`.
  template <typename Take>
  void Read(Take take) {
    if (block_ == nullptr && !Open()) return;
    uint32_t count = static_cast<uint32_t>(block_->count);
    if (count - taken_ > SetBlock::SLOTS) taken_ = count - SetBlock::SLOTS;
    MemoryBarrier();
    while (taken_ != count) {
      const SetBlock::Slot slot = block_->slots[taken_ % SetBlock::SLOTS];
      MemoryBarrier();
      const uint32_t after = static_cast<uint32_t>(block_->count);
      if (after - taken_ > SetBlock::SLOTS) {
        taken_ = after - SetBlock::SLOTS;
        count = after;
        continue;
      }
      ++taken_;
      take(static_cast<Set>(slot.what), static_cast<int>(slot.value));
    }
  }

 private:
  bool Open() {
    if (tried_) return false;
    tried_ = true;
    wchar_t name[48];
    SetBlockName(GetCurrentProcessId(), name);
    mapping_ = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(SetBlock), name);
    if (mapping_ == nullptr) return false;
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
      CloseHandle(mapping_);
      mapping_ = nullptr;
      return false;
    }
    block_ = static_cast<SetBlock*>(MapViewOfFile(mapping_, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(SetBlock)));
    if (block_ == nullptr) {
      CloseHandle(mapping_);
      mapping_ = nullptr;
      return false;
    }
    block_->magic = MAGIC;
    return true;
  }
  HANDLE mapping_ = nullptr;
  SetBlock* block_ = nullptr;
  uint32_t taken_ = 0;
  bool tried_ = false;
};

// The monitor's side (one thread of one program). False when that game is gone or takes no settings.
inline bool Send(uint32_t pid, Set what, int value) {
  wchar_t name[48];
  SetBlockName(pid, name);
  const HANDLE mapping = OpenFileMappingW(FILE_MAP_READ | FILE_MAP_WRITE, FALSE, name);
  if (mapping == nullptr) return false;
  bool ok = false;
  if (SetBlock* const block = static_cast<SetBlock*>(MapViewOfFile(mapping, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, sizeof(SetBlock)))) {
    if (block->magic == MAGIC) {
      SetBlock::Slot& slot = block->slots[static_cast<uint32_t>(block->count) % SetBlock::SLOTS];
      slot.what = static_cast<uint32_t>(what);
      slot.value = value;
      InterlockedIncrement(&block->count);  // last: the game looks at the slot only after this
      ok = true;
    }
    UnmapViewOfFile(block);
  }
  CloseHandle(mapping);
  return ok;
}

}  // namespace hsf::monitor
