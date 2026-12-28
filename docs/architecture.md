# HSF architecture

This page explains how HSF works inside a game: the routes, how a frame travels to DLSS-G, where motion and depth come from, and how Reflex, the HUD and overlays are handled. File names point into `HSF/src/`. [source-map.md](source-map.md) lists every file.

## 1. The big picture

HSF is one ReShade add-on, `hsf.addon64` or `hsf.addon32`, built from `hsf_addon.cpp` and its modules. It does three things in every game:

1. **Find the inputs.** These are the finished frame, motion for that frame (the game's DLSS data or optical flow), and depth.
2. **Clean them up.** The compose pass sharpens and steadies the flow with depth. Frame checks find scene cuts and still pictures. The HUD and overlays are kept out.
3. **Hand them to DLSS-G** through NVIDIA Streamline 2.14, with Reflex markers and frame tokens on the game's own frame.

DLSS-G only runs on Direct3D 12, only on a real window's swap chain, and only in 64-bit code (Streamline has no 32-bit build). These three limits set the routes.

```
              ┌──────────── D3D12 game ────────────┐      ┌──── D3D11 / DX9 game, 32- or 64-bit ────┐
              │ ships Streamline?                  │      │                                          │
              │   yes → IN-GAME route (sl_game)    │      │ DX9 → DX9 bridge (dx9_bridge) → D3D11    │
              │   no  → BRING-IN route (sl_bring)  │      │ D3D11 frame + flow + depth               │
              │         + NGX input (ngx_input)    │      │   → shared slots (dlssg_slots)           │
              │ DLSS-G inside the game process     │      │   → hsf-dlssg-helper64.exe (64-bit)      │
              └────────────────────────────────────┘      │     own D3D12 device, child window,      │
                                                          │     compose + checks + DLSS-G (dlssg_core)│
                                                          └──────────────────────────────────────────┘
```

## 2. Choosing the route

- **D3D12 with Streamline 2.x** (`sl.interposer.dll` loaded): the in-game route, `InGameDlssg=1`.
- **D3D12 without Streamline**: the bring-in route, `SlBringIn=2`.
- **D3D12 with Streamline 1.x** (no `slGetFeatureFunction` export): HSF installs no hooks, sends nothing, and the menu says the game's Streamline is too old.
- **D3D11**: the helper route.
- **DX9**: the DX9 bridge, then the helper route.
- **Vulkan**: the Vulkan bridge, then the helper route.
- **OpenGL** (EXPERIMENTAL): the OpenGL bridge, then the helper route.

**From the second launch on**, `HSF.ini` names the D3D12 route and it starts in `DllMain`.

**On the first launch**, with neither key set, HSF picks the route while the game starts, and no restart is needed (`ArmFirstLaunch` in `hsf_addon.cpp`, with the first D3D12 device):

- No Streamline of the game's in the process: HSF catches swap chain creation, and starts its own Streamline only when the game asks for a swap chain on a D3D12 queue (`StartOptions::decide` in `sl_bring.h`). Streamline gets the device and the swap chain at the same point as on a later launch. A D3D11 game that only tries a D3D12 device never gets Streamline.
- The game's Streamline is loaded: HSF first only watches (and keeps DLSS-G's plugin loaded), then drives it after 30 D3D12 frames, once the game has started it (`StartDriveNow`).
- `KeepFirstLaunchRoute` writes the key after 300 frames, the same keys as before.

The older way stays as the fallback: `PickD3d12Route` writes the right key and asks for one restart. It is used when ReLimiter or RenoDX DLSS sits next to HSF, and is not switched off in ReShade, in a game without Streamline (both decide how to work with Streamline as they load), when the game's Streamline is loaded but never started, and after a first launch that ended within 30 s (`F1_first_launch` in the safe try, FIRST LAUNCH in CRASH PROTECTION).

A key set to 0 by hand is respected. A route is picked only once D3D12 has shown more frames than D3D11 (at least 300), so a launcher or a D3D11 game that makes a D3D12 device on the side is left alone. `LeaveAutoD3d12Route` takes out an HSF-written route when a run is mostly D3D11 (FF7R runs either way). A game Streamline that is loaded but never started gets HSF's own Streamline instead (bring-in).

## 3. The D3D12 routes

### 3.1 In-game route (`sl_game.cpp`, `sl_game.h`)

This route is for games that ship Streamline 2.x, usually because they have DLSS-G of their own.

