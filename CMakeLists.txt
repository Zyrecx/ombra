# Ombra: two executables.
# Build with: powershell -ExecutionPolicy Bypass -File build.ps1

cmake_minimum_required(VERSION 3.24)
project(ombra VERSION 0.4.1 LANGUAGES CXX)

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    include(cmake/linux.cmake)  # in progress: the shared base and its tests, no program yet
    return()
elseif(NOT WIN32)
    message(FATAL_ERROR "Ombra builds on Windows and Linux only")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# AddressSanitizer over everything, x264 included (`build.ps1 Asan` -> build\Asan). Run
# ombra-tests from there with the MSVC bin dir on PATH (clang_rt.asan_dynamic-x86_64.dll).
option(OMBRA_ASAN "Build with /fsanitize=address" OFF)
if(OMBRA_ASAN)
    add_compile_options($<$<COMPILE_LANGUAGE:C,CXX>:/fsanitize=address$<SEMICOLON>/Zi>)
    add_link_options(/DEBUG /INCREMENTAL:NO)
endif()

# The CRT is linked statically, so a fresh Windows install runs the exes without the VC++
# redistributable (the installer and the portable zip ship no runtime DLLs). Asan keeps the DLL CRT
# its runtime expects.
if(NOT OMBRA_ASAN)
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()

# Release keeps symbols (a PDB beside each exe) so a minidump (crash.h) reads with function names.
# /Z7 puts debug info in the objects, so parallel Ninja compiles never contend for one PDB; /OPT:REF
# and /OPT:ICF keep the exe the size it is without /DEBUG. Asan sets its own /Zi.
if(NOT OMBRA_ASAN)
    add_compile_options($<$<AND:$<CONFIG:Release>,$<COMPILE_LANGUAGE:C,CXX>>:/Z7>)
    add_link_options($<$<CONFIG:Release>:/DEBUG> $<$<CONFIG:Release>:/OPT:REF> $<$<CONFIG:Release>:/OPT:ICF>)
endif()

# Test code is compiled without optimising: the largest test files build in a third of the time, and what
# they test is still the optimised code. Moved out of the shared flags because cl warns on /O2 with /Od.
string(REPLACE "/O2 /Ob2" "" CMAKE_CXX_FLAGS_RELEASE "${CMAKE_CXX_FLAGS_RELEASE}")
add_compile_options("$<$<AND:$<CONFIG:Release>,$<COMPILE_LANGUAGE:CXX>>:$<IF:$<STREQUAL:$<TARGET_PROPERTY:NAME>,ombra-tests>,/Od;/Ob1,/O2;/Ob2>>")

