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

> **Status:** preview (0.14). HSF runs in a wide range of games, from old 32-bit titles to path-traced ones, and in PS3 and PS5 emulators. If a game misbehaves, send the log: see [troubleshooting](docs/troubleshooting.md).

## New in 0.14

- **ANR, a third frame generation engine (EXPERIMENTAL).** Apex Compute's neural frame generation, 2x to 6x, next to DLSS-G and XeMFG. HSF does not ship it: get `anr-0.2.0-optiscaler-addon.zip` from [their page](https://github.com/apex-compute/ANR/releases) and unpack it into a folder `HSF_anr` next to `HSF.ini`. Do not take the `standalone` zip: HSF cannot use it. Do not run the installer in the zip.
- **Reflex 2, much better (BETA).** Your weapon and hands stay put when you look around, the HUD holds still in more games, turning no longer tilts the picture, and your mouse is tracked better. It works with all three engines.
- **Switch engines while you play.** DLSS-G, XeMFG and ANR change at once in the FG ENGINE row. The few games that do not allow it say so in the menu.
- **DirectX 12 games work from the first launch.** A few still ask for one restart.
- **PROTECT GAME HUD** is now in the main menu, and works with the game's own frame generation off.
- **Fixes** for crashes, black screens and broken geometry in several games, and smoother frames where HSF brings its own Streamline.

