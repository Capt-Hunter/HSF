// The PC's numbers for HSF Monitor (pc_stats.h).
#include "pc_stats.h"

#include <windows.h>

#include <pdh.h>
#include <pdhmsg.h>
#include <winternl.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

namespace hsf::pc {
namespace {

constexpr float GB = 1024.f * 1024.f * 1024.f;

// ---- The graphics card: NVIDIA's management library, as nvidia-smi uses it ----

struct Nvml {
  using Device = void*;
  struct Load {
    unsigned gpu, memory;
  };
  struct Memory {
    unsigned long long total, free, used;
  };
  HMODULE dll = nullptr;
  Device card = nullptr;
  int(__cdecl* shutdown)() = nullptr;
  int(__cdecl* load)(Device, Load*) = nullptr;
  int(__cdecl* temperature)(Device, int, unsigned*) = nullptr;
  int(__cdecl* clock)(Device, int, unsigned*) = nullptr;
  int(__cdecl* power)(Device, unsigned*) = nullptr;
  int(__cdecl* fan)(Device, unsigned*) = nullptr;
  int(__cdecl* memory)(Device, Memory*) = nullptr;
  bool initialized = false;
  wchar_t name[64] = {};

  ~Nvml() {
    if (initialized && shutdown != nullptr) shutdown();
    if (dll != nullptr) FreeLibrary(dll);
  }

  template <typename F>
  bool Find(F* out, const char* what) {
    *out = reinterpret_cast<F>(reinterpret_cast<void*>(GetProcAddress(dll, what)));
    return *out != nullptr;
  }

  // The NVIDIA card with the most memory: the one games run on.
  void Open() {
    dll = LoadLibraryExW(L"nvml.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (dll == nullptr) return;
    int(__cdecl * init)() = nullptr;
    int(__cdecl * count_of)(unsigned*) = nullptr;
    int(__cdecl * by_index)(unsigned, Device*) = nullptr;
    int(__cdecl * name_of)(Device, char*, unsigned) = nullptr;
    if (!Find(&init, "nvmlInit_v2") || !Find(&count_of, "nvmlDeviceGetCount_v2") || !Find(&by_index, "nvmlDeviceGetHandleByIndex_v2") ||
        !Find(&memory, "nvmlDeviceGetMemoryInfo") || !Find(&name_of, "nvmlDeviceGetName") || init() != 0)
      return;
    initialized = true;
    Find(&shutdown, "nvmlShutdown");
    Find(&load, "nvmlDeviceGetUtilizationRates");
    Find(&temperature, "nvmlDeviceGetTemperature");
    Find(&clock, "nvmlDeviceGetClockInfo");
    Find(&power, "nvmlDeviceGetPowerUsage");
    Find(&fan, "nvmlDeviceGetFanSpeed");
    unsigned count = 0;
    count_of(&count);
    unsigned long long most = 0;
    for (unsigned i = 0; i < count; ++i) {
      Device device = nullptr;
      Memory m{};
      if (by_index(i, &device) != 0 || memory(device, &m) != 0 || m.total <= most) continue;
      most = m.total;
      card = device;
    }
    char text[96] = "";
    if (card == nullptr || name_of(card, text, sizeof(text)) != 0) return;
    const char* from = text;
    for (const char* skip : {"NVIDIA ", "GeForce "})
      if (std::strncmp(from, skip, std::strlen(skip)) == 0) from += std::strlen(skip);
    MultiByteToWideChar(CP_UTF8, 0, from, -1, name, 63);
  }

  void Read(Reading* r) const {
    if (card == nullptr) return;
    Load l{};
    Memory m{};
    unsigned v = 0;
    if (load != nullptr && load(card, &l) == 0) r->gpu_load = static_cast<float>(l.gpu);
    if (temperature != nullptr && temperature(card, 0, &v) == 0) r->gpu_temp = static_cast<float>(v);
    if (clock != nullptr && clock(card, 0, &v) == 0) r->gpu_mhz = static_cast<float>(v);
    if (power != nullptr && power(card, &v) == 0) r->gpu_watts = static_cast<float>(v) / 1000.f;
    if (fan != nullptr && fan(card, &v) == 0) r->gpu_fan = static_cast<float>(v);
    if (memory(card, &m) == 0) {
      r->vram_used = static_cast<float>(m.used) / GB;
      r->vram_total = static_cast<float>(m.total) / GB;
    }
    wcscpy_s(r->gpu_name, name);
  }
};

// ---- The processor and the memory: Windows ----

struct Processor {
  std::vector<SYSTEM_PROCESSOR_PERFORMANCE_INFORMATION> before;
  wchar_t name[64] = {};