- **Hooks.** HSF hooks the game's `sl.interposer.dll` exports with its own patcher (`hook_patch.cpp`). It writes a 5-byte jump at the start of each function to a relay page near the module, and uses a trampoline that holds the moved prologue. A function start on HSF's short list is moved as is; for others a full instruction decoder works out the length (HOOK DECODER). A function that already starts with another tool's jump is chained behind it, not skipped. If a prologue still looks unexpected, HSF installs no hook there and only writes a log line. The patcher has its own lock and calls nothing while holding it. Game memory is read under structured exception handling, so a bad read never takes the game down.
- **Plugin hook and load watch.** DLSS-G's settings call is taken where Streamline asks DLSS-G's plugin for it (PLUGIN HOOK), so DLSS-G's own code stays unpatched for MFG-Unlocker. Windows' DLL load notification tells HSF the moment a Streamline file loads (LOAD WATCH), before the game's first call.
- **Two copies.** A game can load two `sl.interposer.dll` copies (a mod's stray one and its own). The route check asks every copy whether it was started (`AnyCopyStarted`), and HSF moves its hooks to the copy that gets frames.
- **Drive.** With `InGameDlssg=1`, HSF turns DLSS-G on through the game's own Streamline, whatever the game's FG setting says. It sets the multiplier and tags motion and depth in this order: what the game tags for its Streamline, then the game's DLSS read through NGX (`ngx_input`, NGX MOTION), then HSF's own flow and depth (`slgame::TagOptical`, also with `MotionFrom=optical`). Flow is always labelled as flow. The timings that decide between them are in `motion_timing.h`. Unreal's Streamline plugin tags depth and motion for DLSS-G itself and runs DLSS outside Streamline, so no evaluate reaches HSF: the game's own motion tags then count as its DLSS data, and give HSF the frame token and viewport to tag with.
- **Feeding at the right time.** ReShade shows HSF only the pictures that reach the screen, generated ones included, so feeding from there comes after DLSS-G has started on that frame: the data had to go in as the next frame's and was often one frame old. With the game's DLSS data read through NGX, HSF now hands it over inside the game's own marker for the start of a present (`slPCLSetMarker`, `slgame::SetPresentHook`, `OnGamePresent`): the marker names the frame, its DLSS call is already in, and no copy or command list is needed. FEED TIMING (`T3_feed_at_present`) in the safe try goes back to the older way, which is also used for flow, for depth that needs a resize, and while SHOW draws a view. Every 5 s `HSF.log` has a `feed:` line: how many real frames had their own data, an older frame's or none (`feed_watch.h`).
- **Camera.** With `DlssgRebuildCamera=1`, HSF rebuilds `clipToPrevClip` and `prevClipToClip` from the camera. With `DlssgCutCheck`, a camera jump that came with no reset from the game gets one.
- **Readouts.** ReShade presents DLSS-G's generated frames too on this route. So the menu counts a real frame only when the game's own frame token moves forward (`slgame::GameFrames`).
- **Reflex.** The game runs its own Reflex. Some games send `slReflexSetOptions` only once, at start (AC Shadows does). So HSF keeps the game's options and sends them again with its cap and boost whenever those change. The cap goes as 1000000/cap, because Reflex's limit already counts shown frames.
- **Focus guard.** Generation is held off while another process's window is in front, and for a moment after the game's window comes back (`slgame::SetFocusHold`). Crimson Desert drops its device on focus return with FG on.
- **Reflex 2.** With `Reflex2=1`, every picture is warped once by NVIDIA's Frame Warp (`nvngx_latewarp.dll`, NGX feature 15, made on the game's own NGX context) in the back buffer, at ReShade's `present` event, so before effects and overlays (`src/reflex2`). The camera, depth and HUD-less picture are the game's own tags and constants (`slgame::SetGameWatch`), matched by frame token to the Reflex marker of the picture being presented. A generated picture gets a camera between the game's two, and moves ahead by one picture's time at most (16.7 ms). The camera matrix is rewritten every 0.5 ms until the GPU reads it. With frame generation switched on, the warp waits until it runs, 10 s at most, so that both start together. RTSS sends Reflex markers of its own, with "RTSS" in the upper half of the frame number: those are ignored. The mouse is read by a second copy of the helper (`--mouse`), because raw input registered inside the game would take the mouse from the game. A camera turned by a controller counts only while a stick is in use: XInput is asked inside the game (Xbox pads, Steam Input, virtual Xbox pads), and that second copy reads the sticks of pads outside XInput (PlayStation, Switch Pro, plain HID gamepads). The HUD stays still where a HUD-less picture is known. A game that hands over none (most do only while their own frame generation is on) is watched with ReShade's command list events (`src/reflex2/hud_capture.cpp`): the picture is copied right before the HUD is drawn over it, or before a HUD drawn on a transparent layer of its own is merged with it. Where nothing is found, two frames of what the game does go to `HSF.log` once a run. NGX finds the DLL only in the folders the game's Streamline named as it started; when it is missing there but the player put it in `HSF_streamline`, HSF copies it over (`reflex2::bring_dll`), never replacing a copy that is there.
- **Settle.** Once DLSS-G is turned on, no gap in the motion turns it off again for 1 s (`ON_SETTLE_MS`).

### 3.2 Bring-in route (`sl_bring.cpp`, `sl_bring.h`)

This route is for D3D12 games without Streamline.

1. In `DllMain`, HSF loads Streamline from `HSF_streamline` (or the add-on's folder). With `SlEarlyLoad=1` it loads only `sl.interposer.dll` at first, so other add-ons find it as they start.
2. With the first D3D12 device, HSF calls `slInit`, sets the device, and starts catching swap-chain creation on the DXGI factory's method table.
3. When the game makes its swap chain, HSF makes it through a Streamline factory instead, below ReShade. ReShade's effects then run once per real frame, before DLSS-G takes the frame.
4. Each frame, HSF sends the Reflex markers and frame tokens a Streamline game would send, then the motion and depth (`slbring::Frame`).
5. The motion is the game's DLSS data from `ngx_input`, when there is any and `MotionFrom` allows it. Otherwise it is the flow source plus depth, run through the compose pass on the game's device.
6. `debug_view.cpp` can replace the picture with exactly what DLSS-G was tagged with (the DEPTH and MOTION views).
7. When the game exits, HSF shuts its Streamline down while the game's threads still run (`slbring::ShutdownForExit`), so the game does not crash on quit.

**FP16 (scRGB) games** (`fp16_swap.cpp`). DLSS-G takes no FP16 frames and presents on the game's own swap chain. So HSF makes that swap chain through Streamline as R10G10B10A2, and hands the game FP16 textures of its own in place of Streamline's back buffers. The game keeps drawing scRGB. At each Present, before Streamline takes the frame, HSF converts it into Streamline's back buffer (`hdr_out`: HDR10 when the display is in HDR mode, sRGB otherwise). The game still reads FP16 and scRGB back.

**The game's own DLSS.** Streamline starts NGX before the game does, with only its plugin folders to look in. A game that runs DLSS through NGX itself (Unreal's DLSS plugin) would then find no DLSS and hide it. HSF gives Streamline the folder of the game's `nvngx_dlss.dll` as a second plugin folder: the copy the game has loaded, else the newest one under the game folder. The answer is saved in `HSF.ini` as `SlNgxPath`, so the search runs once per game (again only when the exe changes).

**Full-size vectors.** When the game's DLSS gives full-resolution vectors with render-size depth (Unreal), the depth fit pass (`depth_fit.cpp`) brings the depth up to the vectors' size on the game's device every frame, so DLSS-G gets both at one size.

