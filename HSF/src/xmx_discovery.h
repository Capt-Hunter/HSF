// Discovery for the process running XeFG (the add-on or the helper).
#pragma once

#include <windows.h>

namespace hsf::xmx::discovery {
using Match = bool (*)(HMODULE);
using Visit = void (*)(HMODULE);

// Start once, before the frame loop. False selects the background polling fallback.
bool Start(Match match);
// Called on the frame thread. Only confirmed candidates are handed to visit.
void Poll(Visit visit);
// Before the add-on unloads. A queued snapshot holds its own temporary module reference.
void Stop();
}  // namespace hsf::xmx::discovery