  void Open() {
    wchar_t text[96] = L"";
    DWORD size = sizeof(text);
    RegGetValueW(HKEY_LOCAL_MACHINE, L"HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0", L"ProcessorNameString", RRF_RT_REG_SZ, nullptr, text, &size);
    // "AMD Ryzen 7 9800X3D 8-Core Processor" is shown as "Ryzen 7 9800X3D", "Intel(R) Core(TM) i7-14700K" as "Core i7-14700K".
    std::wstring all = text;
    for (const wchar_t* out : {L"(R)", L"(TM)", L"AMD ", L"Intel ", L" CPU", L" Processor"})
      for (size_t at; (at = all.find(out)) != std::wstring::npos;) all.erase(at, wcslen(out));
    if (const size_t core = all.find(L"-Core"); core != std::wstring::npos) {
      const size_t space = all.rfind(L' ', core);
      if (space != std::wstring::npos) all.resize(space);
    }
    if (const size_t speed = all.find(L" @"); speed != std::wstring::npos) all.resize(speed);
    while (!all.empty() && all.back() == L' ') all.pop_back();
    wcsncpy_s(name, all.c_str(), _TRUNCATE);
  }

  void Read(Reading* r) {
    SYSTEM_INFO info{};
    GetSystemInfo(&info);
    std::vector<SYSTEM_PROCESSOR_PERFORMANCE_INFORMATION> now(info.dwNumberOfProcessors);
    ULONG got = 0;
    if (NtQuerySystemInformation(SystemProcessorPerformanceInformation, now.data(), static_cast<ULONG>(now.size() * sizeof(now[0])), &got) < 0) return;
    now.resize(got / sizeof(now[0]));
    if (before.size() == now.size() && !now.empty()) {
      double busy_all = 0, time_all = 0, top = 0;
      for (size_t i = 0; i < now.size(); ++i) {
        // Kernel time holds the idle time too.
        const double idle = static_cast<double>(now[i].IdleTime.QuadPart - before[i].IdleTime.QuadPart);
        const double time = static_cast<double>(now[i].KernelTime.QuadPart - before[i].KernelTime.QuadPart + now[i].UserTime.QuadPart - before[i].UserTime.QuadPart);
        if (time <= 0) continue;
        const double busy = std::clamp(time - idle, 0., time);
        busy_all += busy;
        time_all += time;
        top = std::max(top, busy / time);
      }
      if (time_all > 0) {
        r->cpu_load = static_cast<float>(busy_all / time_all * 100.);
        r->cpu_top = static_cast<float>(top * 100.);
      }
    }
    before = std::move(now);
    wcscpy_s(r->cpu_name, name);
    MEMORYSTATUSEX memory{sizeof(memory)};
    if (GlobalMemoryStatusEx(&memory)) {
      // What is in the PC, not what Windows may use of it: 32 GB, not 31.
      ULONGLONG installed_kb = 0;
      r->ram_total = GetPhysicallyInstalledSystemMemory(&installed_kb) ? static_cast<float>(installed_kb) / (1024.f * 1024.f) : static_cast<float>(memory.ullTotalPhys) / GB;
      r->ram_used = static_cast<float>(memory.ullTotalPhys - memory.ullAvailPhys) / GB;
    }
  }
};

// Windows' performance counters: the processor's real clock and power, and what one process holds of the memory.
struct Counters {
  PDH_HQUERY query = nullptr, game_query = nullptr;
  PDH_HCOUNTER speed = nullptr, base = nullptr, watts = nullptr, vram = nullptr;
  uint32_t pid = 0;

  ~Counters() {
    if (game_query != nullptr) PdhCloseQuery(game_query);
    if (query != nullptr) PdhCloseQuery(query);
  }

  static bool Value(PDH_HCOUNTER counter, double* out) {
    PDH_FMT_COUNTERVALUE value{};
    if (counter == nullptr || PdhGetFormattedCounterValue(counter, PDH_FMT_DOUBLE | PDH_FMT_NOCAP100, nullptr, &value) != ERROR_SUCCESS ||
        (value.CStatus != PDH_CSTATUS_VALID_DATA && value.CStatus != PDH_CSTATUS_NEW_DATA))
      return false;
    *out = value.doubleValue;
    return true;
  }

