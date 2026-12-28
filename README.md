<h1 align="center">HSF — Hunter's Sloppy Frames</h1>

<p align="center"><b>NVIDIA DLSS Frame Generation for games that never had it.</b><br>
A ReShade add-on. Up to 6x. DirectX 9, 11, 12, Vulkan and OpenGL. 32-bit and 64-bit. SDR and HDR.</p>

<p align="center">
  <a href="https://github.com/Capt-Hunter/HSF/releases"><b>Download</b></a> ·
  <a href="docs/user-guide.md"><b>User guide</b></a> ·
  <a href="docs/troubleshooting.md"><b>Troubleshooting</b></a> ·
  <a href="#install"><b>Install</b></a>
</p>

<p align="center">
  <a href="docs/images/hsf-main-0.14.png"><img src="docs/images/hsf-main-0.14.png" width="40%" alt="HSF 0.14 at a glance: hardware, built-in MFG unlock, Reflex 2 beta, three FG engines, install steps, known issues, bug report"></a>
  <a href="docs/images/hsf-patch-0.14.png"><img src="docs/images/hsf-patch-0.14.png" width="40%" alt="HSF 0.14 patch notes: ANR and three engines switched live, much better Reflex 2, DirectX 12 from the first launch, and fixes"></a>
</p>
<p align="center"><sub>Click a card to see it full size.</sub></p>

> **Status:** preview (0.14). HSF runs in a wide range of games across DX9, DX11, DX12, Vulkan and OpenGL (experimental), from old 32-bit titles to path-traced ones, and in PS3 and PS5 emulators. If a game misbehaves, send the log: see [troubleshooting](docs/troubleshooting.md).

## New in 0.14

- **ANR, a third frame generation engine (EXPERIMENTAL).** Apex Compute's neural frame generation, 2x to 6x, next to DLSS-G and XeMFG. HSF does not ship it: get their ANR FG zip from [their page](https://github.com/apex-compute/ANR/releases) and unpack it into a folder `HSF_anr` next to `HSF.ini`. Do not run its installer. Built on what [Bish-Mikh](https://github.com/Bish-Mikh/HSF) worked out.
- **Reflex 2, much better (BETA).** Your weapon and hands stay put when you look around, the HUD holds still in more games, turning no longer tilts the picture, and your mouse is tracked better. Works with all three engines, in DirectX 12 games with DLSS. It still needs your own `nvngx_latewarp.dll`.
- **Switch engines while you play.** DLSS-G, XeMFG and ANR change at once in the FG ENGINE row, with no restart. The few games that do not allow it say so in the menu.
- **DirectX 12 games work from the first launch.** A few still ask for one restart.
- **PROTECT GAME HUD** is now in the main menu, and works with the game's own frame generation off.
- **Fixes.** No more driver crash or broken geometry in games that run DLSS on async compute. No more freeze on a black screen in games with their own frame generation. No more crash at start-up when HSF looks for DLSS-G (Death Stranding). Frame generation works in games where ReShade runs no effect. Smoother frames in DirectX 12 games where HSF brings its own Streamline.