# Settings both targets share. NOMINMAX and WIN32_LEAN_AND_MEAN are not optional — <windows.h>
# min/max macros collide with std::min/std::max throughout.
add_library(ombra_common INTERFACE)
target_compile_definitions(ombra_common INTERFACE
    UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
target_compile_options(ombra_common INTERFACE
    $<$<CXX_COMPILER_ID:MSVC>:/W4 /permissive- /utf-8 /EHsc>)
target_include_directories(ombra_common INTERFACE
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party")

# Version and publisher: project VERSION above is the one place the version
# lives; the publisher is used for VERSIONINFO, the installer and the package
# manifests. version_defs.h is configure-time; build_info.h (the git commit) is rewritten at every
# build but only touched when it changes, so Ninja's restat recompiles version.cpp alone.
set(OMBRA_PUBLISHER "Zyrecx" CACHE STRING "Publisher name in VERSIONINFO and the installer")
set(OMBRA_SENTRY_DSN "" CACHE STRING "Sentry DSN for crash reports; release builds only")
configure_file(cmake/version_defs.h.in "${CMAKE_CURRENT_BINARY_DIR}/generated/ombra/version_defs.h" @ONLY)
set(OMBRA_BUILD_INFO "${CMAKE_CURRENT_BINARY_DIR}/generated/ombra/build_info.h")
add_custom_target(ombra_build_info
    COMMAND "${CMAKE_COMMAND}" -DSRC=${CMAKE_CURRENT_SOURCE_DIR} -DOUT=${OMBRA_BUILD_INFO}
            -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/build_info.cmake"
    BYPRODUCTS "${OMBRA_BUILD_INFO}"
    COMMENT "Reading the git commit"
    VERBATIM)
# Shaders are compiled to headers at build time, so the resident engine never loads d3dcompiler.
# fxc ships with the Windows SDK; scripts/devenv.ps1 puts its x64 bin on PATH.
find_program(OMBRA_FXC fxc REQUIRED)
set(OMBRA_SHADER_OUT "${CMAKE_CURRENT_BINARY_DIR}/generated/ombra/shaders")
file(MAKE_DIRECTORY "${OMBRA_SHADER_OUT}")
set(OMBRA_SHADER_HEADERS)
foreach(stage IN ITEMS vs ps)
    string(TOUPPER "${stage}" STAGE)
    set(out "${OMBRA_SHADER_OUT}/scale_${stage}.h")
    add_custom_command(
        OUTPUT "${out}"
        COMMAND "${OMBRA_FXC}" /nologo /O3 /T ${stage}_4_0 /E ${STAGE}Main /Vn kScale${STAGE}
                /Fh "${out}" "${CMAKE_CURRENT_SOURCE_DIR}/src/ombra/shaders/scale.hlsl"
        DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/ombra/shaders/scale.hlsl"
        COMMENT "fxc scale.hlsl (${stage})"
        VERBATIM)
    list(APPEND OMBRA_SHADER_HEADERS "${out}")
endforeach()
foreach(entry IN ITEMS Luma Chroma)
    set(out "${OMBRA_SHADER_OUT}/nv12_${entry}.h")
    add_custom_command(
        OUTPUT "${out}"
        COMMAND "${OMBRA_FXC}" /nologo /O3 /T ps_4_0 /E PS${entry} /Vn kNv12${entry}PS
                /Fh "${out}" "${CMAKE_CURRENT_SOURCE_DIR}/src/ombra/shaders/nv12.hlsl"
        DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/ombra/shaders/nv12.hlsl"
        COMMENT "fxc nv12.hlsl (${entry})"
        VERBATIM)
    list(APPEND OMBRA_SHADER_HEADERS "${out}")
endforeach()

# --- engine: always resident, < 50 MB + ring ---------------------------------------------------
# WIN32 (not console-subsystem): the engine autostarts via a Run-key registry entry
# (reconfig_win.cpp's SetAutostart) and is meant to sit resident forever with just a tray icon —
# a console-subsystem exe holds a console window open the whole time it's resident (2026-09-05).
# Entry point is wWinMain (main.cpp); test modes (timedtest, jsontest, etc.) still print to an
# interactive terminal via AttachConsole(ATTACH_PARENT_PROCESS), same technique as ombra-ui.
# Everything but the engine wiring (engine.cpp) and the legacy test modes, so ombra-tests links the same code the engine runs.
add_library(ombra_core STATIC
    src/ombra/paths.cpp
    src/ombra/paths_win.cpp
    src/ombra/log.cpp
    src/ombra/log_win.cpp
    src/ombra/crash.cpp
    src/ombra/crash_upload.cpp
    src/ombra/diagnostics.cpp
    src/ombra/diagnostics_win.cpp
    src/ombra/sent_records.cpp
    src/ombra/zip_writer.cpp
    src/ombra/version.cpp
    src/ombra/util.cpp
    src/ombra/util_win.cpp
    src/ombra/files_win.cpp
    src/ombra/i18n.cpp
    src/ombra/i18n_win.cpp
    src/ombra/telemetry.cpp
    src/ombra/telemetry_win.cpp
    src/ombra/json.cpp
    src/ombra/pipe.cpp
    src/ombra/pipe_link_win.cpp
    src/ombra/engine_gpu_win.cpp
    src/ombra/engine_system_win.cpp
    src/ombra/engine_window_win.cpp
    src/ombra/events.cpp
    src/ombra/wake_event_win.cpp
    src/ombra/tray.cpp
    src/ombra/config.cpp
    src/ombra/config_win.cpp
    src/ombra/setup_plan.cpp
    src/ombra/capture.cpp
    src/ombra/capture_picker.cpp
    src/ombra/window_target.cpp
    src/ombra/window_target_win.cpp
    src/ombra/games.cpp
    src/ombra/display_id.cpp
    src/ombra/display_id_win.cpp
    src/ombra/hud_layout.cpp
    src/ombra/game_library.cpp
    src/ombra/game_library_win.cpp
    src/ombra/encoder.cpp
    src/ombra/encoder_win.cpp
    src/ombra/gpu_scheduling.cpp
    src/ombra/nvenc.cpp
    src/ombra/nvenc_feed_win.cpp
    src/ombra/nvenc13.cpp
    src/ombra/nvenc11.cpp
    src/ombra/encode_target.cpp
    src/ombra/encode_target_win.cpp
    src/ombra/amf_encoder.cpp
    src/ombra/qsv_encoder.cpp
    src/ombra/nv12_converter.cpp
    src/ombra/nv12_readback_win.cpp
    src/ombra/x264_encoder.cpp
    src/ombra/amf_probe.cpp
    src/ombra/qsv_probe.cpp
    src/ombra/child_process.cpp
    src/ombra/child_process_win.cpp
    src/ombra/encoder_health.cpp
    src/ombra/encoder_health_win.cpp
    src/ombra/engine_loop_win.cpp
    src/ombra/exit_watchdog.cpp
    src/ombra/probe_cache.cpp
    src/ombra/gpu_summary.cpp
    src/ombra/gputopo.cpp
    src/ombra/gpuwatch.cpp
    src/ombra/capturebench.cpp
    src/ombra/pacer.cpp
    src/ombra/pacer_timer_win.cpp
    src/ombra/flight_recorder.cpp
    src/ombra/frame_scaler.cpp
    ${OMBRA_SHADER_HEADERS}
    src/ombra/supervisor.cpp
    src/ombra/supervisor_win.cpp
    src/ombra/fullscreen.cpp
    src/ombra/fullscreen_win.cpp
    src/ombra/controller.cpp
    src/ombra/controller_win.cpp
    src/ombra/hotkeys.cpp
    src/ombra/hotkeys_win.cpp
    src/ombra/hotkey_spec.cpp
    src/ombra/screenshot_win.cpp
    src/ombra/ring.cpp
    src/ombra/ring_storage_win.cpp
    src/ombra/av1.cpp
    src/ombra/hevc.cpp
    src/ombra/clip_file.cpp
    src/ombra/clip_edits.cpp
    src/ombra/clip_ranges.cpp
    src/ombra/clip_save_plan.cpp
    src/ombra/clip_ops.cpp
    src/ombra/clip_ops_win.cpp
    src/ombra/clip_reencode.cpp
    src/ombra/clip_audio_join.cpp
    src/ombra/mux.cpp
    src/ombra/marker.cpp
    src/ombra/audio.cpp
    src/ombra/audio_targets.cpp
    src/ombra/loopback_stamps.cpp
    src/ombra/audio_tracks.cpp
    src/ombra/aac_encoder_win.cpp
    src/ombra/reconfig.cpp
    src/ombra/reconfig_win.cpp
    src/ombra/last_resort.cpp
    src/ombra/last_resort_win.cpp
    src/ombra/notice_log.cpp
    src/ombra/save.cpp
    src/ombra/save_context.cpp
    src/ombra/clip.cpp
    src/ombra/recording.cpp
    src/ombra/open_recording.cpp
    src/ombra/open_recording_win.cpp
    src/ombra/http.cpp
    src/ombra/http_win.cpp
    src/ombra/zip_reader.cpp
    src/ombra/sha256.cpp
    src/ombra/sha256_win.cpp
    src/ombra/toasts.cpp
    src/ombra/ui_process_win.cpp
    src/ombra/update.cpp
    src/ombra/update_win.cpp
    src/ombra/cli.cpp
    src/ombra/cli_system_win.cpp
    src/ombra/pipe_io_win.cpp
    src/ombra/addon_manifest.cpp
    src/ombra/addon_path.cpp
    src/ombra/addon_pictures.cpp
    src/ombra/addon_catalog.cpp
    src/ombra/addon_host.cpp
    src/ombra/cs2_data.cpp
    src/ombra/cs2_data_win.cpp
    src/ombra/panel_child_win.cpp
    src/ombra/panel_feed.cpp
    src/ombra/panel_layout.cpp
    src/ombra/panel_process.cpp
    src/ombra/panel_registry.cpp
    src/ombra/panel_visibility.cpp
    src/ombra/panel_watch.cpp
    src/ombra/panel_watch_win.cpp
    src/ombra/perf_feed.cpp
    src/ombra/perf_feed_win.cpp
    src/ombra/pool_timer_win.cpp
    src/ombra/process_watch_win.cpp
    src/ombra/addon_dev.cpp
    src/ombra/addon_dev_win.cpp
    src/ombra/derived_clip.cpp
    src/ombra/derived_clip_win.cpp
    src/ombra/frame_pass.cpp
    src/ombra/export_command.cpp
    src/ombra/frame_pass_export_win.cpp
    src/ombra/addon_launch_win.cpp
    src/ombra/engine_pipe.cpp
    src/ombra/engine_pipe_win.cpp)
target_include_directories(ombra_core PUBLIC "${CMAKE_CURRENT_BINARY_DIR}/generated")
add_dependencies(ombra_core ombra_build_info)
# The CPU encoder (x264_encoder.cpp). Static: its code pages are file-backed and only paged in
# when CPU mode runs, so it adds disk size, not resident memory.
add_subdirectory(third_party/x264)
add_subdirectory(third_party/puff)
add_subdirectory(third_party/libvpl)
target_link_libraries(ombra_core PUBLIC
    ombra_common
    x264
    puff
    vpl
    d3d11 dxgi windowsapp user32 ole32 mfplat mfuuid mfreadwrite shell32 pdh winmm version windowscodecs
    advapi32 gdi32 dwmapi mmdevapi shcore winhttp bcrypt userenv ws2_32 ntdll wtsapi32)

# The executables' icon, rendered at build time from the brand mark (src/ombra/brand_mark.h) so it
# can't drift from the tray and overlay. Both .rc files embed it through OBJECT_DEPENDS, which also
# makes Ninja rebuild the resources when the mark changes.
add_executable(ombra-icongen src/tools/icongen.cpp)
target_link_libraries(ombra-icongen PRIVATE ombra_common ole32 windowscodecs)
set(OMBRA_ICON "${CMAKE_CURRENT_BINARY_DIR}/generated/ombra/ombra.ico")
add_custom_command(
    OUTPUT "${OMBRA_ICON}"
    COMMAND ombra-icongen "${OMBRA_ICON}"
    DEPENDS ombra-icongen
    COMMENT "Rendering ombra.ico from the brand mark")
set_source_files_properties(src/ombra/ombra.rc src/ombra/ombra-cli.rc src/ombra-ui/ombra-ui.rc PROPERTIES
    OBJECT_DEPENDS "${OMBRA_ICON};${CMAKE_CURRENT_SOURCE_DIR}/src/ombra/versioninfo.rc2")

# Dev tool: the engine's encoders on raw frames from stdin, for calibrating the quality presets
# (scripts/encbench.py). Not shipped.
add_executable(ombra-encbench src/tools/encbench.cpp)
target_link_libraries(ombra-encbench PRIVATE ombra_core)

add_executable(ombra WIN32
    src/ombra/main.cpp
    src/ombra/engine.cpp
    src/ombra/ombra.rc)
target_link_libraries(ombra PRIVATE ombra_core delayimp)
# Only the `update-check` child calls WinHTTP (update.h); delay-loaded so the resident engine never maps it.
# userenv: only starting an add-on calls it (addon_launch_win.cpp), so an engine without add-ons never maps it.
# ws2_32: only an add-on that reads Counter-Strike 2's match data makes the engine call it (cs2_data_win.cpp).
target_link_options(ombra PRIVATE /DELAYLOAD:winhttp.dll /DELAYLOAD:userenv.dll /DELAYLOAD:ws2_32.dll)

# The command line's console twin (cli.h): `ombra` in a shell resolves to ombra.com before ombra.exe.
# Only the pipe client, none of the engine. The name must match brand.h's OMBRA_CLI_EXE.
add_executable(ombra-cli
    src/ombra/cli_main.cpp
    src/ombra/cli.cpp
    src/ombra/cli_system_win.cpp
    src/ombra/pipe_io_win.cpp
    src/ombra/json.cpp
    src/ombra/paths.cpp
    src/ombra/paths_win.cpp
    src/ombra/ombra-cli.rc)
target_link_libraries(ombra-cli PRIVATE ombra_common shell32 ole32)
target_include_directories(ombra-cli PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/generated")
# PDB_NAME: the default (OUTPUT_NAME) would overwrite the engine's ombra.pdb.
set_target_properties(ombra-cli PROPERTIES OUTPUT_NAME ombra SUFFIX .com PDB_NAME ombra-cli)

# --- ui core: screens/widgets/pipe client, shared by ombra-ui and ombra-tests's headless UI tests -
# Split out so tests/ui_tests.cpp can link screens.cpp + widget.cpp + a fake PipeClient without
# pulling in main.cpp's wWinMain or overlay_host.cpp's concrete ScreenHost. paths/log/json/config
# are NOT re-listed here (ombra-ui gets them below, ombra-tests gets them from ombra_core already)
# to avoid duplicate symbols when ombra-tests links both ombra_core and ombra_ui_core.
add_library(ombra_ui_core STATIC
    src/ombra-ui/pipe_client.cpp
    src/ombra-ui/engine_events.cpp
    src/ombra-ui/screens.cpp
    src/ombra-ui/addon_settings.cpp
    src/ombra-ui/addons_page.cpp
    src/ombra-ui/audio_levels.cpp
    src/ombra-ui/audio_levels_win.cpp
    src/ombra-ui/clip_export.cpp
    src/ombra-ui/clip_export_win.cpp
    src/ombra-ui/clip_pictures_win.cpp
    src/ombra-ui/clips_screen.cpp
    src/ombra-ui/clips_sidebar.cpp
    src/ombra-ui/desktop.cpp
    src/ombra-ui/desktop_win.cpp
    src/ombra-ui/drives.cpp
    src/ombra-ui/drives_win.cpp
    src/ombra-ui/engine_child_win.cpp
    src/ombra-ui/machine_win.cpp
    src/ombra-ui/setup_screen.cpp
    src/ombra-ui/clip_mix.cpp
    src/ombra-ui/clip_player_win.cpp
    src/ombra-ui/mix_source.cpp
    src/ombra-ui/cut_player.cpp
    src/ombra-ui/strip_thumbs.cpp
    src/ombra-ui/frame_clock.cpp
    src/ombra-ui/overlay_host.cpp
    src/ombra-ui/overlay_window.cpp
    src/ombra-ui/hud_edit.cpp
    src/ombra-ui/hud_screen.cpp
    src/ombra-ui/panel_board.cpp
    src/ombra-ui/panel_stack.cpp
    src/ombra-ui/panel_window.cpp
    src/ombra-ui/popup_window.cpp
    src/ombra-ui/toast_card.cpp
    src/ombra-ui/toast_window.cpp
    src/ombra-ui/notifications_panel.cpp
    src/ombra-ui/ui/theme.cpp
    src/ombra-ui/ui/fonts.cpp
    src/ombra-ui/ui/color.cpp
    src/ombra-ui/ui/canvas_d2d.cpp
    src/ombra-ui/ui/canvas_text_d2d.cpp
    src/ombra-ui/ui/controls.cpp
    src/ombra-ui/ui/containers.cpp
    src/ombra-ui/ui/notes_sheet.cpp
    src/ombra-ui/ui/navigation.cpp
    src/ombra-ui/ui/motion.cpp
    src/ombra-ui/ui/draw_probe.cpp
    src/ombra-ui/ui/attached_panel.cpp
    src/ombra-ui/ui/panel_view.cpp
    src/ombra-ui/panel_buttons.cpp
    src/ombra-ui/ui/flex.cpp
    src/ombra-ui/ui/disk_location.cpp
    src/ombra-ui/ui/file_icon.cpp
    src/ombra-ui/ui/file_icon_win.cpp
    src/ombra-ui/ui/keys_win.cpp
    src/ombra-ui/ui/picture_box.cpp
    src/ombra-ui/ui/png_win.cpp
    src/ombra-ui/ui/system_win.cpp
    src/ombra-ui/ui/widget.cpp)
target_link_libraries(ombra_ui_core PUBLIC
    ombra_common
    user32 shell32 d2d1 dxguid dwrite dcomp dxgi d3d11 windowscodecs ole32 shlwapi shcore mf mfplat mfreadwrite mfuuid winmm)
# shcore: GetDpiForMonitor, a panel's scale before it has a window (panel_window.cpp).
# winmm: PlaySoundW, the toast's sound (toast_window.cpp).
# d2d1/dwrite/dcomp/dxgi/d3d11/windowscodecs: overlay_window.cpp + ui/*.cpp --
# the D3D11/DComp/Direct2D overlay and its offscreen-PNG test/snapshot path.
# dxguid: CLSID_D2D1Shadow, the menu popup's shadow (ui/canvas_d2d.cpp).
# shlwapi: SHCreateMemStream, wrapping an in-memory SVG icon's XML bytes as an IStream for
# ID2D1DeviceContext5::CreateSvgDocument (ui/canvas_d2d.cpp).
# settings_window.{h,cpp} is deleted -- gdi32/comctl32 dropped with it.

# --- behavior tests: console exe, doctest, never touches the real install -------------------------
# Headless tests run by default. GPU tests are opt-in (--gpu or OMBRA_TEST_GPU).
# Real audio recording is separately opt-in (--audio or OMBRA_TEST_AUDIO).
# Needs ffmpeg/ffprobe on PATH (or %OMBRA_FFMPEG_DIR%) to check saved files; missing them fails.
add_executable(ombra-tests
    tests/main.cpp
    tests/support/test_env.cpp
    tests/support/watchdog.cpp
    tests/support/quiet_output.cpp
    tests/support/process_win.cpp
    tests/support/raw_pipe_win.cpp
    tests/support/file_blocks_win.cpp
    tests/support/cs2_fixture.cpp
    tests/support/cs2_fixture_win.cpp
    tests/support/amf_caps.cpp
    tests/support/nvenc_caps.cpp
    tests/support/av1_fixture.cpp
    tests/support/hevc_fixture.cpp
    tests/support/h264_fixture.cpp
    tests/support/audio_analysis.cpp
    tests/support/media_probe.cpp
    tests/support/synthetic_capture.cpp
    tests/support/synthetic_gpu_win.cpp
    tests/instance_tests.cpp
    tests/pipe_server_tests.cpp
    tests/addon_tests.cpp
    tests/cs2_data_tests.cpp
    tests/hud_edit_tests.cpp
    tests/display_id_tests.cpp
    tests/hud_layout_tests.cpp
    tests/panel_layout_tests.cpp
    tests/panel_process_tests.cpp
    tests/panel_registry_tests.cpp
    tests/addon_dev_tests.cpp
    tests/addon_pictures_tests.cpp
    tests/panel_stack_tests.cpp
    tests/panel_visibility_tests.cpp
    tests/panel_watch_tests.cpp
    tests/panel_window_tests.cpp
    tests/panel_buttons_tests.cpp
    tests/perf_feed_tests.cpp
    tests/perf_feed_win_tests.cpp
    tests/pool_timer_tests.cpp
    tests/process_watch_tests.cpp
    tests/engine_system_tests.cpp
    tests/events_tests.cpp
    tests/wake_event_tests.cpp
    tests/log_tests.cpp
    tests/exit_watchdog_tests.cpp
    tests/i18n_tests.cpp
    tests/crash_tests.cpp
    tests/cli_tests.cpp
    tests/flight_recorder_tests.cpp
    tests/crash_upload_tests.cpp
    tests/diagnostics_tests.cpp
    tests/addon_catalog_tests.cpp
    tests/zip_reader_tests.cpp
    tests/gpu_encode_tests.cpp
    tests/nv12_converter_tests.cpp
    tests/pipeline_gpu_tests.cpp
    tests/av1_mux_tests.cpp
    tests/hevc_mux_tests.cpp
    tests/frame_scaler_tests.cpp
    tests/memory_soak_gpu_tests.cpp
    tests/clip_player_tests.cpp
    tests/save_context_tests.cpp
    tests/save_tests.cpp
    tests/folders_win_tests.cpp
    tests/clip_tests.cpp
    tests/recording_tests.cpp
    tests/mux_tests.cpp
    tests/marker_tests.cpp
    tests/clip_file_tests.cpp
    tests/clip_ops_tests.cpp
    tests/derived_clip_tests.cpp
    tests/child_process_tests.cpp
    tests/clip_export_tests.cpp
    tests/clip_pictures_tests.cpp
    tests/desktop_tests.cpp
    tests/drives_tests.cpp
    tests/clip_ranges_tests.cpp
    tests/files_tests.cpp
    tests/json_tests.cpp
    tests/notice_log_tests.cpp
    tests/sha256_tests.cpp
    tests/shared_pipeline_gpu_tests.cpp
    tests/toasts_tests.cpp
    tests/update_tests.cpp
    tests/schema_tests.cpp
    tests/ring_tests.cpp
    tests/ring_storage_win_tests.cpp
    tests/config_tests.cpp
    tests/setup_tests.cpp
    tests/telemetry_tests.cpp
    tests/hotkey_spec_tests.cpp
    tests/hotkey_tests.cpp
    tests/http_tests.cpp
    tests/hotkey_win_tests.cpp
    tests/aac_bench_tests.cpp
    tests/audio_tracks_tests.cpp
    tests/audio_tests.cpp
    tests/audio_targets_tests.cpp
    tests/audio_format_tests.cpp
    tests/gpu_summary_tests.cpp
    tests/gputopo_tests.cpp
    tests/amf_encoder_tests.cpp
    tests/encoder_tests.cpp
    tests/qsv_encoder_tests.cpp
    tests/qsv_probe_tests.cpp
    tests/encoder_health_tests.cpp
    tests/encoder_health_child_tests.cpp
    tests/pacer_tests.cpp
    tests/pipeline_tests.cpp
    tests/supervisor_tests.cpp
    tests/encode_static_bench.cpp
    tests/reconfig_tests.cpp
    tests/engine_loop_tests.cpp
    tests/engine_pipe_tests.cpp
    tests/audio_hw_tests.cpp
    tests/capture_gpu_tests.cpp
    tests/window_target_tests.cpp
    tests/fullscreen_tests.cpp
    tests/fullscreen_win_tests.cpp
    tests/games_tests.cpp
    tests/game_library_win_tests.cpp
    tests/controller_tests.cpp
    tests/controller_win_tests.cpp
    tests/ui_tests.cpp
    tests/color_tests.cpp
    tests/controls_tests.cpp
    tests/motion_tests.cpp
    tests/frame_clock_tests.cpp
    tests/overlay_host_tests.cpp
    src/ombra-ui/fonts.rc)  # the UI tests render with the embedded fonts, as ombra-ui does
# The UI fonts (third_party/fonts): rc.exe finds RCDATA files on the include path, so the repo root
# goes on fonts.rc's, and the .ttf files are its dependencies.
set_source_files_properties(src/ombra-ui/fonts.rc PROPERTIES
    INCLUDE_DIRECTORIES "${CMAKE_CURRENT_SOURCE_DIR}"
    OBJECT_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/third_party/fonts/inter/Inter-Regular.ttf;${CMAKE_CURRENT_SOURCE_DIR}/third_party/fonts/inter/Inter-SemiBold.ttf;${CMAKE_CURRENT_SOURCE_DIR}/third_party/fonts/geist/Geist-Regular.ttf;${CMAKE_CURRENT_SOURCE_DIR}/third_party/fonts/geist/Geist-SemiBold.ttf")
set_source_files_properties(tests/ui_tests.cpp PROPERTIES COMPILE_OPTIONS /bigobj)  # more sections than an .obj holds by default
target_include_directories(ombra-tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/tests")
target_compile_definitions(ombra-tests PRIVATE
    OMBRA_TEST_FIXTURE_DIR=L"${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
target_link_libraries(ombra-tests PRIVATE ombra_core ombra_ui_core dbghelp)  # dbghelp: crash_tests reads the dumps
# The add-on the tests install (addon_tests.cpp); built beside ombra-tests.exe, never shipped.
# Built on the SDK (sdk/) alone, as C++17: the oldest standard the SDK promises.
add_executable(ombra-addon-stub WIN32 tests/support/addon_stub.cpp)
target_include_directories(ombra-addon-stub PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/sdk")
target_link_libraries(ombra-addon-stub PRIVATE ombra_common)  # d3d11, dxgi: the SDK's pragmas
set_target_properties(ombra-addon-stub PROPERTIES CXX_STANDARD 17)
add_dependencies(ombra-tests ombra-addon-stub)
# shell32 supplies SHGetKnownFolderPath (log.cpp: %LOCALAPPDATA%\Ombra\logs).
# WASAPI (mmdeviceapi.h/audioclient.h) is header-only COM; ole32 supplies CoCreateInstance /
# CoInitializeEx / CoTaskMemFree, no separate import lib for the audio interfaces themselves.
# mmdevapi supplies ActivateAudioInterfaceAsync (audio.cpp's process-loopback path,
# unlike the rest of WASAPI this one is a plain
# exported DLL function, not a COM interface reached via CoCreateInstance, so it does need an
# explicit import lib.
# mfplat supplies MFStartup/MFCreateMediaType/MFCreateSample/MFCreateMemoryBuffer; mfuuid supplies
# the MF_MT_*/MFMediaType_*/MFAudioFormat_* GUID definitions those calls reference.
# nvEncodeAPI64.dll is loaded with LoadLibrary at runtime — no import library on purpose.
# winmm supplies timeBeginPeriod/timeEndPeriod, the pacer's fallback path when the high-resolution
# waitable timer flag is not supported (pre-Windows 10 1803) -- pacer_timer_win.cpp.
# version supplies GetFileVersionInfoSizeW/GetFileVersionInfoW/VerQueryValueW — controller_win.cpp's
# per-game-folder name resolution.
# windowscodecs supplies WIC (screenshot_win.cpp's PNG encode/decode) -- an OS API,
# not a vendored PNG library, same posture as WASAPI/Media Foundation elsewhere in this list.
# advapi32 supplies ConvertStringSecurityDescriptorToSecurityDescriptorW (pipe.cpp's owner-only
# DACL).
# gdi32 supplies CreateDIBSection/CreateIconIndirect: tray.cpp renders the brand mark in the
# accent colour into the tray HICON.

# --- ui: spawned on demand, exits on close -----------------------------------------------------
# WIN32 (not console-subsystem): ombra-ui has a real top-level window, and a
# console-subsystem exe flashes a console momentarily on every launch (Explorer double-click, the
# tray's "Open Settings"). Entry point is wWinMain (main.cpp); --selftest still works from an
# interactive terminal (main.cpp's RunUi() comment explains why).
add_executable(ombra-ui WIN32
    src/ombra-ui/main.cpp
    src/ombra-ui/driver.cpp
    src/ombra-ui/driver_win.cpp
    src/ombra/paths.cpp
    src/ombra/paths_win.cpp
    src/ombra/last_resort.cpp
    src/ombra/last_resort_win.cpp
    src/ombra/notice_log.cpp
    src/ombra/log.cpp
    src/ombra/log_win.cpp
    src/ombra/crash.cpp
    src/ombra/flight_recorder.cpp
    src/ombra/diagnostics.cpp
    src/ombra/diagnostics_win.cpp
    src/ombra/sent_records.cpp
    src/ombra/zip_writer.cpp
    src/ombra/util.cpp
    src/ombra/pipe_io_win.cpp
    src/ombra/util_win.cpp
    src/ombra/files_win.cpp
    src/ombra/i18n.cpp
    src/ombra/i18n_win.cpp
    src/ombra/version.cpp
    src/ombra/json.cpp
    src/ombra/config.cpp
    src/ombra/config_win.cpp
    src/ombra/setup_plan.cpp
    src/ombra/hotkey_spec.cpp
    src/ombra/window_target.cpp
    src/ombra/window_target_win.cpp
    src/ombra/games.cpp
    src/ombra/display_id.cpp
    src/ombra/display_id_win.cpp
    src/ombra/hud_layout.cpp
    src/ombra/clip_edits.cpp
    src/ombra/clip_ranges.cpp
    src/ombra/clip_save_plan.cpp
    src/ombra/clip_ops.cpp
    src/ombra/clip_ops_win.cpp
    src/ombra/clip_file.cpp
    src/ombra/marker.cpp
    src/ombra/mux.cpp
    src/ombra/av1.cpp
    src/ombra/addon_path.cpp
    src/ombra/panel_layout.cpp
    src/ombra/panel_feed.cpp
    src/ombra/panel_visibility.cpp
    src/ombra/hevc.cpp
    src/ombra-ui/ombra-ui.rc
    src/ombra-ui/fonts.rc
    src/ombra-ui/sounds.rc
    src/ombra-ui/lang.rc)
# The translations (lang/*.po, ombra/i18n.h): found from the repo root like fonts.rc's fonts.
file(GLOB OMBRA_PO_FILES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/lang/*.po")
set_source_files_properties(src/ombra-ui/lang.rc PROPERTIES
    INCLUDE_DIRECTORIES "${CMAKE_CURRENT_SOURCE_DIR}"
    OBJECT_DEPENDS "${OMBRA_PO_FILES}")
# The toast sounds (scripts/toast-sounds.py): found from the repo root like fonts.rc's fonts.
set_source_files_properties(src/ombra-ui/sounds.rc PROPERTIES
    INCLUDE_DIRECTORIES "${CMAKE_CURRENT_SOURCE_DIR}"
    OBJECT_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/ombra-ui/toast_sounds.h;${CMAKE_CURRENT_SOURCE_DIR}/src/ombra-ui/sounds/toast-success.wav;${CMAKE_CURRENT_SOURCE_DIR}/src/ombra-ui/sounds/toast-problem.wav;${CMAKE_CURRENT_SOURCE_DIR}/src/ombra-ui/sounds/toast-neutral.wav")
target_link_libraries(ombra-ui PRIVATE ombra_ui_core dwmapi bcrypt)
add_dependencies(ombra-ui ombra_build_info)
# The generated icon (ombra/ombra.ico) for ombra-ui.rc; ombra gets this dir from ombra_core.
target_include_directories(ombra-ui PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/generated")
# bcrypt: util_win.cpp's RandomBytes.
# dwmapi: window_target_win.cpp's snapshot skips cloaked windows (DwmGetWindowAttribute).
# log.cpp: ombra-ui/main.cpp and pipe_client.cpp both call into Log:: directly.
# json.cpp is shared with ombra: the pipe protocol speaks the same JSON DOM
# config.json already uses, so ombra-ui's pipe client links the same module rather than a second
# hand-rolled parser.
# config.cpp: step 6's first-run flow needs ConfigDirW() (the first-run marker lives alongside
# config.json) and AllSettings() (--selftest's get_schema/get_config ground truth). Its only
# external dependency is SHGetKnownFolderPath, already covered by shell32 above.
# clip_file.cpp + mux.cpp + av1.cpp + hevc.cpp: the Clips screen's keyframe trim writes through the same muxer
# a save does.
# paths.cpp: the instance's pipe/mutex names and folders (OMBRA_HOME). Deliberately NOT linking
# src/ombra/pipe.cpp: ombra-ui is a pipe client, never a PipeServer.
