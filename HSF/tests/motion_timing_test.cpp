// DLSS-only on the game Streamline route must survive generated presents and stop on a real input gap.
#include "../src/motion_timing.h"

#include <cstdio>

int main() {
  using hsf::motiontiming::DlssInputs;
  DlssInputs inputs;
  if (inputs.Ready(10, 100)) return 1;
  inputs.motion = {9, 90};  // tags may arrive before the game's next evaluate advances the token
  inputs.depth = {9, 90};
  if (inputs.Ready(10, 100)) return 2;
  inputs.evaluate = {10, 100};
  if (!inputs.Ready(10, 105) || !inputs.Ready(10, 110)) return 3;
  if (inputs.Ready(11, 120) || inputs.Ready(10, 400)) return 4;
  inputs.evaluate = {11, 120};
  inputs.motion = {11, 120};
  if (inputs.Ready(11, 120)) return 5;  // old depth
  inputs.motion = {};
  inputs.depth = {11, 120};
  if (inputs.Ready(11, 125)) return 6;
  inputs.motion = {11, 125};
  if (!inputs.Ready(11, 125)) return 7;
  std::puts("DLSS input loss and recovery passed");
  return 0;
}
