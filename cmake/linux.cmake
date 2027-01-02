# The Linux build, included by CMakeLists.txt instead of the Windows targets. So far: the code both
# systems share, and its tests. A file with a system half is listed with its _linux.cpp.
#   cmake -S . -B <build dir> -G Ninja && cmake --build <build dir> && <build dir>/ombra-tests

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

find_package(Threads REQUIRED)

add_library(ombra_common INTERFACE)
target_compile_definitions(ombra_common INTERFACE _GNU_SOURCE _FILE_OFFSET_BITS=64)
# A field left out of an initializer takes its default, on purpose.
target_compile_options(ombra_common INTERFACE -Wall -Wextra -Wno-missing-field-initializers)
target_include_directories(ombra_common INTERFACE
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party"
    "${CMAKE_CURRENT_BINARY_DIR}/generated")
target_link_libraries(ombra_common INTERFACE Threads::Threads)

# As in CMakeLists.txt: the version is known at configure time, the commit is read at every build.
set(OMBRA_PUBLISHER "Zyrecx" CACHE STRING "Publisher name")
set(OMBRA_SENTRY_DSN "" CACHE STRING "Sentry DSN for crash reports; release builds only")
configure_file(cmake/version_defs.h.in "${CMAKE_CURRENT_BINARY_DIR}/generated/ombra/version_defs.h" @ONLY)
set(OMBRA_BUILD_INFO "${CMAKE_CURRENT_BINARY_DIR}/generated/ombra/build_info.h")
add_custom_target(ombra_build_info
    COMMAND "${CMAKE_COMMAND}" -DSRC=${CMAKE_CURRENT_SOURCE_DIR} -DOUT=${OMBRA_BUILD_INFO}
            -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/build_info.cmake"
    BYPRODUCTS "${OMBRA_BUILD_INFO}"
    COMMENT "Reading the git commit"
    VERBATIM)

