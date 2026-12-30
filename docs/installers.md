# Installing HSF from a tool

This page is for installers and mod managers that put HSF into games for their users, such as [RHI (ReShade HDR Installer)](https://github.com/RankFTW/RHI) by RankFTW. It lists what an HSF release contains, where each file goes, what HSF needs next to it, and how to update and remove it. Players who install by hand should read the [user guide](user-guide.md) instead.

## 1. Where releases come from

Official builds are the `HSF-<version>.zip` assets on this repository's [releases page](https://github.com/Capt-Hunter/HSF/releases). Download them from there. Do not rebuild, repack or rehost them as the official build.

The [licence](../LICENSE) allows a free tool to download and install HSF for its users. Keep `LICENSE.txt` and the `licenses` folder from the zip with the installed files, and do not charge for HSF or put it behind a paywall. The [README](../README.md#sharing-hsf) has the terms in plain words.

## 2. What the zip holds

The zip mirrors a game folder: its root is the folder HSF goes into.

| Path in the zip | What it is | Install it |
|---|---|---|
| `hsf.addon64` | the add-on for 64-bit games | 64-bit games only |
| `hsf.addon32` | the add-on for 32-bit games | 32-bit games only |
| `HSF_streamline\` | NVIDIA Streamline 2.14 (`sl.*.dll`, `nvngx_dlssg.dll`), Intel's `libxess_fg.dll` and `libxell.dll` (for XeMFG), `hsf-dlssg-helper64.exe` and `hsf-monitor.exe` (the pop-out stats window) | always, the whole folder, for 32-bit games too |
| `reshade-shaders\Shaders\HSF.fx` | the effect that hands HSF the flow and the depth buffer | always |
| `HSF.ini` | a clean settings file | always (see 5) |
| `LICENSE.txt`, `licenses\`, `README.txt` | licence texts and a short readme | keep them with the files |

Install exactly one add-on: `hsf.addon64` for a 64-bit exe, `hsf.addon32` for a 32-bit exe. ReShade loads only the one that matches its own bitness, so a copy of both does no harm, but it is untidy.

## 3. Where the files go

HSF finds everything relative to its own add-on file:

- `HSF_streamline` must sit **next to the add-on**.
- `HSF.ini` is read and written **next to the add-on**.
- `HSF.fx` must be in a folder that ReShade searches for effects (`EffectSearchPaths` in `ReShade.ini`). The usual place is `reshade-shaders\Shaders`.

The add-on goes where ReShade loads add-ons from: the folder of ReShade's DLL by default, or the `AddonPath` in `ReShade.ini`'s `[ADDON]` section. For a Vulkan game that uses ReShade's global Vulkan layer, that is the game's exe folder, the one that holds `ReShade.ini`.

## 4. What HSF needs

| Need | Notes |
|---|---|
| ReShade with full add-on support | Without add-on support (RHI's "No Addons" channel, for example) HSF does not load. ReShade 6.8 is what HSF is tested with. DirectX 9 needs 6.5 or newer. |
| An NVIDIA RTX GPU, RTX 20 or newer | RTX 50 runs DLSS-G as it is. HSF unlocks RTX 40, 30 and 20 by itself (see below). HSF crosses out what the card cannot do. |
| A flow source, for games that give HSF no DLSS data | iMMERSE LaunchPad (`MartysMods_LAUNCHPAD.fx`, its `MartysMods` folder and the `iMMERSE_bluenoise*.png` textures) or LumeniteFX Kernel (`lumenite_Kernel.fx` with its whole `include` folder). Install them from their official sources. HSF never ships them. Every DirectX 9, 11 and Vulkan game needs one, and so does a DirectX 12 game that does not run DLSS. |
| No online anti-cheat | Never install HSF into a game with online anti-cheat. |

HSF sets LaunchPad up for frame generation by itself (the LAUNCHPAD row's AUTO, the default), through ReShade, without changing Marty's file. An installer does not need to change LaunchPad's settings or the effect order.

### Games and APIs

| Game | What happens | Install notes |
|---|---|---|
| DirectX 12 | DLSS-G runs inside the game, on the game's own Streamline or on HSF's | HSF sets itself up during the first run and writes the route into `HSF.ini`; only a few games ask for one restart. An installer has nothing to do for this. If the game has its own DLSS Frame Generation, turn it on and the game's fps limit off; HSF still sets the multiplier. |
| DirectX 11, 32-bit or 64-bit | DLSS-G runs in `hsf-dlssg-helper64.exe`, over the game's window | Windowed or borderless. |
| DirectX 9, 32-bit or 64-bit | a bridge to Direct3D 11, then as DirectX 11 | ReShade as `d3d9.dll`. |
| Vulkan (tested in 64-bit games) | a bridge to Direct3D 11, then as DirectX 11 | ReShade's Vulkan layer. A DXGI copy of ReShade (`dxgi.dll`) in the same folder keeps the Vulkan layer out, and then HSF does not load. |
| OpenGL, 32-bit or 64-bit (EXPERIMENTAL) | a bridge to Direct3D 11, then as DirectX 11 | ReShade as `opengl32.dll`. Windowed or borderless. |

### HDR

HSF passes the game's HDR on to DLSS-G: HDR10 output (from RenoDX, for example) reaches the screen as HDR10. FP16 scRGB output is turned into HDR10 while Windows HDR is on, on DirectX 12 too. No setting is needed.

### Frame generation unlockers

HSF brings 3x to 6x to RTX 40 cards, and DLSS-G with up to 6x to RTX 30 and 20 cards, by itself (`MfgUnlock`). MFG-Unlocker by dashdogy can still be used in its place: HSF then leaves the job to it. HSF never ships it. Where it goes:

- **64-bit games**: next to the game's exe, as its own guide says. The helper finds it there by its product name, whatever the file is called.
- **32-bit games**: in `HSF_streamline\mods`, never next to the 32-bit exe. The helper loads every DLL in that folder.

### Reflex 2 (Frame Warp, BETA)

HSF's REFLEX 2 needs NVIDIA's `nvngx_latewarp.dll`. HSF never ships it: the player brings it, or an installer that chooses to offer it fetches it itself.

- **Which games**: DirectX 12 games with DLSS only. In every other game the button is crossed out and the file does nothing.
- **Where it goes**: put it in `HSF_streamline\`. On the next launch HSF copies it to the folder NVIDIA reads it from, once, and never over a copy that is already there. That folder is the folder of the game's Streamline (`sl.interposer.dll`) when it also holds the game's DLSS files; otherwise the folder of the game's `nvngx_dlss.dll`; otherwise the folder of the game's exe. `HSF.log` names it: "nvngx_latewarp.dll copied from HSF_streamline to where NGX looks for it".
- **One restart**: in games with their own Streamline, NVIDIA reads its folders only when the game starts, so the launch that makes the copy cannot use it yet. The REFLEX 2 button stays amber, and the next launch works. An installer that puts the file straight into that folder saves the player this restart.
- **Off by default**: leave `Reflex2=0` in `HSF.ini`. The player turns on REFLEX 2 BETA in the HSF menu.
- **What players see**: warp moves the whole picture to the newest input, so the picture slides and its edges can smear. In some games parts of the HUD move too.

### ANR (Apex Compute's frame generation, EXPERIMENTAL)

ANR is the third choice in the FG ENGINE row, next to DLSS-G and XeMFG. HSF never ships its files: the player brings them, or an installer that chooses to offer ANR fetches them itself.

- **Where to get it**: Apex Compute's [releases page](https://github.com/apex-compute/ANR/releases), the zip named `anr-<version>-optiscaler-addon.zip`. HSF 0.14 is tested with `anr-0.2.0-optiscaler-addon.zip`, and with the older `anr-fg-V.B20-full.zip`. HSF does not need OptiScaler: this zip is only the one that holds the file HSF uses. Download it from there for each player. The zip has no licence text for ANR itself, so do not repack or rehost it without asking Apex Compute.
- **Not the `standalone` zip**: ANR's page recommends `anr-<version>-standalone.zip`, but it has no `nvngx_dlssg.dll`. HSF finds nothing in it and the ANR box stays crossed out.
- **Where it goes**: a folder `HSF_anr` **next to `HSF.ini`**, for 32-bit games too. Unpack the whole zip into it as it is. HSF searches the folder for ANR's `nvngx_dlssg.dll` and uses it from there.
- **Never in `HSF_streamline`**: ANR's main file has the same name as NVIDIA's, `nvngx_dlssg.dll`. One would overwrite the other, and HSF needs both.
- **Do not run ANR's `install.cmd`**, and do not copy a `dxgi.dll` from any ANR zip next to the game's exe. They are for games with OptiScaler, which HSF does not need.
- **Keep ANR's folders together**: `nvngx_dlssg.dll` needs the folders beside it (`programs`, `kernels` and the others). HSF passes over a copy that has no `programs` folder next to it.
- **Which games**: every route HSF has, though ANR has not been played in an OpenGL game yet. In DirectX 11, DirectX 9, Vulkan and OpenGL games it can feel less direct than the other engines.
- **Which cards**: HSF with ANR has been played on an RTX 50 card only. When ANR does not start, DLSS-G makes the frames and `HSF.log` has a line that says why. ANR also writes its own `nr_fg-*.log` files next to its DLL.
- **Off by default**: leave `FgEngine=dlssg`. The player picks ANR in the menu. The ANR box is crossed out until the files are there, and HSF sees new files within seconds, without a restart.

The result looks like this:

```
<game>\
  hsf.addon64
  HSF.ini
  HSF_streamline\      NVIDIA's nvngx_dlssg.dll stays here
  HSF_anr\             anr-<version>-optiscaler-addon.zip, unpacked
    Apex Neural Rendering\dlssg\nvngx_dlssg.dll
```

## 5. Updates

- Leave the folder `HSF_anr` alone when you update HSF: no HSF release holds it, and it may be the player's own copy. To update ANR itself, close the game, delete `HSF_anr` and unpack the new zip into a new one, so files of two versions never mix.
- Replace every file from the zip at once. The add-on and `hsf-dlssg-helper64.exe` talk over a shared block with a version number, and a helper from another release refuses to run.
- Replace `HSF.ini` with the clean one from the zip. HSF sets itself up again on the first launch, and a few DirectX 12 games may ask for one restart.
- Install only while the game is closed: a running game locks the add-on file.

## 6. Uninstall

Delete these and nothing else:

- `hsf.addon64` or `hsf.addon32`
- `HSF.ini`
- `HSF_safe_try.ini` (HSF writes it when CRASH PROTECTION turns a hook step off)
- the `HSF_profiles` folder (D3D11 games: the camera matrix HSF found, for the next run)
- the `HSF_streamline` folder, with its logs and any `mods` folder in it
- `reshade-shaders\Shaders\HSF.fx`
- `nvngx_latewarp.dll`, only where HSF copied it for Reflex 2 (`HSF.log` names the folder) and only if the game did not ship its own
- the `HSF_anr` folder, if your tool put it there; otherwise ask the player, because it is their own copy of ANR
- HSF's logs next to `HSF.ini`: `HSF.log`, `HSF.previous.log`

HSF changes nothing else in the game folder. HSF Monitor keeps a few files of its own outside the game folder, shared by every game: see 8. It may have changed LaunchPad's settings in ReShade's preset (AUTO), and the LAUNCHPAD row's UNDO puts them back.

## 7. Telling players what is going on

The HSF tab in ReShade's menu shows the route, the motion source and, under WAITING or PROBLEM, the reason. COPY LOG TO CLIPBOARD (DEBUG section) collects HSF's log lines for a bug report. [troubleshooting.md](troubleshooting.md) lists the common messages and their fixes.

## 8. HSF Monitor

HSF Monitor is the pop-out stats window: `hsf-monitor.exe` in `HSF_streamline`. Players open it with OPEN HSF MONITOR in HSF's menu, or start the exe themselves. The [user guide](user-guide.md#61-hsf-monitor-the-pop-out-window) explains what it shows.

### Files

- Install it with the rest of `HSF_streamline`, for 32-bit games too. Do not rename it or move it: the menu starts it from `HSF_streamline` next to the add-on. When it is missing, the menu says HSF-MONITOR.EXE IS MISSING, and the game runs on as before.
- It is a 64-bit program and needs nothing beyond Windows itself: no runtime to install, no DLL next to it.
- It never opens the game's process. It reads HSF's numbers from shared memory and draws with the processor.

### One window for every game

Every game folder carries its own copy, but only one window runs at a time. The copy started first serves every game with HSF, and a second start only brings that window to the front. HSF Monitor and HSF from different releases work together, so a player can update one game and not the others.

An installer may add a Start menu or desktop shortcut to any installed copy of `hsf-monitor.exe`. It needs no arguments. This is optional: the menu button is enough.

### Updates

A running `hsf-monitor.exe` is locked, like the add-on in a running game. The window HSF opened with the game closes about five seconds after the game. A window the player started stays open until they close it. If the file is locked, ask the player to close HSF Monitor, then replace it.

### Files outside the game folder

HSF Monitor keeps the player's own data in places shared by every game:

| Path | What it is |
|---|---|
| `%LOCALAPPDATA%\HSF\monitor.ini` | the window's place, size, pin and full screen, and `RecordKey` |
| `%LOCALAPPDATA%\HSF\Sessions` | the player's recorded sessions |
| `Documents\HSF` | CSV files the player saved with SAVE CSV |

Leave these alone when HSF is removed from one game: the other games still use them. Remove `monitor.ini` only when HSF leaves the last game. Never delete `Sessions` or `Documents\HSF` without asking the player, because these are their recordings.

Whether HSF Monitor opens with a game is the `Monitor` key in that game's `HSF.ini`, so it goes with `HSF.ini`.
