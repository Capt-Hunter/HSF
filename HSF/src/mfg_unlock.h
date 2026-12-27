// The built-in MFG unlock: DLSS-G's 3x to 6x on an RTX 40 (Ada), and DLSS-G itself, 2x to 6x, on RTX 30 and 20, with no other mod.
//
// RTX 40. NVIDIA's generator file (nvngx_dlssg.dll, or the NVIDIA App's
// copy under another name) allows more than 2x only when the card says it is an RTX 50. HSF changes two things in the copy that is loaded in memory,
// never the file on disk (NGX checks its signature as it loads):
//   the gate      its compares of the card's architecture number against 0x1b0 (RTX 50) become compares against 0x190 (RTX 40). One decides how many
//                 frames DLSS-G offers, the other how it generates: with only the first changed the extra frames are black.
//   the motion    the RTX 40 version of one GPU program mixes the two real frames with a fixed 0.5, so at 4x all three made frames would be the same
//                 halfway picture. It is rewritten to use each frame's own time, and the driver compiles it.
// This has to happen before NGX asks the file what the card can do, so it is done from Windows' own DLL load notification.
//
// Ported from MFGAdaUnlock-RenoDx by ImDreamt (MIT, Copyright (c) 2026 ImDreamt), commit 5846378: generic_gate.hpp, midpoint.hpp and gpu_arch.hpp. The
// halfway problem and its cure are dashdogy's (RTX40MFG-Unlock, MIT). Licences: third_party/mfgadaunlock/LICENSE and THIRD_PARTY_NOTICES.md.
//
// RTX 30 (Ampere) and RTX 20 (Turing), EXPERIMENTAL. DLSS-G has no code for them and NVIDIA's files turn them down, so on top of the above:
//   the programs  every GPU program in the file is rewritten in memory from its RTX 40 text for shader model 8.6 (RTX 30: the target line) or 7.5 (RTX 20:
//                 also the instructions that card lacks), and the driver compiles them. The rewriting is nefh's (MFGAmpereUnlock-RenoDx, MIT, commit 3c70c8b:
//                 third_party/mfgampereunlock).
//   the networks  DLSS-G is made to pick the text version of its networks, not the ready-made RTX 40 one.
//   the answers   Streamline, NGX and DLSS-G are told the card is an RTX 40 when they ask the driver, and the file's own lowest card is lowered. The game sees
//                 the real card. From MFGAdaUnlock-RenoDx's preada_admission.hpp and dashdogy's MFG-Unlocker (MIT).
// A file that cannot be rewritten is made to ask for a card nobody has, so frame generation is turned down instead of running code the card cannot run.
// HSF has to be in the process before Streamline starts: Status::late says when it was not. Crash protection: U1_older_cards (safe_try.h), in games only.
//
// Does nothing on an RTX 50 (it has MFG), on older cards, and when another unlocker is loaded (MFG-Unlocker, the RenoDX MFG unlock add-on or
// dlssg_for_sm86): that one does the job then. Anything unexpected in the file: nothing is changed and the log says why, so 2x works as before.
#pragma once

#include <windows.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace hsf::unlock {

using LogFunction = void (*)(const char* text);

enum class Card { unknown, older, turing, ampere, ada, blackwell, mixed };

// Once per process, as early as possible (the add-on's DllMain, the helper's start). HSF.ini MfgUnlock=0 turns it off.
// xemfg: XeMFG makes the frames in this run, so NVIDIA's motion program does not matter. Without it, a file whose motion program HSF does not know stays
// at 2x: the same halfway picture two or three times is worse than 2x.
// PretendRtx40 is a test for an RTX 50: this process is told that the card is an RTX 40, so DLSS-G locks itself to 2x and the unlock has real work to do.
//   1 = with the whole unlock, 2 = the gate only (to see the halfway frames), 3 = no unlock at all (to see the lock).
//   1 and 2 run NVIDIA's own generator too: they make DLSS-G pick the version of its networks that the driver compiles, as an RTX 50 cannot run the
//   ready-made RTX 40 one (3 leaves that alone, so it needs XeMFG).
//   4 = the RTX 50 as it is but with the RTX 40's motion program, rewritten; 5 = the same, not rewritten. The RTX 50 does not use that program.
//   30 = the card says RTX 30, with the whole unlock and every program as RTX 30 code, which an RTX 50 runs too; 20 = the same as an RTX 20.
//   31 and 21 = the card says RTX 30 or 20 and nothing is unlocked (to see the refusal).
void Start(const wchar_t* ini_path, bool xemfg, LogFunction log);
// From a frame loop: writes the lines kept back while a DLL was loading (no logging under Windows' loader lock).
void Poll();
// Before the add-on unloads. What was changed in DLSS-G stays.
void Stop();

struct Status {
  Card card = Card::unknown;
  bool wanted = false;     // this run unlocks: an RTX 40, 30 or 20 (or the test), not turned off
  bool older = false;      // ... and it is an RTX 30 or 20
  bool late = false;       // RTX 30 or 20, and Streamline was in the process before HSF: it has turned the card down already
  const char* trouble = nullptr;  // RTX 30 or 20: why DLSS-G cannot run, for the player; null = nothing known
  bool pretend = false;    // PretendRtx40
  bool stood_aside = false;  // another unlocker is loaded
  int files = 0;           // DLSS-G copies seen
  int gates = 0;           // copies whose gate is open
  int motions = 0;         // copies whose motion program is rewritten
  int converted = 0;       // RTX 30 or 20: copies whose programs are rewritten
};
Status Snapshot();
// RTX 40, 30 and 20: a DLSS-G file whose motion program HSF does not know was opened up for XeMFG only. NVIDIA's own frames would all be the same halfway
// picture at 3x and up, so going back to DLSS-G needs a restart.
// The driver's own old copy does not count when another file is fine: NGX leaves it for the newer one.
bool NeedsXemfg();
// The same kind of file in a run that started with DLSS-G: it was left at 2x. XeMFG picked while the game runs gets 3x to 6x only after a restart.
bool ShutForXemfg();

// ---- Public for the test ----
Card CardFromDeviceId(uint32_t device_id);
struct GateHit {
  uint32_t rva = 0;
  uint32_t size = 0;  // 6: cmp r32, imm32; 5: cmp eax, imm32
};
// Every compare against the RTX 50's architecture number in the module's code, and whether they are the ones HSF knows.
std::vector<GateHit> FindGates(HMODULE module);
bool GatesUsable(const std::vector<GateHit>& hits);
// Both, on a module mapped as code. `why` says what was done, or why not.
bool OpenGates(HMODULE module, std::string* why);
// rewrite false: the RTX 40 program is kept as it is, only the ready-made versions behind it are dropped (the test's halfway frames).
bool FixMotion(HMODULE module, bool rewrite, std::string* why);
// RTX 30 (sm 86) or RTX 20 (sm 75): the programs, the networks, the lowest card and the motion program. The number of programs, 0 when a part is missing,
// -1 when the file was refused. Sets the shader model for later FixMotion calls too.
int ConvertForTest(HMODULE module, uint32_t sm, std::string* why);

}  // namespace hsf::unlock