# GIO: the trash (clip_ops_linux.cpp), the desktop's portal (portal_linux.cpp), and GLib's SHA-256. FFmpeg: the sound encoder here, and in the UI playing clips and
# taking pictures from them; 7.1 is the first that reads an MP4's clean aperture.
find_package(PkgConfig REQUIRED)
pkg_check_modules(OMBRA_GIO REQUIRED IMPORTED_TARGET gio-2.0)
pkg_check_modules(OMBRA_PIPEWIRE REQUIRED IMPORTED_TARGET libpipewire-0.3>=1.0)  # the screen, and the UI's level meters
pkg_check_modules(OMBRA_CURL REQUIRED libcurl>=7.85)  # its headers: http_linux.cpp opens the library itself
pkg_check_modules(OMBRA_FFMPEG REQUIRED IMPORTED_TARGET libavformat>=61.7 libavcodec>=61.19 libswscale libswresample libavutil)
# The GPU without a window (gpu_linux.cpp), and the CPU encoder.
pkg_check_modules(OMBRA_GL REQUIRED IMPORTED_TARGET egl opengl)
pkg_check_modules(OMBRA_X264 REQUIRED IMPORTED_TARGET x264)
pkg_check_modules(OMBRA_VA REQUIRED IMPORTED_TARGET libva)
add_subdirectory(third_party/puff)  # unpacks add-on packages (zip_reader.cpp)
add_library(ombra_core STATIC
    src/ombra/aac_encoder_linux.cpp
    src/ombra/addon_catalog.cpp
    src/ombra/addon_dev.cpp
    src/ombra/addon_dev_linux.cpp
    src/ombra/addon_host.cpp
    src/ombra/addon_launch_linux.cpp
    src/ombra/addon_manifest.cpp
    src/ombra/addon_path.cpp
    src/ombra/addon_pictures.cpp
    src/ombra/audio_devices_linux.cpp
    src/ombra/audio_linux.cpp
    src/ombra/audio_targets.cpp
    src/ombra/audio_tracks.cpp
    src/ombra/av1.cpp
    src/ombra/capture_picker.cpp
    src/ombra/capture_picker_linux.cpp
    src/ombra/child_process.cpp
    src/ombra/child_process_linux.cpp
    src/ombra/clip.cpp
    src/ombra/clip_edits.cpp
    src/ombra/clip_file.cpp
    src/ombra/clip_ops.cpp
    src/ombra/clip_ops_linux.cpp
    src/ombra/clip_ranges.cpp
    src/ombra/clip_save_plan.cpp
    src/ombra/config.cpp
    src/ombra/config_linux.cpp
    src/ombra/controller.cpp
    src/ombra/controller_linux.cpp
    src/ombra/crash_linux.cpp
    src/ombra/crash_upload_linux.cpp
    src/ombra/cs2_data.cpp
    src/ombra/cs2_data_linux.cpp
    src/ombra/derived_clip.cpp
    src/ombra/derived_clip_linux.cpp
    src/ombra/diagnostics.cpp
    src/ombra/diagnostics_linux.cpp
    src/ombra/display_id.cpp
    src/ombra/display_id_linux.cpp
    src/ombra/encode_target.cpp
    src/ombra/encoder.cpp
    src/ombra/encoder_health.cpp
    src/ombra/engine.cpp
    src/ombra/export_command_linux.cpp
    src/ombra/engine_gpu_linux.cpp
    src/ombra/engine_loop_linux.cpp
    src/ombra/engine_pipe.cpp
    src/ombra/engine_pipe_linux.cpp
    src/ombra/engine_system_linux.cpp
    src/ombra/engine_window_linux.cpp
    src/ombra/events.cpp
    src/ombra/exit_watchdog.cpp
    src/ombra/files_linux.cpp
    src/ombra/flight_recorder.cpp
    src/ombra/frame_pass_export_linux.cpp
    src/ombra/frame_scaler_linux.cpp
    src/ombra/fullscreen.cpp
    src/ombra/fullscreen_linux.cpp
    src/ombra/game_library.cpp
    src/ombra/game_library_linux.cpp
    src/ombra/games.cpp
    src/ombra/gpu_linux.cpp
    src/ombra/gpu_summary.cpp
    src/ombra/gpus_linux.cpp
    src/ombra/gpuwatch_linux.cpp
    src/ombra/hevc.cpp
    src/ombra/hotkey_spec.cpp
    src/ombra/hotkeys.cpp
    src/ombra/http.cpp
    src/ombra/http_linux.cpp
    src/ombra/hud_layout.cpp
    src/ombra/i18n.cpp
    src/ombra/i18n_linux.cpp
    src/ombra/json.cpp
    src/ombra/last_resort.cpp
    src/ombra/last_resort_linux.cpp
    src/ombra/log.cpp
    src/ombra/log_linux.cpp
    src/ombra/loopback_stamps.cpp
    src/ombra/marker.cpp
    src/ombra/mux.cpp
    src/ombra/notice_log.cpp
    src/ombra/nv12_draw_linux.cpp
    src/ombra/nv12_readback_linux.cpp
    src/ombra/open_recording.cpp
    src/ombra/open_recording_linux.cpp
    src/ombra/pacer.cpp
    src/ombra/pacer_timer_linux.cpp
    src/ombra/panel_child_linux.cpp
    src/ombra/panel_feed.cpp
    src/ombra/panel_layout.cpp
    src/ombra/panel_process.cpp
    src/ombra/panel_registry.cpp
    src/ombra/panel_visibility.cpp
    src/ombra/panel_watch.cpp
    src/ombra/panel_watch_linux.cpp
    src/ombra/paths.cpp
    src/ombra/paths_linux.cpp
    src/ombra/perf_feed.cpp
    src/ombra/perf_feed_linux.cpp
    src/ombra/pipe.cpp
    src/ombra/pipe_io_linux.cpp
    src/ombra/pipe_link_linux.cpp
    src/ombra/cli.cpp
    src/ombra/cli_system_linux.cpp
    src/ombra/pool_timer_linux.cpp
    src/ombra/pipewire_capture_linux.cpp
    src/ombra/portal_linux.cpp
    src/ombra/proc_linux.cpp
    src/ombra/process_watch_linux.cpp
    src/ombra/reconfig.cpp
    src/ombra/reconfig_linux.cpp
    src/ombra/recording.cpp
    src/ombra/ring.cpp
    src/ombra/ring_storage_linux.cpp
    src/ombra/save.cpp
    src/ombra/save_context.cpp
    src/ombra/screencast_linux.cpp
    src/ombra/screenshot_linux.cpp
    src/ombra/sent_records.cpp
    src/ombra/setup_plan.cpp
    src/ombra/sha256.cpp
    src/ombra/sha256_linux.cpp
    src/ombra/supervisor.cpp
    src/ombra/supervisor_linux.cpp
    src/ombra/telemetry.cpp
    src/ombra/telemetry_linux.cpp
    src/ombra/tray_linux.cpp
    src/ombra/toasts.cpp
    src/ombra/ui_process_linux.cpp
    src/ombra/update.cpp
    src/ombra/update_linux.cpp
    src/ombra/util.cpp
    src/ombra/util_linux.cpp
    src/ombra/version.cpp
    src/ombra/nvenc.cpp
    src/ombra/nvenc11.cpp
    src/ombra/nvenc13.cpp
    src/ombra/nvenc_feed_linux.cpp
    src/ombra/vaapi_encoder_linux.cpp
    src/ombra/wake_event_linux.cpp
    src/ombra/window_target.cpp
    src/ombra/window_target_linux.cpp
    src/ombra/x264_encoder.cpp
    src/ombra/zip_reader.cpp
    src/ombra/zip_writer.cpp)