**RenoDX HDR mods.** ReShade wraps the D3D12 device, and DLSS-G makes calls of its own on the device it is given. With a RenoDX HDR mod loaded, those calls on ReShade's device showed stale, jumbled frames and removed ReShade's overlay. HSF puts thunks on the method table of ReShade's device: a call made from DLSS-G's code (found by return address, including the driver's NGX copies and NVAPI) goes to the native device, and every other caller still goes through ReShade. It is on only with a RenoDX HDR mod (`SlRouteDlssg=-1`); the RenoDX DLSS mods (`renodx-dlss*`) do not count.

**DXGI guard (`dxgi_guard.cpp`).** ReShade 6.8.0's DXGI factory wraps any adapter `EnumAdapterByLuid` returns, even for interfaces it does not know. D3D11 asks for such internal interfaces when RTSS makes a D3D11 device, and the game crashed. HSF patches that one slot of ReShade's factory method table: interfaces ReShade knows still go through it, others go to the real adapter. The slot is put back when HSF unloads, so ReShade can reload its add-ons.

Start-up switches for games that crash while Streamline starts: `SlFactoryProxy`, `SlManualHooking` and `SlLog` (see settings.md).

### 3.3 NGX input (`ngx_input.cpp`, `ngx_input.h`)

A game that calls DLSS through NGX, without Streamline, hands the driver's `_nvngx.dll` its motion, depth, jitter and reset every frame. HSF hooks that evaluate call, always calls through (so the game's own DLSS still runs), and copies the motion and depth on the game's command list just after it. These copies are what the bring-in route uses as "DLSS" motion, and the in-game route's second choice. It was proven in Jusant.

Depth in D24 or D16 cannot be copied into R32_FLOAT (it is not in the same copy family). A small shader reads it as UNORM and writes R32_FLOAT instead, so these games get their real depth and not flow. `ngx_call.h` holds the one reading of a DLSS call (the part in use, scale, jitter, flags, reset) that the D3D12, D3D11 and Vulkan hooks share.

### 3.4 XeMFG, the second engine (`xmx.cpp`, `xmx_model.cpp`, `lzma_dec.cpp`)

EXPERIMENTAL, picked with `FgEngine=xemfg` or live in the menu. Intel's XeSS frame generation makes the generated frames inside DLSS-G's own evaluate call, so DLSS-G still presents, paces and runs Reflex, and every route that feeds DLSS-G (in game, bring-in, and the helper for D3D11, DX9, 32-bit and Vulkan games) gets the engine through one hook. The hook goes in only after a preflight: `libxess_fg.dll` 1.3.1.78 and `libxell.dll` must be in `HSF_streamline` (or next to `HSF.ini`), of that exact build. Anything else means no hook and plain DLSS-G, with the reason in the menu and the log. The hook is on NVIDIA's NGX (`_nvngx.dll`), one step before `nvngx_dlssg.dll`, so NVIDIA's generator is left as it is and the engine can change at any real frame, on every route. When NVIDIA's generator takes over it is told to forget its history (`DLSSG.Reset`), and XeMFG starts again from two new real frames. If XeFG cannot work in a game, DLSS-G makes the frames. Only where NGX cannot be hooked does the hook go into `nvngx_dlssg.dll`, as it did up to 0.13: that ends NVIDIA's own generation until the game restarts, and a frame XeFG cannot make then repeats the real one, so the picture never goes black.

With XeMFG enabled, HSF subscribes to DLL loads before its first snapshot. A background worker identifies generator copies, including the NVIDIA App override. The frame loop accepts confirmed copies. While the set of loaded DLLs stays unchanged, there are no additional snapshots. If Windows declines load notifications, HSF polls in the background.

Intel's own model makes 2x. `xmx_model.cpp` sets up the multi-frame model (3x to 6x) inside `libxess_fg.dll` before XeFG's first context, at fixed addresses that are checked byte for byte first. It needs 54 shader programs. HSF makes 46 of them while the game runs: it asks Intel's own decoder for the program each one differs from, applies a short list of changes in memory (`xmx_programs.inc`) and checks the result by SHA-256. The other eight are HSF's own (`shaders/xemfg.hlsl`, compiled into `xmx_shaders.inc` by `tools/build_xmx_shaders.py`). Intel's DLL on disk is never changed, and none of Intel's programs, changed or not, is in HSF's files. If that fails, or with `XemfgOwnPrograms=0`, HSF reads the programs, without loading any code, from the player's own MFGAdaUnlock RenoDX add-on or MFG-Unlocker 1.7.1 or newer (which packs them with LZMA, hence `lzma_dec.cpp`). A model another mod already set up is used as it is.

**On the tensor cores** (`xmx_tensor.cpp`). Most of the GPU time of XeFG's network can run on an RTX card's tensor cores with the same output, value for value. HSF calls XeFG's Init and Execute itself, and for the length of each call it gives XeFG's device or command list a copy of its function table. During Init, a pipeline is recognised by the SHA-256 of its program. During Execute, a Dispatch of a known pipeline becomes `NvAPI_D3D12_LaunchCubinShader` in the same command list, on the descriptors XeFG bound for it. The kernels are in `shaders/xemfg_tensor`, compiled for RTX 20, 30, 40 and 50. Three known flow programs stay shaders, because they are faster that way.

Anything unexpected keeps XeFG's own Dispatch: another card, an old driver, a refused call, a fault inside the driver (caught), or a device or list that belongs to a tool other than ReShade. A crash of the game never turns them off: they are no step of crash protection, so only the player does, with XEMFG RUNS ON. The log's 5-second line says how many network steps ran on them.

The menu's XEMFG RUNS ON (`XemfgTensor`) picks TENSOR (the default) or SHADERS and applies at the next real frame, also in the helper (link version 18). HSF never switches by itself. On TENSOR it runs a short test (`xmx_tensor_choice.h`): every other real frame runs on shaders, and the medians of XeFG's GPU times are compared. Then every frame is on the tensor cores again, and when shaders took at least 3% less time the menu says SHADERS MIGHT BE FASTER ON YOUR CARD. The test takes about 160 real frames at 3x and above, and starts over when the picture's size or the multiplier changes. Nothing is saved: each launch measures again.