  void Open() {
    if (PdhOpenQueryW(nullptr, 0, &query) != ERROR_SUCCESS) {
      query = nullptr;
      return;
    }
    const auto add = [&](const wchar_t* path, PDH_HCOUNTER* out) {
      if (PdhAddEnglishCounterW(query, path, 0, out) != ERROR_SUCCESS) *out = nullptr;
    };
    add(L"\\Processor Information(_Total)\\% Processor Performance", &speed);
    add(L"\\Processor Information(_Total)\\Processor Frequency", &base);
    // Not on every PC: needs a processor and a Windows that measure it.
    add(L"\\Energy Meter(RAPL_Package0_PKG)\\Power", &watts);
    PdhCollectQueryData(query);
  }

  void Follow(uint32_t game) {
    if (game == pid) return;
    pid = game;
    if (game_query != nullptr) PdhCloseQuery(game_query);
    game_query = nullptr;
    vram = nullptr;
    if (pid == 0 || PdhOpenQueryW(nullptr, 0, &game_query) != ERROR_SUCCESS) return;
    wchar_t path[96];
    swprintf_s(path, L"\\GPU Process Memory(pid_%u_*)\\Dedicated Usage", pid);
    if (PdhAddEnglishCounterW(game_query, path, 0, &vram) != ERROR_SUCCESS) vram = nullptr;
  }

