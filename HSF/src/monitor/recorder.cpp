#include "recorder.h"

#include <windows.h>

#include <algorithm>
#include <cstring>

#include "../monitor_link.h"

namespace hsf::session {
namespace {

namespace link = hsf::monitor;

constexpr DWORD LOOK_EVERY_MS = 15;
constexpr uint64_t GONE_MS = 2000;  // this game's numbers are nowhere for so long: it closed

// The game's numbers, wherever its block is.
bool Find(uint32_t pid, int* index, link::Stats* out) {
  if (link::Read(*index, out) && out->pid == pid) return true;
  for (int i = 0; i < link::MAX_GAMES; ++i)
    if (link::Read(i, out) && out->pid == pid) {
      *index = i;
      return true;
    }
  return false;
}

}  // namespace

bool Recorder::Start(uint32_t pid, const std::wstring& folder, const wchar_t* gpu, const wchar_t* cpu, ReadPc read_pc) {
  if (running_) return false;
  link::Stats now;
  int index = 0;
  if (folder.empty() || !Find(pid, &index, &now) || now.frames_total == 0) return false;
  Head head;
  FILETIME utc{};
  GetSystemTimeAsFileTime(&utc);
  head.started = static_cast<uint64_t>(utc.dwHighDateTime) << 32 | utc.dwLowDateTime;
  wcsncpy_s(head.game, now.game, _TRUNCATE);
  strncpy_s(head.api, now.api, _TRUNCATE);
  wcsncpy_s(head.gpu, gpu, _TRUNCATE);
  wcsncpy_s(head.cpu, cpu, _TRUNCATE);
  if (!file_.Open(folder, head)) {
    file_.Close();
    return false;
  }
  stop_ = gone_ = failed_ = false;
  frames_ = 0;
  started_ = GetTickCount64();
  running_ = true;
  thread_ = std::thread([this, pid, read_pc = std::move(read_pc)] { Run(pid, read_pc); });
  return true;
}

double Recorder::Seconds() const { return running_ ? static_cast<double>(GetTickCount64() - started_) / 1000. : 0.; }

bool Recorder::Stop(std::wstring* path, Summary* summary) {
  if (!running_) return false;
  stop_ = true;
  thread_.join();
  file_.Close();
  running_ = false;
  std::wstring done;
  Summary numbers;
  if (!Finish(file_.Path(), &done, &numbers)) return false;
  if (path != nullptr) *path = done;
  if (summary != nullptr) *summary = numbers;
  return true;
}

void Recorder::Run(uint32_t pid, const ReadPc& read_pc) {
  // A busy processor is when a recording is worth most. This thread sleeps nearly all the time.
  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
  link::Stats now;
  State written;
  bool first = true;
  int index = 0;
  uint64_t seen = 0, tick = 0, found = GetTickCount64();
  const auto at = [&](uint64_t when) { return static_cast<uint32_t>(std::min<uint64_t>(when > started_ ? when - started_ : 0, UINT32_MAX)); };
  for (bool last = false; !last;) {
    last = stop_;  // one more look after the stop, so its last frames are in
    const uint64_t clock = GetTickCount64();
    bool ok = true;
    if (Find(pid, &index, &now)) {
      found = clock;
      if (now.tick != tick || now.frames_total != seen) {
        tick = now.tick;
        // From the moment REC was pressed on. A count that went back is HSF starting over in this game.
        if (first || now.frames_total < seen) seen = now.frames_total;
        State state;
        state.generating = now.generating;
        state.multiplier = now.multiplier;
        std::memcpy(state.engine, now.engine, sizeof(state.engine));
        std::memcpy(state.motion, now.motion, sizeof(state.motion));
        if (first || state.generating != written.generating || state.multiplier != written.multiplier || std::strcmp(state.engine, written.engine) != 0 ||
            std::strcmp(state.motion, written.motion) != 0) {
          ok = file_.Changed(first ? 0 : at(now.tick), state);
          written = state;
        }
        first = false;
        const uint64_t fresh = now.frames_total - seen;
        const uint32_t kept = static_cast<uint32_t>(std::min<uint64_t>(fresh, now.frame_count));
        seen = now.frames_total;
        if (fresh > 0) {
          const uint32_t lost = static_cast<uint32_t>(std::min<uint64_t>(fresh - kept, UINT32_MAX));
          ok = file_.Frames(at(now.tick), now.frames + now.frame_count - kept, kept, lost) && ok;
          frames_ += kept;
        }
      }
    } else if (clock - found > GONE_MS) {
      gone_ = true;
      return;
    }
    Pc pc;
    if (!first && read_pc && read_pc(&pc)) {
      const bool fresh = clock - std::min(tick, clock) < 1000;  // paused, the game's last numbers stay in its block
      pc.out_fps = fresh && now.generating != 0 && now.out_fps > 0.f ? now.out_fps : NONE;
      ok = file_.Computer(at(clock), pc) && ok;
    }
    if (!ok) {
      failed_ = true;
      return;
    }
    if (!last) Sleep(LOOK_EVERY_MS);
  }
}

}  // namespace hsf::session
