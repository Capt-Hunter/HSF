cmake_minimum_required(VERSION 3.23)
project(hsf VERSION 0.14.0 LANGUAGES C CXX RC)
# Shown after the number in the menu and the logs. Empty for a release.
set(HSF_VERSION_LABEL "-beta3")

# HSF (Hunter's Sloppy Frames) by Capt-Hunter. DLSS Frame Generation for ReShade.
# One ReShade add-on, built twice: a 32-bit configure makes hsf.addon32, a 64-bit one makes hsf.addon64. See ../docs/.

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

add_compile_definitions(NOMINMAX WIN32_LEAN_AND_MEAN UNICODE _UNICODE)
add_compile_options(/utf-8 /W4 /permissive- /EHsc)

# The one version number (project() above): the menu and the first line of every HSF log name it. Raise it for each release.
configure_file(src/version.h.in "${CMAKE_BINARY_DIR}/generated/version.h" @ONLY)
include_directories("${CMAKE_BINARY_DIR}/generated")

# ReShade add-on API headers (tag v6.0.0) and the Dear ImGui header that tag pins.
set(HSF_RESHADE_INCLUDE "${CMAKE_SOURCE_DIR}/third_party/reshade/include")
set(HSF_IMGUI_INCLUDE "${CMAKE_SOURCE_DIR}/third_party/imgui")

# MinHook (BSD-2-Clause), for the kernel hooks of the DX9 bridge's GPU fences (src/gpu_fence9.cpp).
set(HSF_MINHOOK "${CMAKE_SOURCE_DIR}/third_party/minhook")
add_library(hsf_minhook STATIC "${HSF_MINHOOK}/src/buffer.c" "${HSF_MINHOOK}/src/hook.c" "${HSF_MINHOOK}/src/trampoline.c"
  "${HSF_MINHOOK}/src/hde/hde32.c" "${HSF_MINHOOK}/src/hde/hde64.c")
target_include_directories(hsf_minhook SYSTEM PUBLIC "${HSF_MINHOOK}/include")
target_compile_options(hsf_minhook PRIVATE /W0)

add_library(hsf_addon SHARED src/hsf_addon.cpp src/ui.cpp src/dlssg_remote.cpp src/dx9_bridge.cpp src/gpu_fence9.cpp src/vk_bridge.cpp src/vk_hook.cpp src/gl_bridge.cpp src/score.cpp src/depth.cpp src/hud.cpp src/dxgi_guard.cpp src/safe_try.cpp src/hsf_log.cpp src/addon_info.rc)
target_include_directories(hsf_addon SYSTEM PRIVATE "${CMAKE_SOURCE_DIR}/third_party/vulkan-headers/include")
target_link_libraries(hsf_addon PRIVATE hsf_minhook)
# DLSS-G for D3D11 and DX9 games runs in hsf-dlssg-helper64.exe; the add-on hands it frames on the game's (or the DX9 bridge's) Direct3D 11 device.
target_link_libraries(hsf_addon PRIVATE d3d11 dxgi d3dcompiler version)
if(CMAKE_SIZEOF_VOID_P EQUAL 4)
  set_target_properties(hsf_addon PROPERTIES OUTPUT_NAME "hsf" SUFFIX ".addon32")
  # Stand-in 32-bit game that proves the DLSS-G helper dies with it (tools/helper_exit_test.ps1).
  add_executable(helper_exit_test tests/helper_exit_test.cpp)