  void Read(Reading* r) {
    if (query != nullptr && PdhCollectQueryData(query) == ERROR_SUCCESS) {
      double percent = 0, mhz = 0, milliwatts = 0;
      if (Value(speed, &percent) && Value(base, &mhz) && percent > 0 && mhz > 0) r->cpu_mhz = static_cast<float>(percent * mhz / 100.);
      if (Value(watts, &milliwatts) && milliwatts > 0) r->cpu_watts = static_cast<float>(milliwatts / 1000.);
    }
    if (vram == nullptr || PdhCollectQueryData(game_query) != ERROR_SUCCESS) return;
    // One value per graphics card the game has memory on; the biggest is the card it runs on.
    DWORD bytes = 0, count = 0;
    if (PdhGetFormattedCounterArrayW(vram, PDH_FMT_LARGE, &bytes, &count, nullptr) != static_cast<PDH_STATUS>(PDH_MORE_DATA)) return;
    std::vector<uint8_t> room(bytes);
    auto* const items = reinterpret_cast<PDH_FMT_COUNTERVALUE_ITEM_W*>(room.data());
    if (PdhGetFormattedCounterArrayW(vram, PDH_FMT_LARGE, &bytes, &count, items) != ERROR_SUCCESS) return;
    LONGLONG most = 0;
    for (DWORD i = 0; i < count; ++i)
      if (items[i].FmtValue.CStatus == PDH_CSTATUS_VALID_DATA || items[i].FmtValue.CStatus == PDH_CSTATUS_NEW_DATA) most = std::max(most, items[i].FmtValue.largeValue);
    if (most > static_cast<LONGLONG>(GB / 20.f)) r->vram_game = static_cast<float>(most) / GB;
  }
};

// The game's share of the RAM, from Windows' list of all processes.
void ReadGameRam(uint32_t pid, Reading* r) {
  static std::vector<uint8_t> s_room(1 << 20);
  if (pid == 0) return;
  ULONG need = 0;
  LONG status = NtQuerySystemInformation(SystemProcessInformation, s_room.data(), static_cast<ULONG>(s_room.size()), &need);
  if (status == static_cast<LONG>(0xC0000004)) {  // too small
    s_room.resize(need + (1 << 16));
    status = NtQuerySystemInformation(SystemProcessInformation, s_room.data(), static_cast<ULONG>(s_room.size()), &need);
  }
  if (status < 0) return;
  for (size_t at = 0;;) {
    const auto* const p = reinterpret_cast<const SYSTEM_PROCESS_INFORMATION*>(s_room.data() + at);
    if (static_cast<uint32_t>(reinterpret_cast<uintptr_t>(p->UniqueProcessId)) == pid) {
      if (p->WorkingSetSize > GB / 20.f) r->ram_game = static_cast<float>(p->WorkingSetSize) / GB;
      return;
    }
    if (p->NextEntryOffset == 0) return;
    at += p->NextEntryOffset;
  }
}

// ---- MSI Afterburner's shared memory: what Windows does not know ----

// The start of its header and the parts of an entry used here, as its published SDK lays them out.
void ReadAfterburner(Reading* r) {
  const HANDLE mapping = OpenFileMappingW(FILE_MAP_READ, FALSE, L"MAHMSharedMemory");
  if (mapping == nullptr) return;
  if (const auto* const view = static_cast<const uint8_t*>(MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, 0))) {
    struct Header {
      DWORD signature, version, size, entries, entry_size;
    } header{};
    MEMORY_BASIC_INFORMATION info{};
    if (VirtualQuery(view, &info, sizeof(info)) != 0 && info.RegionSize >= sizeof(header)) std::memcpy(&header, view, sizeof(header));
    constexpr size_t NAME = 260, DATA = NAME * 5;  // five texts, then the number
    if (header.signature == 0x4D41484D && header.size >= sizeof(header) && header.size <= info.RegionSize && header.entry_size >= DATA + sizeof(float) &&
        header.entries < 1000) {
      for (DWORD i = 0; i < header.entries; ++i) {
        const uint64_t at = static_cast<uint64_t>(header.size) + static_cast<uint64_t>(i) * header.entry_size;
        if (at > info.RegionSize || info.RegionSize - at < DATA + sizeof(float)) break;
        const char* const name = reinterpret_cast<const char*>(view + static_cast<size_t>(at));
        float value = 0.f;
        std::memcpy(&value, view + static_cast<size_t>(at) + DATA, sizeof(value));
        if (!(value > 0.f && value < 100000.f)) continue;  // FLT_MAX while it has no reading
        if (strncmp(name, "CPU temperature", NAME) == 0) r->cpu_temp = value;
        if (strncmp(name, "CPU power", NAME) == 0 && r->cpu_watts == NONE) r->cpu_watts = value;
      }
    }
    UnmapViewOfFile(view);
  }
  CloseHandle(mapping);
}

// ---- The thread ----

std::mutex g_lock;
Snapshot g_shared;
std::atomic<uint32_t> g_game{0};
HANDLE g_stop = nullptr;
std::thread g_thread;

struct ReadySignal {
  std::mutex mutex;
  std::condition_variable cv;
  bool done = false;
};

void Run(std::shared_ptr<ReadySignal> ready) {
  Nvml card;
  Processor processor;
  Counters counters;
  card.Open();
  processor.Open();
  counters.Open();
  Reading nothing;
  processor.Read(&nothing);  // loads are the difference of two looks
  bool first = true;
  while (g_stop != nullptr && WaitForSingleObject(g_stop, first ? 250 : READ_EVERY_MS) == WAIT_TIMEOUT) {
    Reading r;
    card.Read(&r);
    processor.Read(&r);
    const uint32_t game = g_game;
    counters.Follow(game);
    counters.Read(&r);
    ReadGameRam(game, &r);
    ReadAfterburner(&r);
    {
      const std::lock_guard lock(g_lock);
      g_shared.now = r;
      ++g_shared.serial;
      const auto keep = [](std::vector<float>* line, float value) {
        if (value < 0.f) return;
        if (line->size() >= HISTORY) line->erase(line->begin());
        line->push_back(std::min(value, 100.f));
      };
      keep(&g_shared.gpu, r.gpu_load);
      keep(&g_shared.cpu, r.cpu_load);
      keep(&g_shared.vram, r.vram_total > 0.f ? r.vram_used / r.vram_total * 100.f : NONE);
      keep(&g_shared.ram, r.ram_total > 0.f ? r.ram_used / r.ram_total * 100.f : NONE);
    }
    if (first && ready) {
      {
        const std::lock_guard lock(ready->mutex);
        ready->done = true;
      }
      ready->cv.notify_all();
    }
    first = false;
  }
  if (ready) {
    const std::lock_guard lock(ready->mutex);
    ready->done = true;
    ready->cv.notify_all();
  }
}

}  // namespace

void Start(bool first) {
  g_stop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  if (g_stop == nullptr) return;
  auto ready = first ? std::make_shared<ReadySignal>() : nullptr;
  g_thread = std::thread(Run, ready);
  if (ready) {
    std::unique_lock lock(ready->mutex);
    ready->cv.wait_for(lock, std::chrono::seconds(5), [&] { return ready->done; });
  }
}

void Stop() {
  if (g_thread.joinable()) {
    if (g_stop != nullptr) SetEvent(g_stop);
    g_thread.join();
  }
  if (g_stop != nullptr) {
    CloseHandle(g_stop);
    g_stop = nullptr;
  }
}

void SetGame(uint32_t pid) { g_game = pid; }

bool Get(Snapshot* out) {
  const std::lock_guard lock(g_lock);
  if (out->serial == g_shared.serial) return false;
  *out = g_shared;
  return true;
}

}  // namespace hsf::pc