target_include_directories(ombra_core PRIVATE ${OMBRA_CURL_INCLUDE_DIRS})
target_link_libraries(ombra_core PUBLIC ombra_common PRIVATE puff PkgConfig::OMBRA_GIO PkgConfig::OMBRA_FFMPEG PkgConfig::OMBRA_VA
    PkgConfig::OMBRA_GL PkgConfig::OMBRA_PIPEWIRE PkgConfig::OMBRA_X264)
add_dependencies(ombra_core ombra_build_info)

# The controls and the drawing layer, on GTK 4 (4.20: the light or dark setting).
pkg_check_modules(OMBRA_GTK REQUIRED IMPORTED_TARGET gtk4>=4.20 librsvg-2.0 pangocairo pangofc fontconfig harfbuzz)
pkg_check_modules(OMBRA_LAYER_SHELL REQUIRED IMPORTED_TARGET gtk4-layer-shell-0)
pkg_check_modules(OMBRA_WAYLAND REQUIRED IMPORTED_TARGET wayland-client)
pkg_get_variable(OMBRA_WAYLAND_PROTOCOLS wayland-protocols pkgdatadir)
pkg_get_variable(OMBRA_WAYLAND_SCANNER wayland-scanner wayland_scanner)
enable_language(C)  # for what wayland-scanner writes
add_library(ombra_ui_core STATIC
    src/ombra-ui/addon_settings.cpp
    src/ombra-ui/addons_page.cpp
    src/ombra-ui/audio_levels.cpp
    src/ombra-ui/audio_levels_linux.cpp
    src/ombra-ui/clip_export.cpp
    src/ombra-ui/clip_export_linux.cpp
    src/ombra-ui/clip_mix.cpp
    src/ombra-ui/clip_pictures_linux.cpp
    src/ombra-ui/clip_player_linux.cpp
    src/ombra-ui/clip_sound_linux.cpp
    src/ombra-ui/clips_screen.cpp
    src/ombra-ui/clips_sidebar.cpp
    src/ombra-ui/cut_player.cpp
    src/ombra-ui/desktop.cpp
    src/ombra-ui/desktop_linux.cpp
    src/ombra-ui/desktop_panels_linux.cpp
    src/ombra-ui/draw_gpu_linux.cpp
    src/ombra-ui/drives.cpp
    src/ombra-ui/drives_linux.cpp
    src/ombra-ui/engine_child_linux.cpp
    src/ombra-ui/engine_events.cpp
    src/ombra-ui/hud_edit.cpp
    src/ombra-ui/hud_screen.cpp
    src/ombra-ui/machine_linux.cpp
    src/ombra-ui/notifications_panel.cpp
    src/ombra-ui/overlay_host.cpp
    src/ombra-ui/overlay_window_gtk.cpp
    src/ombra-ui/panel_board.cpp
    src/ombra-ui/panel_stack.cpp
    src/ombra-ui/pipe_client.cpp
    src/ombra-ui/screens.cpp
    src/ombra-ui/setup_screen.cpp
    src/ombra-ui/strip_thumbs.cpp
    src/ombra-ui/toast_card.cpp
    src/ombra-ui/ui/attached_panel.cpp
    src/ombra-ui/ui/canvas_gsk.cpp
    src/ombra-ui/ui/color.cpp
    src/ombra-ui/ui/containers.cpp
    src/ombra-ui/ui/controls.cpp
    src/ombra-ui/ui/disk_location.cpp
    src/ombra-ui/ui/draw_probe.cpp
    src/ombra-ui/ui/file_icon.cpp
    src/ombra-ui/ui/file_icon_linux.cpp
    src/ombra-ui/ui/flex.cpp
    src/ombra-ui/ui/fonts.cpp
    src/ombra-ui/ui/motion.cpp
    src/ombra-ui/ui/navigation.cpp
    src/ombra-ui/ui/notes_sheet.cpp
    src/ombra-ui/ui/panel_view.cpp
    src/ombra-ui/ui/picture_box.cpp
    src/ombra-ui/ui/png_linux.cpp
    src/ombra-ui/ui/system_linux.cpp
    src/ombra-ui/ui/theme.cpp
    src/ombra-ui/ui/widget.cpp)