else()
  set_target_properties(hsf_addon PROPERTIES OUTPUT_NAME "hsf" SUFFIX ".addon64")
  set_source_files_properties(src/addon_info.rc PROPERTIES COMPILE_DEFINITIONS HSF_64BIT)
  # The D3D12 routes (64-bit only): Streamline SDK 2.14 next to HSF. sl.interposer.dll is delay-loaded, so the add-on loads without it and
  # the bring-in route loads it from HSF_streamline first. Listed after dxgi and d3d11 so their own exports keep coming from the system DLLs.
  set(HSF_STREAMLINE "${CMAKE_SOURCE_DIR}/../Streamline SDK")
  # NVIDIA Optical Flow SDK 5.0 interface headers (NVIDIA's permissive licence, in each file). The engine itself is the driver's nvofapi64.dll.
  set(HSF_NVOF "${CMAKE_SOURCE_DIR}/third_party/nvof")
  target_sources(hsf_addon PRIVATE src/compose.cpp src/frame_checks.cpp src/sl_game.cpp src/hook_patch.cpp src/sl_bring.cpp src/fp16_swap.cpp src/hdr_out.cpp src/debug_view.cpp src/depth_fit.cpp src/ngx_input.cpp src/ngx_vk.cpp src/nvof_flow.cpp src/xmx.cpp src/anr.cpp src/xmx_discovery.cpp src/xmx_model.cpp src/xmx_tensor.cpp src/xmx_tensor.rc src/lzma_dec.cpp src/mfg_unlock.cpp
                 src/reflex2/reflex2.cpp src/reflex2/warp.cpp src/reflex2/camera.cpp src/reflex2/feed.cpp src/reflex2/hud_capture.cpp src/reflex2/mouse.cpp src/reflex2/flow_camera.cpp src/reflex2/draw_ahead.cpp)
  target_compile_definitions(hsf_addon PRIVATE HSF_SL_GAME)
  # Reflex 2's warp (src/reflex2) uses NVIDIA's NGX headers, which come with the Streamline SDK.
  target_include_directories(hsf_addon SYSTEM PRIVATE "${HSF_STREAMLINE}/include" "${HSF_STREAMLINE}/external/ngx-sdk/include" "${HSF_NVOF}")
  target_link_libraries(hsf_addon PRIVATE "${HSF_STREAMLINE}/lib/x64/sl.interposer.lib" delayimp version)
  target_link_options(hsf_addon PRIVATE "/DELAYLOAD:sl.interposer.dll")
  # DLSS-G for D3D11 and DX9 games: this 64-bit helper runs next to Streamline's DLLs in <game>\HSF_streamline; the add-on starts it
  # (dlssg_remote.cpp, dlssg_link.h). A Windows-subsystem exe, so no console window ever takes the foreground (DLSS-G stops without focus).
  add_executable(hsf_dlssg_helper WIN32 src/dlssg_helper.cpp src/dlssg_core.cpp src/hsf_log.cpp src/hdr_out.cpp src/compose.cpp src/frame_checks.cpp src/nvof_flow.cpp
                 src/xmx.cpp src/anr.cpp src/xmx_discovery.cpp src/xmx_model.cpp src/xmx_tensor.cpp src/xmx_tensor.rc src/lzma_dec.cpp src/mfg_unlock.cpp src/hook_patch.cpp src/safe_try.cpp src/reflex2/mouse_reader.cpp src/helper_info.rc)
  set_target_properties(hsf_dlssg_helper PROPERTIES OUTPUT_NAME "hsf-dlssg-helper64")
  target_include_directories(hsf_dlssg_helper SYSTEM PRIVATE "${HSF_STREAMLINE}/include" "${HSF_NVOF}")
  target_link_libraries(hsf_dlssg_helper PRIVATE d3d12 dxgi d3dcompiler "${HSF_STREAMLINE}/lib/x64/sl.interposer.lib" delayimp version hid hsf_minhook)
  target_link_options(hsf_dlssg_helper PRIVATE "/ENTRY:wmainCRTStartup" "/DELAYLOAD:sl.interposer.dll")
  # HSF Monitor, the pop-out stats window (src/monitor): a program of its own that reads what the add-on writes (monitor_link.h). Goes in HSF_streamline.
  add_executable(hsf_monitor WIN32 src/monitor/monitor.cpp src/monitor/canvas.cpp src/monitor/session.cpp src/monitor/recorder.cpp src/monitor/session_view.cpp src/monitor/pc_stats.cpp src/monitor/monitor.rc src/monitor/monitor_info.rc)
  set_target_properties(hsf_monitor PROPERTIES OUTPUT_NAME "hsf-monitor")
  target_link_libraries(hsf_monitor PRIVATE d2d1 dwrite shcore pdh ntdll)
  # Offline test of HSF Monitor's recordings, no game needed (build\x64\session_test.exe). With "sample" it writes made-up sessions.
  add_executable(session_test tests/session_test.cpp src/monitor/session.cpp src/monitor/recorder.cpp)
  # Offline check that XeMFG finds its 54 programs in either mod's file (build\x64\xmx_programs_test.exe <file>...).
  add_executable(xmx_programs_test tests/xmx_programs_test.cpp src/lzma_dec.cpp)
  # Offline test of the compose pass, no game needed (build\x64\compose_test.exe).
  add_executable(compose_test tests/compose_test.cpp src/compose.cpp src/frame_checks.cpp)
  target_link_libraries(compose_test PRIVATE d3d12 dxgi d3dcompiler)
  target_link_options(compose_test PRIVATE "/ENTRY:wmainCRTStartup")
  # Offline test of the hooks on a game's Streamline: needs only a copy of sl.interposer.dll, which it hooks and calls.
  add_executable(sl_game_test tests/sl_game_test.cpp src/sl_game.cpp src/hsf_log.cpp src/hook_patch.cpp src/safe_try.cpp)
  target_include_directories(sl_game_test SYSTEM PRIVATE "${HSF_STREAMLINE}/include")
  target_link_libraries(sl_game_test PRIVATE d3d12 dxgi hsf_minhook)
  target_link_options(sl_game_test PRIVATE "/ENTRY:wmainCRTStartup")
  # Two sl.interposer.dll copies at once (Gothic Remake with RenoDX DLSS): a stand-in interposer, copied twice by the test, no Streamline or GPU needed.
  add_library(fake_interposer SHARED tests/fake_interposer.cpp tests/fake_interposer.def)
  target_include_directories(fake_interposer SYSTEM PRIVATE "${HSF_STREAMLINE}/include")
  add_executable(sl_copies_test tests/sl_copies_test.cpp src/sl_game.cpp src/hsf_log.cpp src/hook_patch.cpp src/safe_try.cpp)
  target_include_directories(sl_copies_test SYSTEM PRIVATE "${HSF_STREAMLINE}/include")
  target_link_libraries(sl_copies_test PRIVATE d3d12 dxgi hsf_minhook)
  target_link_options(sl_copies_test PRIVATE "/ENTRY:wmainCRTStartup")
  add_dependencies(sl_copies_test fake_interposer)
  # The built-in MFG unlock on every DLSS-G file this PC has (HSF's, the NVIDIA App's): opened in memory, nothing runs, no GPU needed.
  add_executable(mfg_unlock_test tests/mfg_unlock_test.cpp src/mfg_unlock.cpp src/hook_patch.cpp src/safe_try.cpp)
  target_link_libraries(mfg_unlock_test PRIVATE hsf_minhook)
  add_executable(xmx_discovery_test tests/xmx_discovery_test.cpp src/xmx_discovery.cpp)
  add_dependencies(xmx_discovery_test fake_interposer)
  # The live switch's hook on NGX, on a stand-in _nvngx.dll in a folder of its own (nothing else may find it by name). Needs Intel's two DLLs, else it is skipped.
  add_library(fake_ngx SHARED tests/fake_ngx.cpp)
  set_target_properties(fake_ngx PROPERTIES OUTPUT_NAME _nvngx RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/fake_ngx")
  add_executable(xmx_live_test tests/xmx_live_test.cpp src/xmx.cpp src/anr.cpp src/xmx_discovery.cpp src/xmx_model.cpp src/xmx_tensor.cpp src/xmx_tensor.rc src/lzma_dec.cpp src/ngx_input.cpp src/depth_fit.cpp src/sl_game.cpp src/hsf_log.cpp src/hook_patch.cpp src/safe_try.cpp)
  target_include_directories(xmx_live_test SYSTEM PRIVATE "${HSF_STREAMLINE}/include")
  target_link_libraries(xmx_live_test PRIVATE d3d12 dxgi d3dcompiler hsf_minhook)
  add_dependencies(xmx_live_test fake_ngx)
  # ANR as an engine, on a stand-in for its DLL.
  add_library(fake_anr SHARED tests/fake_anr.cpp)
  set_target_properties(fake_anr PROPERTIES OUTPUT_NAME nvngx_dlssg RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/fake_anr")
  add_executable(anr_test tests/anr_test.cpp src/anr.cpp src/safe_try.cpp)
  target_link_libraries(anr_test PRIVATE d3d12)
  add_dependencies(anr_test fake_anr)
  # Offline test of the frame checks, no game needed.
  # A small program with no Streamline of its own: HSF must bring Streamline to it. Needs a folder with Streamline's DLLs and a GPU.
  add_executable(anr_pace_test tests/anr_pace_test.cpp)
  target_include_directories(anr_pace_test SYSTEM PRIVATE "${HSF_STREAMLINE}/include")
  add_executable(sl_bring_test tests/sl_bring_test.cpp src/sl_bring.cpp src/fp16_swap.cpp src/hdr_out.cpp src/hsf_log.cpp src/debug_view.cpp src/depth_fit.cpp src/compose.cpp src/frame_checks.cpp src/nvof_flow.cpp src/hook_patch.cpp src/safe_try.cpp)
  target_include_directories(sl_bring_test SYSTEM PRIVATE "${HSF_STREAMLINE}/include" "${HSF_NVOF}")
  target_link_libraries(sl_bring_test PRIVATE d3d12 dxgi d3dcompiler hsf_minhook)
  target_link_options(sl_bring_test PRIVATE "/ENTRY:wmainCRTStartup")

  # The hook on this machine's real _nvngx.dll, and a stand-in DLSS call on a real device.
  add_executable(ngx_input_test tests/ngx_input_test.cpp src/ngx_input.cpp src/depth_fit.cpp src/sl_game.cpp src/hsf_log.cpp src/hook_patch.cpp src/safe_try.cpp)
  target_include_directories(ngx_input_test SYSTEM PRIVATE "${HSF_STREAMLINE}/include")
  target_link_libraries(ngx_input_test PRIVATE d3d12 dxgi d3dcompiler hsf_minhook)

  # Offline test of HSF's patcher on made-up functions: the full length decoder (H3), unaligned functions, and the safe-try switch for it.
  add_executable(hook_test tests/hook_test.cpp src/sl_game.cpp src/hsf_log.cpp src/hook_patch.cpp src/safe_try.cpp)
  target_include_directories(hook_test SYSTEM PRIVATE "${HSF_STREAMLINE}/include")
  target_link_libraries(hook_test PRIVATE d3d12 dxgi hsf_minhook)

  # Offline test of the depth and motion view, no game needed.
  add_executable(debug_view_test tests/debug_view_test.cpp src/debug_view.cpp)
  target_link_libraries(debug_view_test PRIVATE d3d12 dxgi d3dcompiler)
  target_link_options(debug_view_test PRIVATE "/ENTRY:wmainCRTStartup")

  # Offline test of the depth fit pass, no game needed.
  add_executable(depth_fit_test tests/depth_fit_test.cpp src/depth_fit.cpp)
  target_link_libraries(depth_fit_test PRIVATE d3d12 dxgi d3dcompiler)
  target_link_options(depth_fit_test PRIVATE "/ENTRY:wmainCRTStartup")

  # Offline test of NVIDIA Optical Flow as a motion source: a picture moving by a known amount (build\x64\nvof_test.exe). Needs an RTX card.
  add_executable(nvof_test tests/nvof_test.cpp src/nvof_flow.cpp)
  target_include_directories(nvof_test SYSTEM PRIVATE "${HSF_NVOF}")
  target_link_libraries(nvof_test PRIVATE d3d12 dxgi d3dcompiler)

  add_executable(frame_checks_test tests/frame_checks_test.cpp src/frame_checks.cpp)
  target_link_libraries(frame_checks_test PRIVATE d3d12 dxgi d3dcompiler)
  target_link_options(frame_checks_test PRIVATE "/ENTRY:wmainCRTStartup")

  # Offline test of the FP16 to HDR10 / sRGB pass for DLSS-G, no game needed (build\x64\hdr_out_test.exe).
  add_executable(hdr_out_test tests/hdr_out_test.cpp src/hdr_out.cpp)
  target_link_libraries(hdr_out_test PRIVATE d3d12 dxgi d3dcompiler)
  target_link_options(hdr_out_test PRIVATE "/ENTRY:wmainCRTStartup")

  # A small Vulkan program for bringing up the Vulkan route without a game (build\x64\vk_scene.exe). Run by hand, not part of the suite.
  add_executable(vk_scene tests/vk_scene.cpp)
  target_include_directories(vk_scene SYSTEM PRIVATE "${CMAKE_SOURCE_DIR}/third_party/vulkan-headers/include")
  target_link_options(vk_scene PRIVATE "/ENTRY:wmainCRTStartup")

  # A stand-in D3D12 game, with or without Streamline, for tools\stack_sweep.ps1 (build\x64\d3d12_scene.exe). Holds no HSF code; not part of tools\test.cmd.
  # --dlss ngx calls DLSS straight through NGX, as Unreal games do: NVIDIA's NGX SDK, taken from the Luma checkout next to HSF. Its library wants the DLL runtime.
  # Without that checkout the stand-in game is skipped, and the rest of HSF builds as before.
  set(HSF_NGX "${CMAKE_SOURCE_DIR}/../Luma-Framework/Source/External/NGX")
  if(EXISTS "${HSF_NGX}/libs/nvsdk_ngx_d.lib")
    add_executable(d3d12_scene tests/d3d12_scene.cpp)
    target_include_directories(d3d12_scene SYSTEM PRIVATE "${HSF_STREAMLINE}/include" "${HSF_NGX}")
    target_link_options(d3d12_scene PRIVATE "/ENTRY:wmainCRTStartup")
    target_link_libraries(d3d12_scene PRIVATE d3dcompiler "${HSF_NGX}/libs/nvsdk_ngx_d.lib")
    set_property(TARGET d3d12_scene PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreadedDLL")
  else()
    message(STATUS "No NGX SDK at ${HSF_NGX}: d3d12_scene (the stack sweep's stand-in game) is skipped")
  endif()

  # Saves the pictures that really reach the screen of the stand-in game (build\x64\shown.addon64). For tests by hand, never part of a release.
  add_library(shown_addon SHARED tests/shown_addon.cpp)
  set_target_properties(shown_addon PROPERTIES OUTPUT_NAME "shown" SUFFIX ".addon64")
  target_include_directories(shown_addon SYSTEM PRIVATE "${HSF_RESHADE_INCLUDE}" "${HSF_IMGUI_INCLUDE}")
  target_compile_definitions(shown_addon PRIVATE ImTextureID=ImU64 IMGUI_DISABLE_OBSOLETE_FUNCTIONS)

  # HSF's Vulkan layer: adds the shared-semaphore extension to a Vulkan game's device, so the bridge hands frames over in the same frame.
  # Its manifest (hsf_vk_layer64.json) goes next to it.
  add_library(hsf_vk_layer SHARED src/vk_layer.cpp src/hsf_log.cpp src/vk_layer_info.rc)
  set_target_properties(hsf_vk_layer PROPERTIES OUTPUT_NAME "hsf_vk_layer64")
  target_include_directories(hsf_vk_layer SYSTEM PRIVATE "${CMAKE_SOURCE_DIR}/third_party/vulkan-headers/include")
  add_custom_command(TARGET hsf_vk_layer POST_BUILD COMMAND ${CMAKE_COMMAND} -E copy_if_different "${CMAKE_SOURCE_DIR}/src/hsf_vk_layer64.json"
                     "$<TARGET_FILE_DIR:hsf_vk_layer>/hsf_vk_layer64.json")
endif()
# Offline test of the DX9 bridge GPU route and its GPU fences on a D3D9Ex device of its own (build\<arch>\dx9_bridge_test.exe).
add_executable(dx9_bridge_test tests/dx9_bridge_test.cpp src/dx9_bridge.cpp src/gpu_fence9.cpp)
target_link_libraries(dx9_bridge_test PRIVATE hsf_minhook d3d9 d3d11 dxgi)
# Offline test of the OpenGL bridge on an OpenGL window of its own (build\<arch>\gl_bridge_test.exe).
add_executable(gl_bridge_test tests/gl_bridge_test.cpp src/gl_bridge.cpp src/vk_bridge.cpp src/vk_hook.cpp)
target_include_directories(gl_bridge_test SYSTEM PRIVATE "${CMAKE_SOURCE_DIR}/third_party/vulkan-headers/include" "${CMAKE_SOURCE_DIR}/third_party/reshade/include")
target_link_libraries(gl_bridge_test PRIVATE hsf_minhook opengl32 gdi32 d3d11 dxgi)
# A small OpenGL program for bringing up the OpenGL route without a game (build\<arch>\gl_scene.exe). Run by hand, not part of the suite.
add_executable(gl_scene tests/gl_scene.cpp)
target_link_libraries(gl_scene PRIVATE opengl32 gdi32)
target_link_options(gl_scene PRIVATE "/ENTRY:wmainCRTStartup")
# Offline test of the camera work, no game or GPU needed (build\<arch>\camera_test.exe).
add_executable(camera_test tests/camera_test.cpp)
if(CMAKE_SIZEOF_VOID_P EQUAL 8)
  # Offline test of how Reflex 2 turns a picture, no game or GPU needed (build\x64\reflex2_turn_test.exe).
  add_executable(reflex2_turn_test tests/reflex2_turn_test.cpp src/reflex2/camera.cpp)
  # Offline test of the flow camera's mouse fit, no game or GPU needed (build\x64\flow_fit_test.exe).
  add_executable(flow_fit_test tests/flow_fit_test.cpp)
  # Offline test of how the picture before the HUD is paired with the one after it, no game or GPU needed (build\x64\hud_pairs_test.exe).
  add_executable(hud_pairs_test tests/hud_pairs_test.cpp)
  # Offline test of how the hands and the weapon are told from the scenery, no game or GPU needed (build\x64\near_still_test.exe).
  add_executable(near_still_test tests/near_still_test.cpp)
  # Offline test of how the camera's pitch and field of view are measured from the picture, no game or GPU needed (build\x64\turn_view_test.exe).
  add_executable(turn_view_test tests/turn_view_test.cpp)
  # Offline test of how the place where the game starts to draw its HUD is found, no game or GPU needed (build\x64\hud_start_test.exe).
  add_executable(hud_start_test tests/hud_start_test.cpp)
  # Offline test of the mouse counts Draw ahead lends the game, no game or GPU needed (build\x64\lead_book_test.exe).
  add_executable(lead_book_test tests/lead_book_test.cpp)
  # Runs Reflex 2's HUD finder and its own warp on the graphics card with made-up pictures, no game needed (build\x64\reflex2_shaders_test.exe).
  add_executable(reflex2_shaders_test tests/reflex2_shaders_test.cpp)
endif()
# Offline test of what the add-on tells HSF Monitor, no game or GPU needed (build\<arch>\monitor_link_test.exe). With "feed" it plays a made-up game.
add_executable(monitor_link_test tests/monitor_link_test.cpp)
# Studies a recording of the camera work made in a game (build\<arch>\camera_replay.exe).
add_executable(camera_replay tests/camera_replay.cpp)
# Offline test of the motion quality score, no game needed (build\<arch>\score_test.exe).
add_executable(score_test tests/score_test.cpp src/score.cpp)
target_link_libraries(score_test PRIVATE d3d11 d3dcompiler)
# Offline test of taking the game's HUD out, no game needed (build\<arch>\hud_test.exe).
add_executable(hud_test tests/hud_test.cpp src/hud.cpp)
target_link_libraries(hud_test PRIVATE d3d11 d3dcompiler)
# Offline test of the GPU reserve: its governor, and one live reading of the card's load (build\<arch>\gpu_reserve_test.exe).
add_executable(gpu_reserve_test tests/gpu_reserve_test.cpp)
# Offline test of reading memory without a fault: return addresses on the stack, copies past its end (build\<arch>\safe_read_test.exe).
add_executable(safe_read_test tests/safe_read_test.cpp)
# Offline test of the count of frames that got their own data (build\<arch>\feed_watch_test.exe).
add_executable(feed_watch_test tests/feed_watch_test.cpp)
# Offline test of which of the game's Streamline frames is being drawn (build\<arch>\frame_pick_test.exe).
add_executable(frame_pick_test tests/frame_pick_test.cpp)
# Offline test of XeMFG's advice, tensor cores or shaders (build\<arch>\tensor_choice_test.exe).
add_executable(tensor_choice_test tests/tensor_choice_test.cpp)
# Offline test of the LaunchPad tune button's choices (build\<arch>\launchpad_tune_test.exe).
add_executable(launchpad_tune_test tests/launchpad_tune_test.cpp)
# Offline test of the safe-try marks (build\<arch>\safe_try_test.exe).
add_executable(lzma_test tests/lzma_test.cpp src/lzma_dec.cpp)
add_executable(safe_try_test tests/safe_try_test.cpp src/safe_try.cpp)
# Offline test of HSF.log: fresh per game run, appends for reloads and the helper, whole lines from many threads (build\<arch>\hsf_log_test.exe).
add_executable(hsf_log_test tests/hsf_log_test.cpp src/hsf_log.cpp)
# The same for real depth (build\<arch>\depth_test.exe).
add_executable(depth_test tests/depth_test.cpp src/depth.cpp)
target_link_libraries(depth_test PRIVATE d3d11 d3dcompiler)
target_include_directories(hsf_addon SYSTEM PRIVATE "${HSF_RESHADE_INCLUDE}" "${HSF_IMGUI_INCLUDE}")
target_compile_definitions(hsf_addon PRIVATE ImTextureID=ImU64 IMGUI_DISABLE_OBSOLETE_FUNCTIONS)
