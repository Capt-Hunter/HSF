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

> **Preview, 0.14.** Something wrong? See [troubleshooting](docs/troubleshooting.md).

## New in 0.14

- **ANR, a third engine (EXPERIMENTAL).** Apex Compute's neural frame generation, 2x to 6x. You bring its files: see [how to add it](docs/user-guide.md#52-main-rows).
- **Reflex 2, much better (BETA).** Your weapon and hands stay put when you look around, the HUD holds still in more games, and your mouse is tracked better. You bring `nvngx_latewarp.dll`.
- **Switch engines while you play.** DLSS-G, XeMFG and ANR, with no restart in most games.
- **DirectX 12 games work from the first launch.** A few still ask for one restart.

Fixes and older versions are on the [releases page](https://github.com/Capt-Hunter/HSF/releases).

## What you get

- **Frame generation in games without it**, 2x to 6x, in SDR and HDR.
- **DirectX 9, 11, 12, Vulkan and OpenGL (experimental)**, old 32-bit games and PS3 and PS5 emulators included.
- **Three engines**: NVIDIA DLSS-G, Intel XeMFG (EXPERIMENTAL) and ANR (EXPERIMENTAL).
- **Reflex 2 Frame Warp (BETA)** in DirectX 12 games with DLSS.
- **The best motion it can find**: the game's own DLSS data when there is any, optical flow when there is not.
- **A menu in ReShade, overlays, and HSF Monitor**, a window for your second screen.

## What you need

- **An NVIDIA RTX card and a current driver.** RTX 50 gets up to 6x. HSF unlocks up to 6x on RTX 40, 30 and 20 by itself (EXPERIMENTAL).
- **ReShade 6.8 with full add-on support.**
- **For games without DLSS, a flow source**: iMMERSE LaunchPad or LumeniteFX Kernel, from its official page.
- **A single-player game. Never use HSF in games with online anti-cheat.**

## Install

**The easy way:** [RHI (ReShade HDR Installer)](https://github.com/RankFTW/RHI) by RankFTW installs and updates HSF, ReShade and the flow source for you.

**By hand:** download `HSF-<version>.zip` from [Releases](https://github.com/Capt-Hunter/HSF/releases). `<game>` is the folder that holds the game's exe.

1. Install ReShade with full add-on support into `<game>`.
2. Copy `hsf.addon64` (64-bit game) or `hsf.addon32` (32-bit game) into `<game>`.
3. Copy `HSF_streamline`, `reshade-shaders` and `HSF.ini` into `<game>` too, also for 32-bit games. If Windows asks, merge the folders and replace the files.
4. Start the game, open ReShade, go to the **HSF** tab and turn FRAME GEN on.

Vulkan games and flow sources need a little more: see the [user guide](docs/user-guide.md#4-install).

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