# gtk4-layer-shell first: it steps in only when it is loaded before Wayland's own library.
target_link_libraries(ombra_ui_core PUBLIC ombra_core PkgConfig::OMBRA_LAYER_SHELL PkgConfig::OMBRA_GTK
    PRIVATE PkgConfig::OMBRA_FFMPEG PkgConfig::OMBRA_PIPEWIRE PkgConfig::OMBRA_WAYLAND)

# Which GPU the desktop draws on (draw_gpu_linux.cpp).
set(OMBRA_DMABUF_XML "${OMBRA_WAYLAND_PROTOCOLS}/stable/linux-dmabuf/linux-dmabuf-v1.xml")
set(OMBRA_PROTOCOLS "${CMAKE_CURRENT_BINARY_DIR}/protocols")
file(MAKE_DIRECTORY "${OMBRA_PROTOCOLS}")
add_custom_command(
    OUTPUT "${OMBRA_PROTOCOLS}/linux-dmabuf-v1-client-protocol.h" "${OMBRA_PROTOCOLS}/linux-dmabuf-v1.c"
    COMMAND "${OMBRA_WAYLAND_SCANNER}" client-header "${OMBRA_DMABUF_XML}" "${OMBRA_PROTOCOLS}/linux-dmabuf-v1-client-protocol.h"
    COMMAND "${OMBRA_WAYLAND_SCANNER}" private-code "${OMBRA_DMABUF_XML}" "${OMBRA_PROTOCOLS}/linux-dmabuf-v1.c"
    DEPENDS "${OMBRA_DMABUF_XML}"
    VERBATIM)
target_sources(ombra_ui_core PRIVATE
    "${OMBRA_PROTOCOLS}/linux-dmabuf-v1-client-protocol.h" "${OMBRA_PROTOCOLS}/linux-dmabuf-v1.c")
target_include_directories(ombra_ui_core PRIVATE "${OMBRA_PROTOCOLS}")

# What comes with the program, where one run from the build folder looks for it (ProgramFile, paths.h).
file(CREATE_LINK "${CMAKE_CURRENT_SOURCE_DIR}/lang" "${CMAKE_CURRENT_BINARY_DIR}/lang" SYMBOLIC)
file(CREATE_LINK "${CMAKE_CURRENT_SOURCE_DIR}/third_party/fonts" "${CMAKE_CURRENT_BINARY_DIR}/fonts" SYMBOLIC)

add_executable(ombra-ui
    src/ombra-ui/main_linux.cpp
    src/ombra-ui/driver.cpp
    src/ombra-ui/driver_linux.cpp)
target_link_libraries(ombra-ui PRIVATE ombra_ui_core)

add_executable(ombra src/ombra/main_linux.cpp)
target_link_libraries(ombra PRIVATE ombra_core)

