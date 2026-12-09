#include "xmx_discovery.h"

#include <psapi.h>

#include <atomic>
#include <mutex>
#include <new>
#include <vector>

namespace hsf::xmx::discovery {
namespace {
// The notification runs under the loader lock. Leave all Windows calls and module inspection to normal threads.
using Notify = VOID(CALLBACK*)(ULONG, const void*, void*);
using Register = LONG(NTAPI*)(ULONG, Notify, void*, void**);
using Unregister = LONG(NTAPI*)(void*);
std::atomic<bool> dirty{true};
static_assert(decltype(dirty)::is_always_lock_free);
void* cookie = nullptr;
Unregister unregister_loads = nullptr;
Match matches = nullptr;

enum class Watch { stopped, notifications, polling };
std::atomic<Watch> watch{Watch::stopped};
enum class Scan { idle, running, ready };
std::atomic<Scan> state{Scan::idle};
// Only the worker touches candidates while running. Poll consumes them after the release/acquire handoff.
std::vector<HMODULE> candidates;
std::mutex pump;
ULONGLONG next_scan = 0;

VOID CALLBACK Loaded(ULONG reason, const void*, void*) {
  if (reason == 1) dirty.store(true, std::memory_order_relaxed);
}

struct Reference {
  HMODULE module = nullptr;
  explicit Reference(HMODULE address) {
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, reinterpret_cast<LPCWSTR>(address), &module);
  }
  ~Reference() { if (module) FreeLibrary(module); }
};

bool Snapshot() {
  std::vector<HMODULE> modules(256);
  DWORD bytes = 0;
  for (;;) {
    const auto capacity = static_cast<DWORD>(modules.size() * sizeof(HMODULE));
    if (!EnumProcessModules(GetCurrentProcess(), modules.data(), capacity, &bytes)) return false;
    modules.resize(bytes / sizeof(HMODULE));
    if (bytes <= capacity) break;
  }
  for (HMODULE base : modules) {
    // A DLL can unload or be replaced between enumeration and inspection.
    Reference ref(base);
    if (ref.module && ref.module == base && matches(base)) candidates.push_back(base);
  }
  return true;
}

VOID CALLBACK Discover(PTP_CALLBACK_INSTANCE instance, void* self) {
  FreeLibraryWhenCallbackReturns(instance, static_cast<HMODULE>(self));
  try {
    if (!Snapshot()) dirty.store(true);
  } catch (const std::bad_alloc&) {
    dirty.store(true);
  }
  state.store(Scan::ready, std::memory_order_release);
}
}  // namespace

bool Start(Match match) {
  matches = match;
  const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
  const auto reg = reinterpret_cast<Register>(GetProcAddress(ntdll, "LdrRegisterDllNotification"));
  unregister_loads = reinterpret_cast<Unregister>(GetProcAddress(ntdll, "LdrUnregisterDllNotification"));
  // Subscribe before the initial snapshot so a DLL arriving during startup also gets considered.
  const bool subscribed = reg && unregister_loads && reg(0, Loaded, nullptr, &cookie) == 0;
  if (!subscribed) cookie = nullptr;
  watch.store(subscribed ? Watch::notifications : Watch::polling, std::memory_order_release);
  return subscribed;
}

void Poll(Visit visit) {
  const Watch mode = watch.load(std::memory_order_acquire);
  if (mode == Watch::stopped) return;
  const Scan pending = state.load(std::memory_order_acquire);
  if (pending == Scan::running || (pending == Scan::idle && mode == Watch::notifications && !dirty.load(std::memory_order_relaxed))) return;
  std::unique_lock lock(pump, std::try_to_lock);
  if (!lock) return;
  switch (state.load(std::memory_order_acquire)) {
    case Scan::running: return;
    case Scan::ready:
      for (HMODULE candidate : candidates) {
        Reference ref(candidate);
        if (ref.module && ref.module == candidate && matches(candidate)) visit(candidate);
      }
      candidates.clear();
      state.store(Scan::idle, std::memory_order_release);
      break;
    case Scan::idle: break;
  }

  const ULONGLONG now = GetTickCount64();
  if (now < next_scan || (!dirty.exchange(false) && mode == Watch::notifications)) return;
  next_scan = now + 1000;  // coalesce bursts of loads, or retry when notifications are unavailable
  HMODULE self = nullptr;
  state.store(Scan::running, std::memory_order_release);
  if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, reinterpret_cast<LPCWSTR>(&Discover), &self)) {
    if (TrySubmitThreadpoolCallback(Discover, self, nullptr)) return;
    FreeLibrary(self);
  }
  dirty.store(true);
  state.store(Scan::idle, std::memory_order_release);
}

void Stop() {
  watch.store(Watch::stopped, std::memory_order_release);
  if (cookie) unregister_loads(cookie);
  cookie = nullptr;
}
}  // namespace hsf::xmx::discovery
