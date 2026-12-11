#pragma once
// Records one game's session (session.h) on a thread of its own, so a window that is dragged or redrawn never costs a frame. It reads the same shared
// memory as the window (../monitor_link.h): HSF writes its newest 120 real frames there about 20 times a second, with a count of all frames so far,
// and this looks about 60 times a second.
#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <thread>

#include "session.h"

namespace hsf::session {

class Recorder {
 public:
  // Gives the PC's newest numbers when there are new ones since the last call (out_fps is filled in here). Called on the recorder's thread.
  using ReadPc = std::function<bool(Pc*)>;

  ~Recorder() { Stop(nullptr, nullptr); }

  // False when the game `pid` is not there, its HSF does not count frames (Stats::frames_total), or the file cannot be made.
  bool Start(uint32_t pid, const std::wstring& folder, const wchar_t* gpu, const wchar_t* cpu, ReadPc read_pc);
  // Ends and keeps the session. False when nothing was recording, or there was hardly anything in it.
  bool Stop(std::wstring* path, Summary* summary);

  bool Running() const { return running_; }
  bool GameGone() const { return gone_; }  // the game closed: time to call Stop
  bool Failed() const { return failed_; }  // the disk is full, or the file went away: the same
  double Seconds() const;
  uint64_t Frames() const { return frames_; }

 private:
  void Run(uint32_t pid, const ReadPc& read_pc);
  Writer file_;
  std::thread thread_;
  std::atomic<bool> running_{false}, stop_{false}, gone_{false}, failed_{false};
  std::atomic<uint64_t> frames_{0};
  uint64_t started_ = 0;  // GetTickCount64
};

}  // namespace hsf::session