Full patch notes, and those of every older version, are on the [releases page](https://github.com/Capt-Hunter/HSF/releases).

## What you get

- **Frame generation in games without it.** 2x up to 6x, on every RTX card.
- **Every common API.** DirectX 9, 11 and 12, Vulkan and OpenGL (experimental), old 32-bit games included.
- **Three engines.** NVIDIA's DLSS-G, Intel's XeMFG (its files come with the zip) and Apex Compute's ANR (EXPERIMENTAL, you bring its files).
- **Reflex 2 Frame Warp (BETA).** In DirectX 12 games with DLSS, HSF turns each picture, generated ones included, to your newest mouse or controller input right before it is shown. Bring your own `nvngx_latewarp.dll`; see the [user guide](docs/user-guide.md#52-main-rows).
- **MFG unlock built in.** RTX 40, 30 and 20 cards get up to 6x with no other mod. It all happens in memory; nothing on disk is changed.
- **HDR stays HDR.** HDR10 and scRGB both work, with nothing to set.
- **The best motion it can find.** When a game runs DLSS, HSF uses the game's own motion vectors and depth. It also reads them from [Luma](https://github.com/Filoppi/Luma-Framework) mods in DirectX 11 games. Every other game gets optical flow, cleaned up with the game's depth.
- **Its own menu.** A tab in ReShade for the engine, multiplier, FPS cap, Reflex, motion source, HUD protection and overlays.
- **HSF Monitor.** A window for your second screen: FPS, a frame graph, your PC's load and temperatures, HSF's controls, and session recording.
- **Works with** [ReLimiter](https://github.com/RankFTW/ReLimiter), REFramework, RenoDX, V-Sync and G-Sync.

## How it works

HSF picks a route for each game by itself. The menu shows which one is running.

| Game | Route | Where frame generation runs |
|---|---|---|
| DX12, ships Streamline 2.x | **In game**: HSF drives the game's own Streamline | inside the game |
| DX12, no Streamline | **Bring-in**: HSF loads its own Streamline 2.14 | inside the game |
| DX11 | **Helper**: frames go to `hsf-dlssg-helper64.exe` | a window over the game |
| DX9, Vulkan, OpenGL | **Bridge** to DX11, then the helper | a window over the game |

Full details are in [docs/architecture.md](docs/architecture.md).

## What you need

- **An NVIDIA RTX card and a current driver.** RTX 50 gets up to 6x. HSF unlocks up to 6x on RTX 40, 30 and 20 by itself, though 5x and 6x can be too heavy for RTX 30 and 20.
- **ReShade 6.8 with full add-on support.** DirectX 9 needs 6.5 or newer.
- **For games without DLSS, a flow source**: iMMERSE LaunchPad or LumeniteFX Kernel (with its `include` folder). Download it yourself from its official page.
- **A single-player game. Never use HSF in games with online anti-cheat.**

## Install

**The easy way:** [RHI (ReShade HDR Installer)](https://github.com/RankFTW/RHI) by RankFTW installs and updates HSF, ReShade and the flow source for you.

**By hand:** download `HSF-<version>.zip` from [Releases](https://github.com/Capt-Hunter/HSF/releases). `<game>` is the folder that holds the game's exe.

1. Install ReShade with full add-on support into `<game>`.
2. Copy `hsf.addon64` (64-bit game) or `hsf.addon32` (32-bit game) into `<game>`.
3. Copy `HSF_streamline`, `reshade-shaders` and `HSF.ini` into `<game>` too, also for 32-bit games. If Windows asks, merge the folders and replace the files.
4. Start the game, open ReShade, go to the **HSF** tab and turn FRAME GEN on.

Vulkan games need ReShade's Vulkan layer: a `dxgi.dll` copy of ReShade in the same folder keeps HSF out. The [user guide](docs/user-guide.md) covers each game type, flow sources, the menu and the hotkeys.

## Something wrong?

The WAITING or PROBLEM line in the HSF tab says why. [Troubleshooting](docs/troubleshooting.md) has the fixes. To report a bug, press COPY LOG TO CLIPBOARD (DEBUG section) and send the log.

## Documentation

- **Players:** [User guide](docs/user-guide.md) · [Troubleshooting](docs/troubleshooting.md) · [Settings](docs/settings.md)
- **Installers and mod managers:** [Installing HSF from a tool](docs/installers.md)
- **Developers:** [Architecture](docs/architecture.md) · [Source map](docs/source-map.md) · [Building and testing](docs/building-and-testing.md) · [Contributing](CONTRIBUTING.md)

## Credits

### Contributors

- [RankFTW](https://github.com/RankFTW): OpenGL games, the KEYBINDS section and OVERLAY CORNER key, and DirectX 12 bring-in fixes ([#1](https://github.com/Capt-Hunter/HSF/pull/1), [#2](https://github.com/Capt-Hunter/HSF/pull/2), [#7](https://github.com/Capt-Hunter/HSF/pull/7), [#22](https://github.com/Capt-Hunter/HSF/pull/22)). A special thanks for all the testing, and for bringing HSF to RHI.
- [NostromoUS](https://github.com/NostromoUS): HDR menu brightness, smoother XeMFG, and frame generation with every effect off ([#14](https://github.com/Capt-Hunter/HSF/pull/14), [#17](https://github.com/Capt-Hunter/HSF/pull/17), [#18](https://github.com/Capt-Hunter/HSF/pull/18)).
- [Bish-Mikh](https://github.com/Bish-Mikh): worked out how to run ANR FG, which HSF's ANR engine builds on ([#5](https://github.com/Capt-Hunter/HSF/pull/5)).
- [kanoka519](https://github.com/kanoka519): DirectX 11 games where another tool wraps the graphics device ([#36](https://github.com/Capt-Hunter/HSF/pull/36)).
- [Theivedd](https://github.com/Theivedd): the Vulkan crash with RenoDX HDR mods, and test fixes ([#8](https://github.com/Capt-Hunter/HSF/pull/8), [#10](https://github.com/Capt-Hunter/HSF/pull/10)).

### Built on

- ShortFuse and [RenoDX](https://github.com/clshortfuse/renodx): HDR handling and the DX9 bridge's GPU fences.
- JeanueOW and chasmlol, Reflex2Warp: the Reflex 2 warp.
- ImDreamt, MFGAdaUnlock-RenoDx: XeMFG and the RTX 40 unlock.
- nefh, [MFGAmpereUnlock-RenoDx](https://github.com/nefh/MFGAmpereUnlock-RenoDx): the RTX 30 and 20 unlock.
- dashdogy, MFG-Unlocker: XeMFG's 3x to 6x and tensor cores, and parts of the unlocks.
- kibblerz, [DLSS5 ReShade AIO](https://github.com/kibblerz/DLSS5-Reshade-AIO): the NVIDIA Optical Flow source.
- BarbatosAWLS, [AeonSR](https://github.com/BarbatosAWLS/AeonSR): the idea behind the Vulkan window.
- Pumbo (Filoppi), [Luma](https://github.com/Filoppi/Luma-Framework): motion and depth in DirectX 11 games with a Luma mod.

Thanks also to [ghostinthecamera](https://github.com/ghostinthecamera/GITC-Uplift) for all the help along the way, and to Chomp for the first RTX 30 tests. Licences and details are in [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).

## Licence

[PolyForm Noncommercial License 1.0.0](LICENSE). Copyright Capt-Hunter.

### Sharing HSF

Learn from it, change it, share it, all free. Just keep it free: no selling, no Patreon or paid early access. Videos and streams about HSF are welcome, ads included. Keep the credit, and if you change it, say so. Official builds come only from this repository's releases.

HSF is not made by, or affiliated with, NVIDIA or the ReShade project. DLSS, Reflex and RTX are trademarks of NVIDIA.
