#pragma once
namespace hsf::reflex2 {
// hsf-dlssg-helper64.exe --mouse <the game's process id>: reads raw mouse motion for the warp until the game ends (mouse_link.h). Returns the exit code.
int RunMouseReader(const wchar_t* game_pid);
}  // namespace hsf::reflex2