Full patch notes are on the [0.14 release](https://github.com/Capt-Hunter/HSF/releases/tag/v0.14).

## New in 0.13

- **Reflex 2 Frame Warp (BETA), DirectX 12 games.** Right before each picture is shown, real and generated, HSF turns it to your newest mouse or controller input. Off by default: turn on **REFLEX 2 BETA** in the HSF menu. HSF does not ship NVIDIA's `nvngx_latewarp.dll`: bring your own, put it in `HSF_streamline`, and restart the game once. Warp moves the whole picture with your input, so the picture slides and its edges can smear: try it and leave it off if you don't like it. In some games parts of the HUD still move with the picture.
- **OpenGL games (EXPERIMENTAL)**, through the helper route. Thanks to [RankFTW](https://github.com/RankFTW).
- **ALL SWITCHES button** in ADVANCED shows every crash protection and switch, the ones your game doesn't use included.
- **File details** on HSF's files, so Windows and ReShade show HSF's real name and version.
- **Fixes.** No more crash at start-up in games with their own Streamline (for example Cyberpunk 2077 with mods): HSF goes back to the game's own Streamline. No hitch when the motion switches from DLSS to flow. No more missing frames in some DirectX 11 games with REFramework. Depth stays when a Vulkan or OpenGL game changes its depth buffer.

Full patch notes are on the [0.13 release](https://github.com/Capt-Hunter/HSF/releases/tag/v0.13).

## New in 0.12

- **DLSS-G on RTX 30 and RTX 20, built in (EXPERIMENTAL).** HSF runs NVIDIA's DLSS Frame Generation on these cards by itself, 2x to 6x, with no MFG-Unlocker. RTX 40 gets 3x to 6x the same way. Nothing on disk is changed; it all happens in memory. If another unlocker is already loaded, HSF leaves the job to it. If the unlock crashes a game, HSF turns it off at the next start and says so in the menu. Tested on a real RTX 3080 with both engines; RTX 20 has not run on a real card yet.
- **XeMFG 3x to 6x with no unlocker file.** HSF sets up Intel's multi-frame model itself.
- **XeMFG on the tensor cores.** A new XEMFG RUNS ON row (AUTO / TENSOR / SHADERS). AUTO times both on your card and keeps the faster one. The picture is the same.
- **HSF Monitor.** A window outside the game, for a second screen: FG FPS, base FPS, 1% low, a frame graph with hitches in red, your PC's load and temperatures, and HSF's controls. It never takes the focus from the game.
- **Session recording.** Press REC in HSF Monitor or Ctrl+Shift+F9 in the game. Every real frame is saved, with a report of averages, 1% low and every hitch. Compare two sessions side by side, or save as CSV.
- **MINI overlay**, now the default, and a new HUD number style.
- **AUTO SWITCH** on the MOTION row. Off: frame generation waits for the game's DLSS data and never uses flow, so HSF works in DLSS games with every ReShade effect turned off (NostromoUS).
- **Fixes.** Generated frames follow the game's own V-Sync in DX9, DX11 and Vulkan games, and G-Sync should keep working there. XeMFG works on every launch, not only the first, and no longer shows only the real frames or a regular frame time spike with VRR flicker (NostromoUS). DLSS motion in some Unity DX11 games is no longer upside down. LaunchPad is switched on in DX11 games on a fresh install. ReShade's menu is no longer far too bright in some HDR DX12 games (NostromoUS).

Thanks to nefh, ImDreamt and dashdogy, whose open-source work the unlocks and XeMFG build on (see Credits below), and to Chomp for the first RTX 30 tests.

## New in 0.10.1

- **Vulkan games with a RenoDX HDR mod no longer crash** a few seconds after frame generation starts (Red Dead Redemption 2). Found and fixed by [Theivedd](https://github.com/Theivedd).
- **OVERLAY CORNER key.** A new row in KEYBINDS moves the on-screen overlay to the next corner, clockwise, without opening the menu. None by default. Added by [RankFTW](https://github.com/RankFTW).

## New in 0.10

- **XeMFG, a second frame generation engine (EXPERIMENTAL).** Intel's XeSS frame generation makes the frames inside DLSS-G, and DLSS-G still presents, paces and runs Reflex. It works on every route, 2x to 6x. Pick it in the new FG ENGINE row and restart the game. Intel's files now ship in the zip, in `HSF_streamline`. In 0.10, 3x to 6x also need MFG-Unlocker or MFGAdaUnlock's RenoDX add-on; the next version sets them up itself.
- **ReLimiter support.** HSF works with [ReLimiter](https://github.com/RankFTW/ReLimiter) on every route, the helper route included. ReLimiter sees the generated frames and paces them.
- **REFramework support.** Games with REFramework no longer hang on a black screen at start. Use a current REFramework nightly.
- **MFG-Unlocker warning on RTX 20 and 30.** When it is missing or not loaded, the menu, the overlay and the DLSS finder say so in red and tell you what to do.
- **Follows MFG-Unlocker's multiplier.** HSF uses the multiplier MFG-Unlocker sets, with no extra toggle.
- **No-depth warning.** When ReShade's Generic Depth add-on is switched off, the menu and the overlay say so in red and tell you how to turn it back on.
- **Fixes.** Motion stays right when the game's DLSS drops its render size. FP16 HDR games with ReLimiter no longer go black. HDR colours no longer drift back to SDR. Games where HSF brings its own Streamline no longer crash on exit with MFG-Unlocker. The menu says so when a game's own Streamline has no DLSS-G.

## What you get

- **Frame generation in games without it.** HSF feeds DLSS-G, at 2x up to 6x, depending on your card.
- **Every common API.** DirectX 9, 11 and 12, Vulkan and OpenGL (experimental), old 32-bit games included, and PS3 and PS5 emulators.
- **HDR stays HDR.** HDR10 goes to DLSS-G as HDR10, and FP16 (scRGB) is turned into HDR10. No setting needed.
- **The best motion it can find.** When a game runs DLSS, HSF uses the game's own motion vectors and depth. In DirectX 11 games that a [Luma](https://github.com/Filoppi/Luma-Framework) mod adds DLSS to, it reads what Luma hands to DLSS. Every other game gets optical flow from a ReShade effect, which HSF combines with the game's depth and cleans up.
- **Its own menu.** A tab in ReShade for the multiplier, FPS cap, Reflex, motion source, HUD protection and three overlays.
- **HSF Monitor.** A pop-out window for a second monitor, full screen if you like: the game's numbers, your PC's load and temperatures, and HSF's controls.
- **Two more engines, EXPERIMENTAL.** XeMFG runs Intel's XeSS frame generation inside DLSS-G, on every route; Intel's files come with the zip. ANR is Apex Compute's neural frame generation; you bring its files. Switch between them while you play; see the [user guide](docs/user-guide.md).
- **Reflex 2 Frame Warp, BETA.** In DirectX 12 games HSF turns each picture, generated ones included, to your newest mouse or controller input right before it is shown. Bring your own `nvngx_latewarp.dll`; see the [user guide](docs/user-guide.md).

## What you need

- An NVIDIA RTX GPU and a current driver. RTX 50 cards get up to 6x. RTX 40 cards get 3x to 6x from HSF itself, and RTX 30 and 20 cards get DLSS-G and up to 6x (both EXPERIMENTAL). MFG-Unlocker still works in place of HSF's own unlock (installed separately; HSF never ships it). In DirectX 12 games it loads only when named `version.dll`.
- ReShade 6.8 with **full add-on support** (DirectX 9 needs 6.5 or newer).
- For games without DLSS: a flow source, iMMERSE LaunchPad or LumeniteFX Kernel (with its `include` folder). Download it yourself from its official page.
- A single-player game. **Never use HSF in games with online anti-cheat.**

## Install

### The easy way: RHI

HSF is in [RHI (ReShade HDR Installer)](https://github.com/RankFTW/RHI) by RankFTW. RHI installs, updates and removes HSF for you, along with ReShade and the flow source.

### By hand

Download the latest `HSF-<version>.zip` from [Releases](https://github.com/Capt-Hunter/HSF/releases). `<game>` is the folder that holds the game's exe.

1. Install ReShade with full add-on support into `<game>`.
2. Copy `hsf.addon64` (64-bit game) or `hsf.addon32` (32-bit game) into `<game>`.
3. Copy the `HSF_streamline` folder into `<game>`. 32-bit games need it too. It also holds Intel's files for XeMFG.
4. Copy the `reshade-shaders` folder into `<game>`. It adds `HSF.fx`.
5. Copy `HSF.ini` into `<game>`, replacing any old one.
6. Start the game, open ReShade and go to the **HSF** tab. Turn FRAME GEN on.

DirectX 12 games work from the first launch; a few ask for one restart while HSF sets up. Vulkan games need ReShade's Vulkan layer: a `dxgi.dll` copy of ReShade in the same folder keeps HSF out. The [user guide](docs/user-guide.md) covers each game type, the menu and the hotkeys.

Making an installer or mod manager? Read [Installing HSF from a tool](docs/installers.md).

## Something wrong?

Open the HSF tab: the WAITING or PROBLEM line says why. [Troubleshooting](docs/troubleshooting.md) lists the common messages and their fixes. For a bug report, use COPY LOG TO CLIPBOARD (DEBUG section) and send the log.

## Documentation

**Players:** [User guide](docs/user-guide.md) · [Troubleshooting](docs/troubleshooting.md) · [Settings (`HSF.ini`)](docs/settings.md)

**Installers and mod managers:** [Installing HSF from a tool](docs/installers.md)

**Developers:** [Architecture](docs/architecture.md) · [Source map](docs/source-map.md) · [Building and testing](docs/building-and-testing.md) · [Contributing](CONTRIBUTING.md)

<details>
<summary><b>How it works</b>: the route HSF picks for each game</summary>

<br>

HSF picks a route for each game. The menu shows which one is running.

| Game | Route | Where DLSS-G runs |
|---|---|---|
| DX12, ships Streamline 2.x | **In game**: HSF drives the game's own Streamline | the game's device and swap chain |
| DX12, no Streamline | **Bring-in**: HSF loads its own Streamline 2.14 into the game | the game's device and swap chain |
| DX11 (32 and 64-bit) | **Helper**: frames go to `hsf-dlssg-helper64.exe` over shared textures | a D3D12 swap chain on a child window |
| DX9 | **Bridge** to D3D11 (9Ex on the GPU, or CPU read-back), then the helper | as DX11 |
| Vulkan | **Bridge** to D3D11 over shared textures and semaphores, then the helper | a D3D12 swap chain on a click-through window over the game |

Full details are in [docs/architecture.md](docs/architecture.md).

</details>

<details>
<summary><b>Building from source</b></summary>

<br>

You need Visual Studio 18 with the C++ desktop workload, CMake 3.23 or newer, Ninja, and the Streamline SDK 2.14 in a `Streamline SDK` folder next to `HSF`.

```bash
cmd /c HSF\tools\build.cmd
```

This builds `HSF/build/x64` and `HSF/build/x86`. The [building and testing guide](docs/building-and-testing.md) covers the install scripts and the offline tests.

| Path | What it is |
|---|---|
| `HSF/src` | the add-on, the DLSS-G helper, the D3D12 routes and the DX9 and Vulkan bridges ([source map](docs/source-map.md)) |
| `HSF/shaders/HSF.fx` | the ReShade effect that reads the flow and depth |
| `HSF/tests` | offline tests, which need no game |
| `HSF/tools` | build, install, anti-cheat guard, and showcase scripts |
| `HSF/third_party` | ReShade, ImGui, MinHook, Vulkan and NVIDIA Optical Flow headers, and the licences of ported code ([notices](THIRD_PARTY_NOTICES.md)) |
| `docs/` | user guide, settings reference, architecture, troubleshooting |

</details>

## Licence

HSF is source-available under the [PolyForm Noncommercial License 1.0.0](LICENSE). Copyright Capt-Hunter. Third-party code and the tools HSF works with are listed in [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).

### Sharing HSF

Learn from it, change it, share it, all free. Just keep it free: no selling, no Patreon or paid early access. Videos and streams about HSF are welcome, ads included. Keep the credit, and if you change it, say so, so people know it is not the official build. Official builds come only from this repository's releases.

Pull requests and bug reports are welcome, see [CONTRIBUTING.md](CONTRIBUTING.md). Everyone who contributes is credited below.

## Credits

### Contributors

- [RankFTW](https://github.com/RankFTW): the bring-in route keeps a game's own DLSS, and uses its full-size vectors ([#1](https://github.com/Capt-Hunter/HSF/pull/1)); the KEYBINDS section ([#2](https://github.com/Capt-Hunter/HSF/pull/2)); the OVERLAY CORNER key ([#7](https://github.com/Capt-Hunter/HSF/pull/7)); OpenGL games, and depth that stays when a game changes its depth buffer ([#22](https://github.com/Capt-Hunter/HSF/pull/22)).
- [NostromoUS](https://github.com/NostromoUS): ReShade's menu at the right brightness in HDR DirectX 12 games ([#14](https://github.com/Capt-Hunter/HSF/pull/14)); XeMFG without the regular frame time spike and VRR flicker ([#17](https://github.com/Capt-Hunter/HSF/pull/17)); frame generation with every ReShade effect turned off ([#18](https://github.com/Capt-Hunter/HSF/pull/18)).
- [Bish-Mikh](https://github.com/Bish-Mikh): worked out how to run Apex Compute's ANR FG ([#5](https://github.com/Capt-Hunter/HSF/pull/5)), which HSF's ANR engine builds on.
- [kanoka519](https://github.com/kanoka519): DirectX 11 games where another tool wraps the graphics device ([#36](https://github.com/Capt-Hunter/HSF/pull/36)).
- [Theivedd](https://github.com/Theivedd): the fix for the Vulkan crash with RenoDX HDR mods ([#8](https://github.com/Capt-Hunter/HSF/pull/8)), and test fixes for newer NVIDIA drivers ([#10](https://github.com/Capt-Hunter/HSF/pull/10)).

### Thanks

- ShortFuse (Carlos Lopez) and [RenoDX](https://github.com/clshortfuse/renodx) (MIT): the DX9 bridge's GPU fences, and all of HSF's HDR handling (colour maths, the HDR display check, colour spaces), come from RenoDX.
- kibblerz and [DLSS5 ReShade AIO](https://github.com/kibblerz/DLSS5-Reshade-AIO) (Apache-2.0): the NVIDIA Optical Flow motion source is ported from it.
- BarbatosAWLS and [AeonSR](https://github.com/BarbatosAWLS/AeonSR) (MIT): the Vulkan route presents from a window of its own, as AeonSR does.
- Pumbo (Filoppi) and [Luma](https://github.com/Filoppi/Luma-Framework): HSF reads the motion and depth Luma mods hand to DLSS. No Luma code is used.
- JeanueOW and chasmlol, for Reflex2Warp and the projects it builds on (MIT): HSF's Reflex 2 warp is ported from it.
- ImDreamt and MFGAdaUnlock-RenoDx (MIT): XeMFG's hook, generator and 3x to 6x model set-up are ported from it, and so are the RTX 40 unlock and the card answers of the RTX 30 and 20 unlock.
- nefh and [MFGAmpereUnlock-RenoDx](https://github.com/nefh/MFGAmpereUnlock-RenoDx) (MIT): the rewriting of DLSS-G's GPU programs for RTX 30 and 20 is nefh's code.
- dashdogy and MFG-Unlocker (MIT): the 3x to 6x model set-up XeMFG uses started there, and so did the motion fix of the MFG unlock and several findings about RTX 30 and 20.
- RankFTW and [RHI](https://github.com/RankFTW/RHI), for bringing HSF to RHI's players.
- [ghostinthecamera](https://github.com/ghostinthecamera/GITC-Uplift), for all of the help along the way.
- A special thanks to [RankFTW](https://github.com/RankFTW), who helped a great deal: testing, finding bugs, the bring-in route fixes, and bringing HSF to RHI. HSF is much better for it.

HSF is not made by, or affiliated with, NVIDIA or the ReShade project. DLSS, Reflex and RTX are trademarks of NVIDIA.