While XeMFG runs, HSF asks DLSS-G only for as many frames as the model makes (`FramesToAsk` in `xmx.h`). With Intel's own 2x model that is one, whatever the menu says, so no frame is repeated and the FPS cap counts right. The log's 5-second line also gives XeFG's GPU time for each generated frame.

**ANR, the third engine** (`anr.cpp`, EXPERIMENTAL, `FgEngine=anr`). Apex Compute's `nvngx_dlssg.dll` takes the same calls as NVIDIA's, so the hook on NGX hands it DLSS-G's own ones, with DLSS-G's parameters. HSF never ships it: the player puts it in `HSF_anr`. It works on a Vulkan device of its own, and its picture is there only after the command list it was asked on has been submitted. DLSS-G copies the picture on a later list; HSF must not read it on the same one. Set-up runs on a background thread (half a second to several), with two blank frames so that its last programs are not built during play. DLSS-G makes the frames until then, after a new size or format, and when ANR fails.

Ported from MFGAdaUnlock-RenoDx by ImDreamt (MIT), whose model set-up came from dashdogy's MFG-Unlocker (MIT). HSF uses its own hook patcher (`hook_patch.cpp`) in place of Detours.

### 3.4b The built-in MFG unlock (RTX 40, 30 and 20)

EXPERIMENTAL (`MfgUnlock=1`). NVIDIA's generator file gives more than 2x only to an RTX 50. `mfg_unlock.cpp` changes the copy in memory, never the file on disk, whose signature NGX checks as it loads:

- **The checks.** Each compare of the card's architecture number with the RTX 50's (0x1b0) becomes a compare with the RTX 40's (0x190). Only known sets of compares are used: two in 310.6 and newer, three in 310.5, four in 310.3.
- **The motion program.** The RTX 40 version of one GPU program mixes the two real frames with a fixed 0.5, so every generated frame above 2x would be the same halfway picture. HSF rewrites its text to use each frame's own time and drops the ready-made versions behind it, so the driver compiles the new text. A file whose program HSF does not know stays at 2x, unless XeMFG makes the frames.

NGX asks the file what the card can do right after loading it, so the work is done from Windows' DLL load notification, before any of the file's code runs. It runs in the game and in the helper. Nothing happens on an RTX 50.

**RTX 30 and 20.** DLSS-G has no code for these cards, and Streamline, NGX and DLSS-G turn them down. On top of the two changes above:

- **The programs.** Every GPU program in the file is rewritten from its RTX 40 text: for shader model 8.6 on an RTX 30, and for 7.5 on an RTX 20, where instructions the card lacks are written with ones it has. The driver compiles them. The rewriting is nefh's, in `third_party/mfgampereunlock`. The motion program is rewritten first, since it is recognised by NVIDIA's own text.
- **The networks.** DLSS-G picks its networks by card: text for the driver, or machine code for an RTX 40. HSF makes it always pick the text.
- **The answers.** `NvAPI_GPU_GetArchInfo` says RTX 40 when the caller is one of Streamline's files, NGX's core, DLSS-G or the NVIDIA App's copies of them. The game and everyone else get the truth. The lowest card the file asks for is lowered too, and when NGX fails Streamline's question about frame generation while a DLSS-G file is there, HSF answers yes.
- **A file HSF cannot rewrite** is made to ask for a card that does not exist, so frame generation is turned down instead of running code the card cannot run. The driver's own old copy ends this way, which is harmless: NGX takes the newer one.
- **The order.** Streamline asks once, as it starts. When it was in the process before HSF, HSF adds itself to `[ADDON] LoadFromDllMain` in `ReShade.ini`, and the menu asks for one restart.
- **Crash protection.** `U1_older_cards` in `safe_try.h`, in the game's process only.

`PretendRtx40` tests this on an RTX 50. DLSS-G then runs NVIDIA's RTX 40 code, in the version the driver compiles, because an RTX 50 cannot run the ready-made one. `30` and `20` make the card say RTX 30 or RTX 20 and run the whole path for it, with the programs as code for that card, which an RTX 50 runs too. `31` and `21` unlock nothing, to see NVIDIA's refusal. Speed on the real cards is not shown by this.

Ported from MFGAdaUnlock-RenoDx by ImDreamt (MIT). The motion fix is dashdogy's (RTX40MFG-Unlock, MIT). The program rewriting for RTX 30 and 20 is nefh's (MFGAmpereUnlock-RenoDx, MIT).

### 3.5 Alongside ReLimiter

