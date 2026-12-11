#pragma once
// The PC's side of HSF Monitor: load, temperature, clock, power and memory of the graphics card and the processor, read twice a second on a
// thread of its own so a slow driver never holds the window up.
//
// The card comes from NVIDIA's own library (nvml.dll, part of the driver), the processor and the memory from Windows. Only the processor's
// temperature needs MSI Afterburner: Windows has no honest reading of it. Its numbers are read from the shared memory it publishes. Nothing here
// opens a game's process: the game's share of the memory is in Windows' own lists.
#include <cstdint>
#include <vector>

namespace hsf::pc {

constexpr float NONE = -1.f;        // no such reading on this PC
constexpr size_t HISTORY = 120;     // readings kept, one per READ_EVERY_MS: a minute
constexpr unsigned READ_EVERY_MS = 500;

struct Reading {
  float gpu_load = NONE, gpu_temp = NONE, gpu_mhz = NONE, gpu_watts = NONE, gpu_fan = NONE;  // %, C, MHz, W, %
  float vram_used = NONE, vram_total = NONE, vram_game = NONE;                              // GB
  float cpu_load = NONE, cpu_top = NONE, cpu_temp = NONE, cpu_mhz = NONE, cpu_watts = NONE;  // cpu_top: the busiest thread's load
  float ram_used = NONE, ram_total = NONE, ram_game = NONE;
  wchar_t gpu_name[64] = {};
  wchar_t cpu_name[64] = {};
};

struct Snapshot {
  Reading now;
  std::vector<float> gpu, cpu, vram, ram;  // loads in %, oldest first
  uint32_t serial = 0;                     // goes up with every reading
};

// Starts the thread. `first` waits for one whole reading (for a picture), else the first numbers come a moment later.
void Start(bool first);
void Stop();
// The game whose share of the memory is wanted, 0 = none.
void SetGame(uint32_t pid);
// Copies the newest numbers when they are newer than `out`'s; false when nothing changed.
bool Get(Snapshot* out);

}  // namespace hsf::pc