add_executable(ombra-tests
    tests/main_linux.cpp
    tests/support/audio_analysis.cpp
    tests/support/av1_fixture.cpp
    tests/support/cs2_fixture.cpp
    tests/support/cs2_fixture_linux.cpp
    tests/support/file_blocks_linux.cpp
    tests/support/h264_fixture.cpp
    tests/support/hevc_fixture.cpp
    tests/support/media_probe.cpp
    tests/support/process_linux.cpp
    tests/support/raw_pipe_linux.cpp
    tests/support/synthetic_capture.cpp
    tests/support/synthetic_gpu_linux.cpp
    tests/support/test_env_linux.cpp
    tests/aac_bench_tests.cpp
    tests/addon_catalog_tests.cpp
    tests/addon_dev_tests.cpp
    tests/addon_host_linux_tests.cpp
    tests/addon_pictures_tests.cpp
    tests/audio_levels_linux_tests.cpp
    tests/audio_targets_tests.cpp
    tests/audio_tests.cpp
    tests/audio_tracks_tests.cpp
    tests/canvas_gsk_tests.cpp
    tests/child_process_tests.cpp
    tests/clip_export_tests.cpp
    tests/clip_ops_tests.cpp
    tests/clip_pictures_tests.cpp
    tests/clip_player_linux_tests.cpp
    tests/clip_ranges_tests.cpp
    tests/clip_tests.cpp
    tests/config_linux_tests.cpp
    tests/config_tests.cpp
    tests/controller_tests.cpp
    tests/cs2_data_tests.cpp
    tests/derived_clip_tests.cpp
    tests/desktop_linux_tests.cpp
    tests/desktop_tests.cpp
    tests/diagnostics_linux_tests.cpp
    tests/draw_gpu_linux_tests.cpp
    tests/drives_linux_tests.cpp
    tests/drives_tests.cpp
    tests/encoder_health_tests.cpp
    tests/encoder_tests.cpp
    tests/engine_linux_tests.cpp
    tests/engine_loop_tests.cpp
    tests/engine_pipe_linux_tests.cpp
    tests/engine_pipe_tests.cpp
    tests/engine_system_tests.cpp
    tests/events_tests.cpp
    tests/exit_watchdog_tests.cpp
    tests/files_tests.cpp
    tests/flight_recorder_tests.cpp
    tests/fullscreen_tests.cpp
    tests/game_library_linux_tests.cpp
    tests/games_tests.cpp
    tests/gpu_linux_tests.cpp
    tests/gpus_linux_tests.cpp
    tests/gpu_encoders_linux_tests.cpp
    tests/gpu_summary_tests.cpp
    tests/hotkey_spec_tests.cpp
    tests/hotkey_tests.cpp
    tests/http_tests.cpp
    tests/hud_layout_tests.cpp
    tests/i18n_linux_tests.cpp
    tests/i18n_tests.cpp
    tests/json_tests.cpp
    tests/last_resort_linux_tests.cpp
    tests/log_tests.cpp
    tests/marker_tests.cpp
    tests/mux_tests.cpp
    tests/notice_log_tests.cpp
    tests/overlay_window_gtk_tests.cpp
    tests/pacer_tests.cpp
    tests/panel_layout_tests.cpp
    tests/panel_registry_tests.cpp
    tests/panel_stack_tests.cpp
    tests/panel_visibility_tests.cpp
    tests/panel_watch_tests.cpp
    tests/panel_window_tests.cpp
    tests/overlay_host_tests.cpp
    tests/paths_linux_tests.cpp
    tests/perf_feed_tests.cpp
    tests/pipe_client_linux_tests.cpp
    tests/pipe_server_tests.cpp
    tests/pipeline_tests.cpp
    tests/pipewire_capture_linux_tests.cpp
    tests/support/pipewire_linux.cpp
    tests/pool_timer_tests.cpp
    tests/process_watch_tests.cpp
    tests/reconfig_tests.cpp
    tests/recording_tests.cpp
    tests/ring_storage_linux_tests.cpp
    tests/screencast_linux_tests.cpp
    tests/support/fake_portal_linux.cpp
    tests/ring_tests.cpp
    tests/save_context_tests.cpp
    tests/save_tests.cpp
    tests/setup_tests.cpp
    tests/sha256_tests.cpp
    tests/shared_pipeline_gpu_tests.cpp
    tests/supervisor_tests.cpp
    tests/telemetry_tests.cpp
    tests/toasts_tests.cpp
    tests/update_tests.cpp
    tests/ui_linux_tests.cpp
    tests/wake_event_tests.cpp
    tests/window_target_tests.cpp
    tests/zip_reader_tests.cpp)
target_include_directories(ombra-tests PRIVATE tests)
target_compile_definitions(ombra-tests PRIVATE
    OMBRA_TEST_FIXTURE_DIR=L"${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
target_link_libraries(ombra-tests PRIVATE ombra_ui_core PkgConfig::OMBRA_PIPEWIRE)
add_dependencies(ombra-tests ombra)  # engine_linux_tests.cpp starts it