ReLimiter hooks NVIDIA's NGX only as it starts, which on the bring-in route is before Streamline has loaded it, so HSF loads `_nvngx.dll` early when ReLimiter is next to the add-on (`SlPreloadNgx`). On the helper route DLSS-G runs in the helper, where ReLimiter cannot see the multiplier, so the game side states it each frame through NvAPI's `NvAPI_D3D_SetReflexSync` on the game's device (`dlssg_remote.cpp`): the driver refuses the call, and only ReLimiter's hook reads it. ReLimiter copies a swap chain's method table to control VSync; the FP16 path (`fp16_swap.cpp`) therefore hooks Streamline's class table too, and matches such copies to it by the class locator at index -1. On the bring-in route ReLimiter itself also needs two fixes (its proxy check and DLSS-G's worker Presents under Streamline); they are in its own code, not HSF's.

## 4. The D3D11 and DX9 routes

### 4.1 The helper (`dlssg_remote.cpp`, `dlssg_helper.cpp`, `dlssg_link.h`, `dlssg_core.*`)

DLSS-G needs Direct3D 12 and 64-bit code. So for D3D11 games (and DX9 games after the bridge), DLSS-G runs in `hsf-dlssg-helper64.exe`, a 64-bit process the add-on starts from `HSF_streamline`.

64-bit D3D11 games use the helper too: RTSS's overlay ended the game when DLSS-G ran in the same process as ReShade. DLSS-G is HSF's only generator; HSF's early in-house presenter and the in-process DLSS-G path were removed after the `pre-cleanup` tag.

**The hand-off, per game frame M** (game thread, the game's D3D11 device):
1. Check slot `M % RING` on the CPU against the `consumed` fence. The game thread never waits on the GPU.
2. Copy the frame, motion and depth into the slot's shared textures (`dlssg_slots.h`).
3. Signal `ready` = M.

**Helper threads:**
- **Presenter thread** (`dlssg_core` `Run`): waits until `ready` reaches a new frame. It copies the frame into its swap chain's buffer and the inputs into DLSS-G's. It runs the compose pass and frame checks on its own D3D12 device, tags, sets constants, and presents. DLSS-G adds and paces its frames. Then it signals `consumed` = M.
- **Reflex thread**: acts on the add-on's messages: a token per game frame, Reflex's sleep (while the game thread waits for the answer) and the frame's markers.
- **Window thread**: owns a **disabled child window** over the game window's client area, which follows its size. Being disabled, it lets mouse and keyboard go to the game. DLSS-G's swap chain sits on this window, so what you see is HSF's window over the game's.
- **Main thread**: waits for the add-on's stop flag or for the game process to end. A job object makes the helper die with the game.

**Life of the helper.** It starts when FRAME GEN is on and there is motion (a flow texture, Luma's data, or NVOF), and stops after 3 s without motion. FRAME GEN OFF leaves it idle (no copies, no Reflex, its window hidden) so ON is instant; the menu's CLOSE HELPER stops it. On some cards a helper that runs without generating passes frames far below the game's own rate, which is why it does not linger. The **GPU guard** turns DLSS-G off and closes the helper when Streamline's GPU fence waits keep running over 500 ms, before the driver resets.

**Keeping ReShade out of the helper.** A packaged (Game Pass) process searches its package folder for DLLs before System32, so a ReShade `dxgi.dll` there loaded into the helper and ran every effect and add-on twice. The helper loads `dxgi`, `d3d12` and `d3d11` by their full System32 path, logs which `dxgi.dll` it has, and tells the add-on (`foreign_dxgi`) when it is not Windows' own; the menu shows a red problem line. The add-on does nothing inside the helper.

**Pacing.** Once the helper takes frames, the game waits for it to take the last one, at the frame start before input is read. A wait that runs out pauses this for 1 s.

`dlssg_link.h` is the shared block between the two processes. It uses fixed-size fields only, so the 32-bit add-on and the 64-bit helper agree on its layout. The shared textures and fences are made on the game's device, and their NT handles are duplicated into the helper.

**Older RTX cards.** Mods that unlock multi-frame generation (MFG-Unlocker, `dlssg_for_sm86`) hook `slInit` and NVIDIA's DLL loads, so they must be in the process before `sl.interposer.dll`. In the helper they would never load by themselves. So the helper loads the user's own copy: from `HSF_streamline\mods`, or the one next to the game's exe (matched by its version resource's ProductName). HSF ships none of them. The add-on reads MFG-Unlocker's status file for the menu line.

### 4.2 The game side on D3D11 (`hsf_addon.cpp`)

- ReShade calls `finish_effects` only when it runs an effect. With none for 2 s (`TrackEffects`), HSF takes the frame at ReShade's present instead on Direct3D 11, 12 and Vulkan: it still picks the D3D12 route, uses the game's own DLSS data, and never reads the effects' old textures. HSF.log says so.
- At ReShade's `finish_effects`, HSF looks up the flow source's texture by name (`SOURCES[]`), the depth that `HSF.fx` binds, and a clean copy of the frame from before overlays.
- HSF hooks the native DXGI `Present`. There it hands the finished frame, flow and depth to the helper.
- `depth.cpp` copies the game's depth buffer on the game's own device, once a frame, into an R32_FLOAT texture at the flow's size. Game depth buffers usually cannot be shared directly (R24G8, multisampled). A few times a second it reads a copy back, without ever waiting, to find out whether depth is reversed, upside down or flat.
- `hud.cpp` finds the moment the game starts drawing its HUD: the first blended draw with no depth test on the back buffer. It copies the back buffer there and again when ReShade's effects start. The difference between the two is the HUD, so DLSS-G gets a HUD-less frame. A guard drops it when "the HUD" covers most of the picture (a vignette or a fade).
- `camera.h` scans what the game writes to its constant buffers for matrices shaped like a camera. In the helper, a chooser locks the one whose motion explains the flow. The still world then gets exact motion from the camera. When none locks, the game stays on flow.
- `score.cpp` rates each motion source, a few times a second. It warps the earlier of two real frames along the motion and compares it to the later one. The DEBUG views show this.

### 4.3 The DX9 bridge (`dx9_bridge.cpp`, `dx9_bridge.h`)

The helper only takes D3D11 textures. So for DX9 games HSF makes a D3D11 device of its own on the game's GPU, and copies each frame, the flow (LaunchPad on DX9) and HSF.fx's depth copy into it. From there it works like a D3D11 game.

- **GPU route**: the game's device is D3D9Ex, so D3D9 can make shared textures that D3D11 opens. With `Dx9GpuFence=1` (the default) it hands over this frame's copies in the same frame and the game thread never waits: the game's GPU queue signals a kernel fence behind its copies, and D3D11 waits for it on the GPU (`gpu_fence9.cpp`, ported from RenoDX's `gpu_fence.hpp`; the device's kernel handles are read through three MinHook hooks in `win32u.dll`). Where the fences cannot be made it runs one frame behind, with event queries. A GPU wait has no time limit, so a watchdog checks both fences once a frame: one that stands still for half a second, or is a dozen signals behind, is signalled from the CPU and the bridge uses the event queries for the rest of the session (without it a lost signal means a blank screen and a game at one frame a second). It costs about 0.01 ms. HSF gets 9Ex by asking ReShade 6.5+ to raise the API version at its `create_device` event (number 96, not in HSF's older headers). ReShade then moves managed-pool resources itself.
- **CPU route**: a plain D3D9 device. Frame N's read-back is queued with an event query at N and taken across at N+2, so the game thread never waits. The upload goes through a dynamic texture, split over the Windows thread pool.
- **Half inputs** (`Dx9HalfInputs=1`): flow and depth go at half width and height.
- **The 9Ex crash rule**: `Dx9ExRun` marks a launch until its first frame. If a 9Ex launch dies before its first frame, `Dx9ExCrash=1` and later launches use plain D3D9. MGR needed this. The same happens when the game faults later in its own code on a thread where the 9Ex device did not make a texture or buffer it asked for . AC Revelations did that with DXT textures that are not whole blocks (2x16, 16x1), which Direct3D 9 refuses; on a 9Ex device HSF asked for, HSF now makes those as whole blocks (4x16, 16x4: the same bytes), and the game runs. The menu (ADVANCED, DX9 GPU ROUTE) shows the state and switches the GPU route on or off for the next launch.
- **Hooks**: the native D3D9 `Present`, `PresentEx` and the implicit swap chain's `Present` are patched at the **first frame**, not at device creation. Hooked at creation, AC Revelations' Present never reached HSF. `ReclaimSlots9` takes a vtable slot back when another hook puts the system Present back (Dragon's Dogma with Uplift). `AdoptSwap9` follows an additional swap chain when only that one presents (The Darkness II).
- **Window**: exclusive fullscreen becomes borderless, because DLSS-G needs a window. ReShade 6.5+ moved `create_swapchain` to event 97 with an API argument, so `RegisterCreateSwapchain` registers by the running ReShade's version. A game that chose windowed mode can be made borderless from the menu (`ForceBorderless`) in DX9, D3D11 and D3D12, live both ways: `KeepBorderless` follows the window of the API the game runs on, saves its style and position on the first change, and puts them back when the option is turned off. Window changes run on a short-lived HSF thread, never inside ReShade's frame callback (The Darkness II rebuilt its swap chain mid-callback), so a game that presents from a thread that does not own its window (Dragon Age, Tomb Raider) never waits on them; Dragon Age hung when the change was made on its present thread.
- **Reset**: HSF's D3D9 copies are freed at `destroy_swapchain` and `destroy_effect_runtime`, before every device Reset.

### 4.4 The Vulkan bridge (`vk_bridge.cpp`, `vk_hook.cpp`, `vk_extend.h`)

Like DX9, a Vulkan game gets a D3D11 device of HSF's own on the same GPU, picked by the Vulkan device's vendor and device ID, and from there it works like a D3D11 game.

- **Shared textures**: HSF's D3D11 device makes three sets of shared textures (NT handles) and the game's Vulkan device imports them through `VK_KHR_external_memory_win32`, which ReShade 6.8's layer turns on. At ReShade's present (back buffer in present state) the game's queue copies the frame, LaunchPad's flow and `HSF.fx`'s depth copy into a free set, through ReShade's immediate command list. At `finish_effects` the back buffer from before overlays is copied too, as the HUD-less image. The barriers and copies go through ReShade's `command_list` (`barrier`, `copy_texture_region`), never through `vkCmdPipelineBarrier` or `vkCmdCopyImage`: those go down the layer chain, where ReShade raises its events and other add-ons see HSF's images as the game's. RenoDX crashed the game on the first one.
- **Same frame on the GPU**: ReShade does not turn on external semaphores. So the add-on hooks `vulkan-1.dll`'s `vkCreateDevice` with MinHook from `DllMain` (ReShade loads add-ons inside the game's `vkCreateInstance`, so the hook is in before the device) and adds `VK_KHR_external_semaphore(_win32)`, external memory and the timeline semaphore feature (`vk_extend.h`). If the driver refuses, the device is made exactly as the game asked. A shared D3D11 fence is then imported as a timeline semaphore: the game's queue signals it behind the copies, and D3D11 waits on the GPU. Another add-on that already gave the device shared fences works the same way.
- **CPU wait**: without semaphores (RTSS in the process keeps the hook out, or `VkDeviceHook=0`), HSF waits on the CPU for ReShade's fence, up to 16 ms, and still hands over the same frame. A frame that takes longer goes one frame behind.
- **Safety net**: if the game's GPU never signals the shared fence for 2 s, HSF signals it from the CPU so D3D11 goes on, and frames go one frame behind from then on.
- **Window**: by default (`VkOverlayWindow=1`) DLSS-G presents from a click-through top-level window of its own over the game, as AeonSR does, which keeps the mouse smooth. D3D11 and DX9 do the same (`OverlayWindow=1`). While ReShade's menu is open with MFG-Unlocker loaded, the window docks into the game's window as a disabled child, enabled only while the unlocker's own menu is open, so both menus work; it goes back on top when the menus close. 0 uses a child window, as before.
- **Reflex**: the sleep runs at ReShade's `finish_present` (event 100, after `vkQueuePresentKHR`, registered by number), so it is counted in the frame. Older ReShade keeps it at present.
- **Depth**: the depth module runs on HSF's D3D11 device on the bridged depth. Depth of another shape than the picture (an emulator's 16:9 picture on a wider window) is fitted into the picture's middle, and a square depth under a non-square picture is taken for a shadow map and replaced by a constant.
- **Shut-down**: the bridge goes at `destroy_effect_runtime` (queue idle first). At `destroy_device` ReShade has already removed the device from its tables.
- **The game's DLSS**: a mod that runs DLSS on a Vulkan game (Uplift in the Kyty emulator) hands NGX's Vulkan calls the game's vectors and depth. `ngx_vk.cpp` hooks those calls, always calls through, and copies the vectors and depth on the same command buffer into images of HSF's own. The bridge takes them to the helper in place of the flow while MOTION is not FLOW. From the first such frame, the motion goes over at the back buffer's size whatever its source, so the two can take turns.
- **Fallback layer**: `vk_layer.cpp` (`VK_LAYER_HSF_bridge`) does the same as the hook from outside, for a game whose device the hook misses. It needs no registry entry: it is turned on per run through `VK_ADD_LAYER_PATH`.

