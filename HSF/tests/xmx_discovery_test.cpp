// Inert DLLs exercise discovery and the handoff to the frame loop without a GPU or generator.
#include <windows.h>

#include "../src/xmx.h"
#include "../src/xmx_discovery.h"

#include <atomic>
#include <cstdio>
#include <filesystem>

// The frames asked for (xmx.h): the menu at 5X with Intel's 2x model is one generated frame, so a cap of 144 leaves the game 72.
namespace {
hsf::xmx::Status Running(uint32_t most, int hooked, bool published) {
  hsf::xmx::Status s;
  s.max_frames = most;
  s.hooked = hooked;
  s.published = published;
  return s;
}
bool FramesAskedRight() {
  using hsf::xmx::FramesToAsk;
  return 144 / (FramesToAsk(4, Running(1, 1, true)) + 1) == 72 &&
         FramesToAsk(4, Running(5, 1, true)) == 4 &&   // the multi-frame model: as picked
         FramesToAsk(4, Running(1, 0, true)) == 4 &&   // XeMFG not hooked: DLSS-G makes them all
         FramesToAsk(4, Running(1, 1, false)) == 4 &&  // model not known yet
         FramesToAsk(0, Running(5, 1, true)) == 1;
}
}  // namespace

namespace {
using namespace hsf::xmx::discovery;
DWORD frame_thread;
HMODULE initial, late;
HANDLE scanning, resume;
std::atomic<unsigned> worker_scans{0};
bool got_initial = false, got_late = false, wrong_thread = false;

bool MatchModule(HMODULE module) {
  if (module == initial && GetCurrentThreadId() != frame_thread) {
    if (++worker_scans == 1) {
      SetEvent(scanning);
      WaitForSingleObject(resume, 10000);
    }
  }
  return GetProcAddress(module, "slSetTagForFrame") != nullptr;
}

void Found(HMODULE module) {
  wrong_thread |= GetCurrentThreadId() != frame_thread;
  if (module == initial) got_initial = true;
  if (module == late) got_late = true;
}

bool PumpFor(DWORD ms, bool until_found = false) {
  const ULONGLONG end = GetTickCount64() + ms;
  do {
    Poll(Found);
    if (until_found && got_initial && got_late) return true;
    Sleep(5);
  } while (GetTickCount64() < end);
  return got_initial && got_late;
}
}  // namespace

int main() {
  if (!FramesAskedRight()) return 9;
  frame_thread = GetCurrentThreadId();
  wchar_t exe[MAX_PATH]{}, temp[MAX_PATH]{}, copy[MAX_PATH]{};
  if (!GetModuleFileNameW(nullptr, exe, MAX_PATH) || !GetTempPathW(MAX_PATH, temp) || !GetTempFileNameW(temp, L"hsf", 0, copy)) return 1;
  const auto fixture = std::filesystem::path(exe).parent_path() / L"fake_interposer.dll";
  if (!CopyFileW(fixture.c_str(), copy, FALSE)) return 2;
  initial = LoadLibraryW(fixture.c_str());
  scanning = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  resume = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  if (!initial || !scanning || !resume || !hsf::xmx::discovery::Start(MatchModule)) return 3;

  hsf::xmx::discovery::Poll(Found);
  if (WaitForSingleObject(scanning, 5000) != WAIT_OBJECT_0) return 4;
  // The snapshot is already taken. The notification must survive until the worker finishes.
  late = LoadLibraryW(copy);
  SetEvent(resume);
  if (!late || late == initial || !PumpFor(5000, true) || wrong_thread) return 5;
  PumpFor(1500);  // allow notifications from Windows thread-pool initialization to settle
  const unsigned before = worker_scans.load();
  PumpFor(2200);
  if (worker_scans != before) return 6;

  hsf::xmx::discovery::Stop();
  FreeLibrary(late);
  late = LoadLibraryW(copy);
  if (!late) return 7;
  PumpFor(1200);
  if (worker_scans != before) return 8;
  FreeLibrary(late);
  FreeLibrary(initial);
  DeleteFileW(copy);
  CloseHandle(resume);
  CloseHandle(scanning);
  std::puts("Found the preloaded and late copies off the frame thread. No scans while idle.");
  return 0;
}