### 4.5 The OpenGL bridge (`gl_bridge.cpp`, `game_bridge.h`)

EXPERIMENTAL. The Vulkan bridge's plan with OpenGL on the game's side. In `hsf_addon.cpp` the two share one route (`VkFrame`, `OnVkPresent`), and `game_bridge.h` picks the bridge by the game's device.

- **Shared textures**: HSF's D3D11 device, on the GPU with the context's LUID, makes three sets of shared textures and the game's context imports them (`GL_EXT_memory_object_win32`). Nothing has to be hooked: the extensions are there in every context, legacy ones too.
- **Same frame on the GPU**: a shared D3D11 fence is imported as a semaphore (`GL_EXT_semaphore_win32`). The game's context signals it behind the copies and flushes, and D3D11 waits on the GPU. Without shared fences the game thread waits for its copies, up to 16 ms.
- **Which way up**: the window's own buffer has its bottom row first, so its copy is turned over. A multisampled window takes two copies, because one blit can average the samples or turn the picture over, not both. ReShade's textures (flow, depth, the picture before the overlays) already have their top row first.
- **Whose functions**: every OpenGL function comes from the system's `opengl32.dll`. The one in the game's folder is ReShade, and calls through it would reach other add-ons as the game's.
- **The game's state**: the scissor test, sRGB writes and the window's read buffer are put back after each copy. The rest goes through direct state access and touches no binding.
- **Contexts**: a game makes and drops contexts before the one it plays on, and ReShade unloads HSF with each. The bridge starts at the first frame, not at the device, and its OpenGL objects are deleted only while the context that made them is current.
- **Safety net**: D3D11 waiting 2 s on a signal that does not come gets it from a second, short-lived D3D11 device. After three times the bridge takes no more frames.
- **No DLSS data**: NGX has no OpenGL calls, so motion is always flow (or NVIDIA Optical Flow).

### 4.6 HDR (`hdr_out.cpp`, `dlssg_core.cpp`)

All HDR code follows RenoDX (MIT): its colour maths, its HDR display check and its colour space mapping.

- **HDR10 games**: the add-on reads the colour space of the game's swap chain from the private data that RenoDX, ReShade and Special K write on it (`SKID_SwapChainColorSpace`), with ReShade's own value as the fallback and for Vulkan. It goes to the helper in `dlssg_link.h` (`color_space`), and the helper's swap chain takes the same colour space with `SetColorSpace1`, as RenoDX's `ChangeColorSpace` does. Without that, an HDR10 frame would be shown as SDR.
- **FP16 (scRGB) games**: DLSS-G takes no FP16. The frame and the HUD-less image are turned into HDR10 (when the display is in HDR mode) or sRGB, into an R10G10B10A2 swap chain. The helper does this for D3D11, DX9 and Vulkan; on the D3D12 bring-in route `fp16_swap.cpp` does it on the game's own swap chain (3.2).

## 5. Motion and depth

### 5.1 Flow sources (`SOURCES[]` in `hsf_addon.cpp`)

| Source | Texture | Size | Meaning |
|---|---|---|---|
| iMMERSE LaunchPad | `Deferred::MotionVectorsTex` | full | delta UV, this frame to the previous one |
| LumeniteFX Kernel | `Kernel::tFlow` | 1/8 | delta UV |

HSF reads each source's own texture by its variable name among the loaded effects, not a copy made by another add-on. The variable is looked up again after every effect reload. LaunchPad computes flow only when an effect asks, and `HSF.fx` is the effect that asks. The flow's meaning is known per source (`convention`), so no calibration is needed.

**NVIDIA Optical Flow** (`nvof_flow.cpp`, ported from kibblerz's DLSS5 ReShade AIO, Apache-2.0) can make the flow instead, on every route (`FlowEngine=nvof`). It runs on the GPU's optical flow engine at `NvofSize` height (default 360), and needs no effect loaded: then it makes motion at the depth's size. It is a backup: on SHADER with no flow effect for 10 s, HSF switches to it by itself, and a loaded effect takes over again. Shader flow looks better and runs faster.

**Luma.** A Luma mod adds DLSS to a D3D11 game and calls NGX's D3D11 functions with the game's own vectors and depth. `ngx_input` hooks those calls, always calls through, and keeps the inputs. While they keep coming and MOTION is not FLOW, DLSS-G gets them in place of the flow (the menu says LUMA). The mod pauses its DLSS in cutscenes and menus, so the flow takes over there, at the same size; with `FlowPause=1` the flow effect is off while Luma's data comes.

### 5.2 Compose pass (`compose.cpp`, `compose.h`)

Optical flow is soft at the edges of objects and spills across them, while depth has sharp edges. The compose pass fixes the flow in three steps:

1. **Dilation.** For each pixel it takes the nearest surface in its 3x3, so a foreground edge keeps the foreground's motion (as FSR 3 does).
2. **Joint bilateral filter.** It averages the motion around that surface, weighing each sample by how close its depth is.
3. **Steadying over time.** Each pixel follows its motion back to last frame and blends in the motion it had there, but only if it is the same surface and the two motions nearly agree. A real change of motion goes through at once.

If camera motion is locked (D3D11), the still world takes the camera's exact motion wherever the flow says about the same. It also runs the scale-up of Lumenite's 1/8 flow to depth size. It runs on HSF's own D3D12 device in the helper, and on the game's device on the bring-in route, so one shader serves every API.

Its cost grows with the pixel count, so above 1920x1200 it works at a smaller size (`WorkDivisor`): half from 1440p to 4K, a third above, with the result at full size.

### 5.3 Frame checks (`frame_checks.cpp`, `frame_checks.h`)

These work on a small luma grid of every frame:

- **Scene cuts**: most cells change *and* the histogram's shape changes. HSF then sends DLSS-G's reset.
- **Still pictures** (menus, loading screens): get zero motion.
- **HUD mask**: what stays put while the flow says it moves gets zero motion.
- **UI alpha**: the finished frame against the copy from before overlays. Where they differ is overlay, and DLSS-G keeps it out of generation.

## 6. Reflex and pacing

Reflex runs on the game's own frame. Right after the game's Present returns (FrameStart), the game thread sleeps on Reflex and HSF marks simulation start. Simulation end and render submit go around the hand-off. Every slot carries the game frame's Streamline index, and the presenter's constants, tags and present markers use it. So Reflex's FPS cap holds the game itself back, not just HSF's presents.

In the 32-bit case Streamline lives in the helper, but the sleep must stop the game thread. So the add-on sends a message and waits for the helper's answer, with a time-out. The driver's latency report (`reflex_report.h`) proves the driver sees the markers. It is shown as LATENCY in the menu.

DLSS-G paces its own generated frames.

## 7. Menu and overlay

- The menu is a ReShade overlay window called "HSF". `DockMenuWithReShade` docks it once a run next to ReShade's Home and Add-ons tabs.
- `DrawPanel` draws it with `ui.cpp`, a hand-drawn look over invisible ImGui items. It has segment-shape digits (which stay sharp at any size), outlined choice boxes, thin bars and one colour per row label.
- `DrawOsd` draws the MINI, SIMPLE and ADVANCED overlays and the D3D11 debug views.
- **HSF Monitor** (`monitor/monitor.cpp`, `hsf-monitor.exe`) is the pop-out window with the stats, the PC's load and HSF's controls, a program of its own. `OnMonitorFrame` writes the overlay's numbers to shared memory about 20 times a second (`monitor_link.h`), whether an overlay is on or not. Each game has its own block, under the first free name `Local\HSF.Monitor.0` to `.7`; the monitor holds a block only for the moment of a read, so Windows removes the block of a game that closed or crashed. New fields go at the end of the block only, so a monitor and an HSF of different versions still understand each other. The controls go the other way through a small ring of settings per game, `Local\HSF.Monitor.Set.<process number>`: `TakeMonitorSetting` checks each like a click in the menu, and the window shows only what the next stats say. The PC's numbers (`monitor/pc_stats.cpp`) come from NVIDIA's `nvml.dll`, Windows, and MSI Afterburner's shared memory for the CPU's temperature, on a thread of their own. The window is drawn with Direct2D's software target, so RTSS has nothing to attach to, and it never takes the focus (`WS_EX_NOACTIVATE`), because DLSS-G stops without it. The menu starts it through Windows Explorer: as the game's child, Steam would show the game as running until the window is closed. With `Monitor=1` HSF starts it with the game. `monitor_asked` in the game's block tells the window that HSF started it, and it then closes five seconds after the last game that wants it is gone; a window the player started has no such game and stays. Closing it by hand sends `Set::monitor` 0 back, so it does not return with the next start.
- **Recorded sessions** (`monitor/recorder.cpp`, `monitor/session.cpp`) use the same block. `Stats::frames_total` counts every real frame, so the recorder knows which of the newest 120 it has not seen, and counts as lost any that were gone before it looked. It looks about 60 times a second on a thread of its own, so a window that is dragged or redrawn costs no frames. The file is a head and a row of records (frames, the PC's readings, a changed engine or multiplier), written as the game runs. A recording in progress ends in `.part`; finishing it adds a summary at the end, which the list reads without opening the whole file.
- The menu works from `ReadMenuView()`, a snapshot of the route, API, rates and problem text.
- The menu writes `HSF.ini` through `SaveIni` only when something changed.

## 8. The HSF.fx shader (`HSF/shaders/HSF.fx`)

`HSF.fx` does two small jobs:

1. **The LaunchPad request.** If `MartysMods/mmx_deferred.fxh` exists, its technique asks LaunchPad for flow each frame. Its place in the effect list does not matter.
2. **The depth copy.** It binds ReShade's depth texture, so the add-on can read what Generic Depth picked. On DX9 it also makes the depth copy (`HSFDepthCopy`) that the bridge takes across.

Without LaunchPad installed, it draws one point into a 1x1 texture.

## 9. Crash protection (`safe_try.cpp`, `safe_try.h`)

A risky new way of doing something (a new kind of hook) is tried with the old way kept as the backup. Before a new way is first used in a launch, HSF writes a mark (`<step>_trying=<pid>`) in `HSF_safe_try.ini`, under the game's exe name. The mark goes once the game has run 30 s since, or at a normal unload or exit. A mark still there at the next launch, from a process that is gone, means that launch ended while the new way was in use: from then on that step is off for this game (`<step>_off=1`) and the old way is used. The steps are NGX MOTION (`T2_ngx_game_streamline`), FEED TIMING (`T3_feed_at_present`), PLUGIN HOOK (`H1_plugin`), LOAD WATCH (`H2_load_notify`) and HOOK DECODER (`H3_decoder`). The menu's CRASH PROTECTION lists them and can turn each back on. `SafeTry=0` turns the whole thing off, for the developer.

A crash turns off every step still marked, not only the one that caused it.

## 10. Logs

Every part of HSF writes to one file, `HSF.log`, next to `HSF.ini` (`src/hsf_log.cpp`). Each line has the time and a tag for the part that wrote it:

| Tag | Written by |
|---|---|
| `[HSF]` | the add-on (every 10 s: route, rates, bridge timings, depth decisions), and the game side of the helper link (`helper link:`) |
| `[STREAMLINE]` | the bring-in route, the in-game route and NGX input, with the thread id |
| `[HELPER]` | the DLSS-G helper, including Streamline's own warnings and errors |
| `[VULKAN]` | HSF's Vulkan layer |

The first part of HSF to open the file in a game process starts it fresh, and the last run moves to `HSF.previous.log`. It appends when another process still has the file open: the game, for the helper it starts, or a launcher. A process marks itself in the `HSF_LOG` environment variable (`<pid>|<path>`), so a reload of the add-on in the same process appends too. The helper inherits the mark and takes the path from it. Every line is one `WriteFile` on a handle opened for appending, so lines never mix. Each part stops at 64 MB per process.

At the first frame the add-on writes two `SUMMARY:` lines: the game, API, size, GPU, driver and Windows build, then the mods and add-ons found next to HSF. The add-on's own lines also still go to `ReShade.log`.

COPY LOG TO CLIPBOARD in the menu copies `HSF.log` (its last 2 MB), under one line with the version, API, route, GPU and driver.
