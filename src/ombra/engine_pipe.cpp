// HandlePipeRequest: every request type the engine answers over \\.\pipe\OmbraEngine.

#include "ombra/engine_pipe.h"
#include "ombra/addon_catalog.h"
#include "ombra/addon_host.h"
#include "ombra/i18n.h"
#include "ombra/brand.h"

#include "ombra/audio.h"
#include "ombra/capture.h"
#include "ombra/capturebench.h"
#include "ombra/clip.h"
#include "ombra/conditions.h"
#include "ombra/displays_down.h"
#include "ombra/config.h"
#include "ombra/crash.h"
#include "ombra/crash_upload.h"
#include "ombra/controller.h"
#include "ombra/die.h"
#include "ombra/amf_probe.h"
#include "ombra/encode_target.h"
#include "ombra/encoder.h"
#include "ombra/gputopo.h"
#include "ombra/hotkeys.h"
#include "ombra/json.h"
#include "ombra/last_resort.h"
#include "ombra/log.h"
#include "ombra/mux.h"
#include "ombra/pacer.h"
#include "ombra/paths.h"
#include "ombra/audio_tracks.h"
#include "ombra/pipe.h"
#include "ombra/resource.h"
#include "ombra/tray.h"
#include "ombra/update.h"
#include "ombra/version.h"
#include "ombra/protocol.h"
#include "ombra/screenshot.h"
#include "ombra/ring.h"
#include "ombra/supervisor.h"
#include "ombra/reconfig.h"
#include "ombra/recording.h"
#include "ombra/save.h"
#include "ombra/util.h"
#include "ombra/telemetry.h"

#include <winrt/base.h>
#include <winrt/Windows.Foundation.h>

#include <knownfolders.h>
#include <psapi.h>
#include <shellapi.h>
#include <shlobj.h>
#include <tlhelp32.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <filesystem>
#include <functional>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwctype>
#include <deque>
#include <span>
#include <fstream>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace ombra {

namespace {

// One preview grab for capture_*_thumbnail, written to `final_path` (paths.h's MonitorThumbPath/
// WindowThumbPath) through a temp file and a rename: the UI decodes that file at page build without
// asking, so it must never see a half-written PNG. A failed grab leaves the previous file in place;
// a stale preview beats a placeholder.
JsonValue WriteThumbnailReply(const std::wstring& final_path,
                              const std::function<ThumbnailResult(const std::wstring&)>& grab,
                              const std::string& what) {
    JsonValue resp = JsonValue::MakeObject();
    const std::wstring tmp_path = final_path + L".tmp";
    std::string error;
    ThumbnailResult tr;
    if (final_path.empty()) {
        error = "could not resolve thumbs directory";
    } else if (!EnsureParentDir(final_path)) {
        error = "could not create thumbs directory";
    } else {
        ComInit com;  // the ServeClient thread running this never initializes COM
        tr = grab(tmp_path);
        if (!tr.ok) {
            error = tr.error;
        } else if (!MoveFileExW(tmp_path.c_str(), final_path.c_str(), MOVEFILE_REPLACE_EXISTING)) {
            error = "rename failed, err=" + std::to_string(GetLastError());
        }
    }
    if (!error.empty()) {
        DeleteFileW(tmp_path.c_str());
        Log::Warn("%s thumbnail failed: %s", what.c_str(), error.c_str());
        resp.Set("ok", JsonValue::MakeBool(false));
        resp.Set("error", JsonValue::MakeStr(error));
        return resp;
    }
    resp.Set("ok", JsonValue::MakeBool(true));
    resp.Set("path", JsonValue::MakeStr(NarrowUtf8(final_path)));
    resp.Set("width", JsonValue::MakeNum(static_cast<double>(tr.width)));
    resp.Set("height", JsonValue::MakeNum(static_cast<double>(tr.height)));
    return resp;
}

// The audio "Add app" picker (list_processes pipe query, main.cpp's HandlePipeRequest). Distinct
// process image names currently running, so the Settings UI can offer them as a picker instead of
// a free-text field -- deduped by name, since per-app audio targets match by exe name, not pid.
//
// Filtered to processes that own at least one capturable top-level window (the same universe
// EnumerateCapturableWindows offers for the window-target picker), not every process in the
// Toolhelp32 snapshot -- a raw snapshot is mostly services/background processes (svchost.exe and
// friends) that game-mode's foreground detection could never mistake for a game in the first
// place, so listing them just makes the real, pickable entries hard to find.
std::vector<std::pair<std::string, std::string>> ListRunningProcessesUtf8() {
    std::vector<std::pair<std::string, std::string>> out;  // {name, full path}

    std::set<std::wstring> windowed_names_lower;
    for (const WindowInfo& w : EnumerateCapturableWindows()) {
        if (w.process.empty()) continue;
        std::wstring name_lower = WideFromUtf8(w.process);
        for (auto& c : name_lower) c = static_cast<wchar_t>(towlower(c));
        windowed_names_lower.insert(std::move(name_lower));
    }

    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return out;

    std::set<std::wstring> seen_lower;
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    if (Process32FirstW(snap, &pe)) {
        do {
            if (pe.th32ProcessID == 0 || pe.th32ProcessID == 4) continue;  // System Idle / System
            std::wstring name = pe.szExeFile;
            std::wstring name_lower = name;
            for (auto& c : name_lower) c = static_cast<wchar_t>(towlower(c));
            if (name_lower == L"" OMBRA_ENGINE_EXE || name_lower == L"" OMBRA_UI_EXE) continue;
            if (!windowed_names_lower.count(name_lower)) continue;
            if (!seen_lower.insert(name_lower).second) continue;

            out.emplace_back(NarrowUtf8(name), NarrowUtf8(ProcessImagePath(pe.th32ProcessID)));
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    std::sort(out.begin(), out.end());
    return out;
}

}  // namespace

namespace {
std::atomic<const char*> g_self_restart_reason{nullptr};  // string literals
}  // namespace

const char* SelfRestartReason() { return g_self_restart_reason.load(); }

// A documented gap ("no live-rebuild path for capture.monitors -- the pipelines
// vector is built once in wmain") is deliberately not closed by making that vector mutable at
// runtime: the same area of this codebase already produced one real concurrent-access crash (a
// concurrent audio-ring pin) once pipelines started being touched from more than one
// thread. A full self-restart is the safe alternative --
// relaunch a fresh ombra.exe (which re-reads config.json, including the just-persisted
// capture.monitors), then shut this instance down through the exact same path Ctrl+C/tray-Exit
// already use, so nothing about shutdown itself is new or under-tested.
bool EngineSelfRestart(const char* reason) {
    // Once per process: a config change and an encoder-leak restart (or two pipelines) arriving
    // together would otherwise spawn two successors racing for the single-instance mutex.
    // A failed attempt clears it, so a later one can still restart.
    static std::atomic<bool> started{false};
    if (started.exchange(true)) return false;
    // Without the pump loop nothing would take the WM_QUIT below, leaving the successor to lose the
    // instance lock. The pipe path only exists once the loop does; the encoder-leak path may not.
    const DWORD pump = g_pump_thread_id_for_ctrl_handler.load();
    if (pump == 0) {
        Log::Warn("EngineSelfRestart: no message loop yet -- not restarting (%s)", reason);
        started = false;
        return false;
    }
    wchar_t exe_path[MAX_PATH]{};
    if (GetModuleFileNameW(nullptr, exe_path, MAX_PATH) == 0) {
        Log::Warn("EngineSelfRestart: GetModuleFileNameW failed (%lu) -- not restarting", GetLastError());
        started = false;
        return false;
    }
    STARTUPINFOW si = { sizeof(si) };
    PROCESS_INFORMATION pi = {};
    // The new process's AcquireEngineInstanceLock() retries for a few seconds (wmain) precisely so
    // it can win the named mutex once this instance actually releases it during shutdown below --
    // spawn first, then quit, not the other way around, so there's a live successor as early as
    // possible.
    // The successor waits for this process to exit before taking the lock (wmain): shutdown finishes
    // running saves and closes encoders first, which has no useful upper bound. Its own copy of the
    // environment carries our pid, so no other child spawned meanwhile sees it.
    std::wstring env;
    if (wchar_t* block = GetEnvironmentStringsW()) {
        const std::wstring_view key = kSelfRestartEnv;
        for (const wchar_t* var = block; *var; var += wcslen(var) + 1) {
            const std::wstring_view v = var;
            if (v.size() > key.size() && v[key.size()] == L'=' &&
                CompareStringOrdinal(v.data(), int(key.size()), key.data(), int(key.size()), TRUE) == CSTR_EQUAL)
                continue;
            env.append(v).push_back(L'\0');
        }
        FreeEnvironmentStringsW(block);
    }
    env.append(kSelfRestartEnv).append(L"=").append(std::to_wstring(GetCurrentProcessId())).push_back(L'\0');
    env.push_back(L'\0');
    const BOOL spawned = CreateProcessW(exe_path, nullptr, nullptr, nullptr, FALSE,
                                        CREATE_NEW_CONSOLE | CREATE_UNICODE_ENVIRONMENT, env.data(), nullptr, &si, &pi);
    const DWORD spawn_error = GetLastError();
    if (spawned) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    } else {
        Log::Warn("EngineSelfRestart: CreateProcessW failed (%lu) -- not restarting", spawn_error);
        started = false;
        return false;
    }
    Log::Info("engine self-restart: %s", reason);
    Telemetry::Event("self_restart", "reason=%s", reason);
    g_self_restart_reason = reason;  // before the quit: the exit reads it
    PostThreadMessage(pump, WM_QUIT, 0, 0);
    return true;
}

// The live hotkeys, for EngineWndProc (notify/lease messages) and the pipe handler (set_config,
// hotkeys_suspend, get_status). Null outside the resident engine. Same single-instance reasoning as
// g_tray_for_wndproc below.
std::atomic<HotkeyRegistry*> g_hotkeys_for_engine{nullptr};

// The Games list (game_library.h), for the pipe handler (set_config games.list, list_games,
// list_windows' is_game). Null outside the resident engine and before wmain builds it.
std::atomic<GameLibrary*> g_games_for_engine{nullptr};

std::map<std::string, std::string> HotkeySpecsFromConfig(const Config& cfg) {
    return {{"hotkeys.save_replay", cfg.hotkeys_save_replay},
            {"hotkeys.screenshot", cfg.hotkeys_screenshot},
            {"hotkeys.toggle_buffer", cfg.hotkeys_toggle_buffer},
            {"hotkeys.toggle_record", cfg.hotkeys_toggle_record},
            {"hotkeys.bookmark", cfg.hotkeys_bookmark},
            {"hotkeys.overlay", cfg.hotkeys_overlay}};
}

// Ctrl+C/Ctrl+Break/console-close all need to unblock GetMessage on the pump thread the same way
// the tray's "Exit" eventually will (DestroyWindow -> WM_DESTROY -> PostQuitMessage) — a console
// control handler runs on its own OS-created thread, not the pump thread, so it can only post into
// the pump thread's queue, not call PostQuitMessage directly (that only affects the calling
// thread's own queue, same reason the pre-existing timedtest timeout thread already used
// PostThreadMessage instead). Only meaningful for the resident mode (timedtest has its own timeout
// thread); left registered afterward is harmless since resident mode does not return except at
// process exit. Atomic: the console handler thread and pipe worker threads (the shutdown request)
// read it while the pump thread sets it.
std::atomic<DWORD> g_pump_thread_id_for_ctrl_handler{0};

// Runs on a detached thread started right after CreateProcessW spawns capturebench (main.cpp's
// set_config handler) — waits for it to exit, reads back the JSON result file it wrote, and
// updates ctx for the next get_status poll to report. Detached rather than joined: this thread
// only touches ctx's own atomic/mutex-guarded state and a HANDLE it exclusively owns, so letting
// the OS tear it down at process exit (same as every other thread here) loses nothing.
void WaitForAutotuneCompletion(AutotuneContext* ctx) {
    WaitForSingleObject(ctx->process, INFINITE);
    DWORD exit_code = 1;
    const bool completed = GetExitCodeProcess(ctx->process, &exit_code) && exit_code == 0;
    CloseHandle(ctx->process);
    ctx->process = nullptr;

    JsonValue result;
    bool ok = false;
    const std::wstring path = AutotuneResultFilePath();
    // A refused/failed run may leave the previous run's JSON behind. It is not fresh advice.
    if (completed && !path.empty()) {
        std::ifstream in(path, std::ios::binary);
        if (in) {
            std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            try {
                result = ParseJson(text);
                ok = result.type == JsonValue::Type::Object;
            } catch (const std::string& err) {
                Log::Warn("autotune: result file parse failed: %s", err.c_str());
            }
        }
    }
    if (!ok) {
        result = JsonValue::MakeObject();
        result.Set("reason", JsonValue::MakeStr(completed
            ? "capturebench exited without a readable result file"
            : "capturebench failed or was refused; no recommendation is available"));
    }

    {
        std::lock_guard<std::mutex> lock(ctx->result_mutex);
        ctx->last_result = std::move(result);
    }
    // The last touch of ctx, after the unlock: shutdown waits on this state and then destroys ctx,
    // so publishing it with the mutex still held would unlock a destroyed mutex.
    ctx->state.store(ok ? AutotuneContext::State::Done : AutotuneContext::State::Failed,
                      std::memory_order_release);
}

// The tray tooltip says whether the Instant Replay switch is on, not whether a frame is being
// recorded this second: with Only in games or One window the buffer waits, switched on.
std::wstring TrayTooltip(bool enabled) {
    return Tr(enabled ? L"" OMBRA_PRODUCT_NAME " — Instant Replay on" : L"" OMBRA_PRODUCT_NAME " — Instant Replay off");
}

ScreenshotPaths ScreenshotPathsFor(const std::wstring& root, const std::wstring& fallback_root,
                                   const std::wstring& game_name, bool per_game_folders, int n) {
    std::wstring name = FormatFilename("{game} {date} {time}{monitor_suffix}.png", game_name, L"");
    if (per_game_folders && !game_name.empty()) name = game_name + L"\\" + name;
    return {ScreenshotPathIn(root, name, n),
            fallback_root.empty() ? std::wstring() : ScreenshotPathIn(fallback_root, name, n), name, n};
}

std::wstring ScreenshotPathIn(const std::wstring& folder, const std::wstring& name, int n) {
    std::wstring full = folder + L"\\" + name;
    if (GetFileAttributesW(full.c_str()) != INVALID_FILE_ATTRIBUTES) {
        size_t dot = full.rfind(L'.');
        std::wstring base = (dot == std::wstring::npos) ? full : full.substr(0, dot);
        std::wstring ext = (dot == std::wstring::npos) ? L"" : full.substr(dot);
        wchar_t suffixed[MAX_PATH];
        swprintf_s(suffixed, L"%s_%03d%s", base.c_str(), n, ext.c_str());
        full = suffixed;
    }
    return full;
}

void ScreenshotWorkerLoop(ScreenshotContext* ctx) {
    ComInit com;
    const auto notify = [ctx](const wchar_t* event, const LastResort& last_resort = {}) {
        if (ctx->notify) ctx->notify(event, last_resort);
    };
    while (true) {
        std::unique_lock<std::mutex> lock(ctx->job_mutex);
        ctx->job_cv.wait(lock, [&] {
            return ctx->job_ready || !ctx->running.load(std::memory_order_acquire);
        });
        if (!ctx->job_ready) break;
        const ScreenshotPaths  paths     = std::move(ctx->job_paths);
        const std::wstring&    wanted    = paths.path;
        const uint32_t         width     = ctx->job_width;
        const uint32_t         height    = ctx->job_height;
        const uint32_t         row_pitch = ctx->job_row_pitch;
        std::vector<uint8_t>   bgra      = std::move(ctx->job_bgra);
        ctx->job_ready = false;
        lock.unlock();

        if (bgra.empty()) {
            Log::Error("screenshot: the GPU refused the readback (device reset?) -- nothing written");
            notify(L"shot_failed");
            continue;
        }
        // The raw pixels bound the PNG closely enough: only room for the file matters here.
        std::wstring path = PickWritablePath(wanted, paths.fallback, bgra.size());
        LastResort   last_resort;
        if (path.empty() && !paths.name.empty() && ctx->last_resorts) {
            const FolderRefusal reason = RefusalOf(CheckFolder(wanted, bgra.size()));
            for (const std::wstring& dir : ctx->last_resorts(bgra.size())) {
                const std::wstring there = ScreenshotPathIn(dir, paths.name, paths.n);
                if (!FolderTakesFile(there, bgra.size())) continue;
                path        = there;
                last_resort = {dir, reason};
                break;
            }
        }
        if (path.empty()) {
            Log::Error("screenshot: \"%ls\" can't take it (drive missing, disk full or read-only); not saved",
                       wanted.c_str());
            std::printf("\n  screenshot     FAILED — could not write to \"%ls\"\n", wanted.c_str());
            notify(L"shot_failed");
            continue;
        }
        if (path != wanted)
            Log::Warn("screenshot: \"%ls\" can't take it (drive missing, disk full or read-only); writing \"%ls\"",
                      wanted.c_str(), path.c_str());
        const bool ok = WriteBgraPng(path, width, height, row_pitch, bgra);
        if (!ok) Log::Error("screenshot: could not write \"%ls\"", path.c_str());
        std::printf("\n  screenshot     %s\n", ok ? "ok" : "FAILED — could not write PNG");
        std::wprintf(L"  output         %s\n\n", path.c_str());
        if (ok) notify(path != wanted ? L"shot_elsewhere" : L"shot_saved", last_resort);
        else notify(L"shot_failed");
    }
}

void RequestScreenshot(ScreenshotContext* ctx, PipelineSupervisor* supervisor,
                        BufferController* controller, const std::string& output_root,
                        bool per_game_folders, const std::wstring& out_path) {
    if (!supervisor->Armed()) {
        Log::Info("hotkeys.screenshot: pressed while the pipeline is disarmed — nothing to "
                  "capture, press dropped");
        return;
    }
    ScreenshotPaths paths;
    paths.path  = out_path;
    const int n = ctx->shot_count.fetch_add(1);
    if (out_path == L"out\\ombra_shot.png") {
        const std::wstring game_name = (controller) ? controller->CurrentGameFolder() : L"";
        paths = ScreenshotPathsFor(ResolveOutputRoot(output_root), ctx->fallback_root, game_name,
                                   per_game_folders, n);
    }
    {
        std::lock_guard<std::mutex> lock(ctx->request_mutex);
        ctx->pending_paths = std::move(paths);
    }
    ctx->requested.store(true, std::memory_order_release);
}

// The sources the engine records, in capture (and hub) order: SelectActiveAudioSources minus any
// kind this build can't capture.
std::vector<AudioSourceSpec> RecordableAudioSources(const std::vector<AudioSourceSpec>& configured,
                                                    bool per_app_mode) {
    std::vector<AudioSourceSpec> out;
    for (const auto& spec : SelectActiveAudioSources(configured, per_app_mode)) {
        if (spec.kind != "output_loopback" && spec.kind != "input") {
            Log::Warn("audio source \"%s\": unrecognized kind \"%s\", skipping", spec.id.c_str(), spec.kind.c_str());
            continue;
        }
        out.push_back(spec);
    }
    return out;
}

std::vector<AudioTrackSource> TrackSourcesFrom(const std::vector<AudioSourceSpec>& specs) {
    std::vector<AudioTrackSource> out;
    for (const auto& spec : specs)
        out.push_back({AudioTrackName(spec), spec.group_id, spec.gain_db,
                       spec.kind == "input" ? AudioTrackSource::kAudibleInput : AudioTrackSource::kAudibleLoopback,
                       spec.id});
    return out;
}

// capture.framerate as a pipeline runs it: 0 ("match display") becomes `device`'s refresh rate.
uint32_t EngineFps(const Config& cfg, const std::string& device) {
    return static_cast<uint32_t>(ResolveFramerate(cfg.capture_framerate, DisplayRefreshHz(device)));
}

namespace {

// One request against the engine: HandlePipeRequest's arguments, and one member per request type.
// The members carry the parameter names, so each handler reads like the function body it was.
struct PipeRequest {
    const JsonValue&                                     req;
    Config&                                              cfg;
    PipelineSupervisor&                                  supervisor;
    BufferController&                                    controller;
    SaveContext&                                         save_ctx;
    const StartupGpuSummary&                             gpu_summary;
    Tray*                                                tray;
    ScreenshotContext*                                   screenshot_ctx;
    AutotuneContext*                                     autotune_ctx;
    const std::vector<std::unique_ptr<MonitorPipeline>>* all_pipelines;
    RawConfigMap*                                        raw_store;
    MemoryLayout*                                        memory;
    AudioSourceControl*                                  audio_sources;
    const StartSaveFeedback&                             save_feedback;
    const PipeApi*                                       api;
    const PipeCaller*                                    caller;
    // Held already when the command's table entry says so; save_now releases it before waiting.
    std::unique_lock<std::mutex>&                        config_lock;

    JsonValue OnShutdown();
    JsonValue OnHotkeysSuspend();
    JsonValue OnGetSchema();
    JsonValue OnGetConfig();
    JsonValue OnSetConfig();
    JsonValue OnGetStatus();
    JsonValue OnApiStatus();
    JsonValue OnApiClip();
    JsonValue OnApiClipRelease();
    JsonValue OnApiMarker();
    JsonValue OnApiRecordStart();
    JsonValue OnApiRecordStop();
    std::vector<SaveContext*> Contexts() const;  // every monitor's, as a save takes them
    JsonValue OnApiReplay();
    JsonValue OnApiExit();
    JsonValue OnSaveNow();
    JsonValue OnScreenshot();
    JsonValue OnSetArmed();
    JsonValue OnMyRecordStart();
    JsonValue OnMyRecordStop();
    JsonValue OnStopAppRecording();
    JsonValue OnPreviewConfig();
    JsonValue OnNotify();
    JsonValue OnListMonitors();
    JsonValue OnListWindows();
    JsonValue OnCaptureWindowThumbnail();
    JsonValue OnCaptureMonitorThumbnail();
    JsonValue OnListGames();
    JsonValue OnListProcesses();
    JsonValue OnListAudioDevices();
    JsonValue OnAudioStatus();
    JsonValue OnListAudioSessions();
    JsonValue OnUpdateStatus();
    JsonValue OnUpdateCheck();
    JsonValue OnUploadSoon();
    JsonValue OnCheckFolder();
    JsonValue OnAddonRun();
    JsonValue OnAddonRuns();
    JsonValue OnAddonClipActions();
    JsonValue OnAddonList();
    JsonValue OnAddonPanels();
    JsonValue OnPanelsHold();
    JsonValue OnPanelPress();
    JsonValue OnAddonSetEnabled();
    JsonValue OnAddonUnlink();
    JsonValue OnAddonSetUpdates();
    JsonValue OnAddonCheckUpdates();
    JsonValue OnAddonInstallOffer();
    JsonValue OnAddonInstall();
    JsonValue OnAddonInstallDrop();
    JsonValue OnAddonCatalog();
    JsonValue OnAddonFetchCancel();
    JsonValue OnAddonLink();
    JsonValue OnAddonListRemove();
    JsonValue OnAddonUninstall();
    JsonValue OnAddonCancel();
    JsonValue OnApiClipRead();
    JsonValue OnApiClipWrite();
    JsonValue OnApiClipWriteFinish();
    JsonValue OnApiFramePass();
    JsonValue OnApiProgress();
    JsonValue OnApiLog();
    JsonValue OnApiFail();
    JsonValue OnApiCs2Data();
    JsonValue OnApiNumbers();
    JsonValue OnApiPanel();
    JsonValue OnApiPicture();
    JsonValue OnApiAddonDev();
    JsonValue OnApiAddonDevRun();
    JsonValue OnApiAddonDevStatus();
    JsonValue OnApiAddonDevCancel();
    JsonValue OnUpdateInstall();
    JsonValue OnUntickFullscreenFlag();
};

}  // namespace

// Same exit path as tray Exit and Ctrl+C. False while the resident message loop isn't running
// (its thread id is zero until then, and always in harnesses that call the handlers directly).
bool QuitMessageLoop() {
    const DWORD pump_tid = g_pump_thread_id_for_ctrl_handler.load();
    if (pump_tid == 0 || !PostThreadMessage(pump_tid, WM_QUIT, 0, 0)) return false;
    Telemetry::Event("shutdown_request", "source=pipe");
    return true;
}

JsonValue PipeRequest::OnShutdown() {
    JsonValue resp = JsonValue::MakeObject();
    if (!QuitMessageLoop()) {
        resp.Set("ok", JsonValue::MakeBool(false));
        resp.Set("error", JsonValue::MakeStr("the engine's message loop isn't running"));
    }
    return resp;
}

JsonValue PipeRequest::OnHotkeysSuspend() {
    // Settings' key-capture control, while it listens for a new combo. A lease: the UI renews
    // it every few seconds and it lapses on its own (HotkeyRegistry::kSuspendLeaseMs).
    JsonValue resp = JsonValue::MakeObject();
    const JsonValue* on = req.Find("suspend");
    HotkeyRegistry* hk = g_hotkeys_for_engine.load();
    if (!hk || !on || on->type != JsonValue::Type::Bool) {
        resp.Set("ok", JsonValue::MakeBool(false));
        resp.Set("error", JsonValue::MakeStr(hk ? "expected {\"suspend\": bool}" : "hotkeys aren't live"));
        return resp;
    }
    hk->RequestSuspend(on->b);
    resp.Set("ok", JsonValue::MakeBool(true));
    return resp;
}

JsonValue PipeRequest::OnGetSchema() {
    return SerializeSettingsSchema();
}

JsonValue PipeRequest::OnGetConfig() {
    JsonValue resp = JsonValue::MakeObject();
    JsonValue flat = SerializeConfigFlat(cfg);
    if (raw_store) {
        for (const auto& [key, value] : *raw_store) {
            if (value.type != JsonValue::Type::Null) flat.Set(key, value);
        }
    }
    resp.Set("config", std::move(flat));
    return resp;
}

JsonValue PipeRequest::OnSetConfig() {
    const JsonValue* patch_v = req.Find("config");
    if (!patch_v || patch_v->type != JsonValue::Type::Object) {
        JsonValue resp = JsonValue::MakeObject();
        resp.Set("ok", JsonValue::MakeBool(false));
        resp.Set("error", JsonValue::MakeStr("missing or malformed \"config\" object"));
        return resp;
    }

    // Raw-kind keys are validated and persisted here, straight into
    // config.json — ApplyConfigPatch's MarkRaw (called below, inside ApplyLiveConfig) only
    // marks them "visited" (there is no Config field to hold a Raw value), which used to mean
    // a client's new value was silently discarded despite the response saying "accepted." A
    // key that fails shape validation is removed from the patch before it reaches
    // ApplyLiveConfig (so it can't silently "succeed" there too) and reported as rejected here
    // instead, with the real reason.
    JsonValue filtered_patch = *patch_v;
    const bool old_per_app_mode = cfg.audio_per_app_mode;  // see the audio sources apply below
    std::vector<std::string> raw_written;
    std::vector<ConfigIssue> raw_rejected;
    bool restart_needed = false;  // a startup-only key changed; see the restart block below
    bool audio_sources_written = false;
    bool raw_save_failed = false;  // SaveRawConfigValues below failed; see its own comment
    // A dotted key at the top level (the only shape SerializeConfigFlat/ApplyConfigPatch ever
    // produce or expect) or nested ({"capture":{"monitors":[...]}}) -- ApplyConfigPatch's own
    // Flatten() normalizes either shape before MarkRaw ever sees it, so this lookup has to
    // match that or a nested set_config patch would silently discard here (the same class of
    // a reported bug asked to close generally, not just for the flat case).
    auto find_raw = [](const JsonValue& patch, const std::string& key) -> const JsonValue* {
        if (const JsonValue* flat = patch.Find(key)) return flat;
        const size_t dot = key.find('.');
        if (dot == std::string::npos) return nullptr;
        if (const JsonValue* group = patch.Find(key.substr(0, dot))) {
            return group->Find(key.substr(dot + 1));
        }
        return nullptr;
    };
    // Both shapes again, for what ApplyLiveConfig must not see: its Flatten would find a nested
    // value left behind, and a Realloc-tier raw key then drops the buffer for nothing.
    auto drop_raw = [](JsonValue& patch, const std::string& key) {
        auto erase_key = [](JsonValue& obj, const std::string& k) {
            obj.obj.erase(std::remove_if(obj.obj.begin(), obj.obj.end(),
                                         [&](const auto& kv) { return kv.first == k; }),
                          obj.obj.end());
        };
        erase_key(patch, key);
        const size_t dot = key.find('.');
        if (dot == std::string::npos) return;
        const std::string group = key.substr(0, dot);
        for (auto& [k, v] : patch.obj)
            if (k == group && v.type == JsonValue::Type::Object) erase_key(v, key.substr(dot + 1));
        patch.obj.erase(std::remove_if(patch.obj.begin(), patch.obj.end(),
                                       [&](const auto& kv) {
                                           return kv.first == group && kv.second.type == JsonValue::Type::Object &&
                                                  kv.second.obj.empty();
                                       }),
                        patch.obj.end());
    };
    if (raw_store) {
        for (const std::string& key : RawConfigKeys()) {
            const JsonValue* v = find_raw(*patch_v, key);
            if (!v) continue;
            std::string err;
            if (key == "addons" && ValidateRawConfigValue(key, *v, err)) {
                // Each add-on's object replaces its own (null removes it), checked against what
                // its manifest declares; one that doesn't fit refuses the whole key.
                JsonValue merged = (*raw_store)[key].type == JsonValue::Type::Object ? (*raw_store)[key]
                                                                                    : JsonValue::MakeObject();
                for (const auto& [id, values] : v->obj) {
                    const std::optional<AddonManifest> m =
                        api && api->addons ? api->addons->ManifestOf(id) : std::nullopt;
                    // Null clears what an add-on left behind, installed or not.
                    if (values.type == JsonValue::Type::Null) {
                    } else if (!m) err = "\"" + id + "\" isn't an installed add-on";
                    else CheckAddonSettingValues(*m, values, err);
                    if (!err.empty()) break;
                    std::erase_if(merged.obj, [&](const auto& kv) { return kv.first == id; });
                    if (values.type != JsonValue::Type::Null) merged.obj.emplace_back(id, values);
                }
                if (err.empty()) {
                    (*raw_store)[key] = std::move(merged);
                    raw_written.push_back(key);
                } else {
                    raw_rejected.push_back({key, err});
                    drop_raw(filtered_patch, key);
                }
            } else if (key != "addons" && ValidateRawConfigValue(key, *v, err)) {
                (*raw_store)[key] = *v;
                raw_written.push_back(key);
            } else {
                raw_rejected.push_back({key, err});
                drop_raw(filtered_patch, key);
            }
        }
        if (!raw_written.empty()) {
            RawConfigMap to_save;
            for (const auto& key : raw_written) to_save[key] = (*raw_store)[key];
            // Fix: this used to be fire-and-forget -- a failed atomic write (e.g.
            // WriteConfigFileAtomic's rename losing to a still-open read handle) left
            // config.json untouched with no trace, while raw_written being non-empty still
            // made the response below report "ok":true regardless of what ApplyLiveConfig did.
            raw_save_failed = !SaveRawConfigValues(to_save);
            if (raw_save_failed) {
                Log::Error("SaveRawConfigValues failed for keys: %s -- config.json not updated",
                          [&] {
                              std::string joined;
                              for (const auto& key : raw_written) joined += (joined.empty() ? "" : " ") + key;
                              return joined;
                          }().c_str());
            }
        }

        // Raw keys are stripped out of filtered_patch before ApplyLiveConfig, so a Free raw key
        // that the running engine reads is handed over here.
        if (std::find(raw_written.begin(), raw_written.end(), "games.list") != raw_written.end()) {
            if (GameLibrary* games = g_games_for_engine.load(std::memory_order_acquire))
                games->SetDecisions(ParseGamesList((*raw_store)["games.list"]));
        }
        if (std::find(raw_written.begin(), raw_written.end(), "ui.themes") != raw_written.end())
            SetTrayUserThemes(ParseUserThemes((*raw_store)["ui.themes"]));
        if (api && api->addons && std::find(raw_written.begin(), raw_written.end(), "ui.hud_layout") != raw_written.end())
            api->addons->SetHudLayout(ParseHudLayout((*raw_store)["ui.hud_layout"]));
        // Each changed add-on's next run gets its values; a running one hears them now. Not when
        // config.json kept the old ones: a run would use values the next start forgets.
        if (!raw_save_failed && std::find(raw_written.begin(), raw_written.end(), "addons") != raw_written.end() &&
            api && api->addons) {
            for (const auto& [id, values] : find_raw(*patch_v, "addons")->obj) {
                const JsonValue* saved = (*raw_store)["addons"].Find(id);
                api->addons->SettingsSaved(id, saved ? *saved : JsonValue{});
            }
        }

        // capture.monitors has no live pipeline-rebuild path (wmain builds the MonitorPipeline
        // vector once, at startup), so a changed selection self-restarts the engine and the next
        // launch picks up the new list. Delayed on a detached
        // thread so this response reaches the client before the pipe server goes down.
        //
        // Gated on `tray` being non-null (below): only the real resident engine has one; a test
        // harness calling HandlePipeRequest directly must not spawn a second ombra.exe.
        audio_sources_written =
            std::find(raw_written.begin(), raw_written.end(), "audio.sources") != raw_written.end();
        restart_needed =
            !raw_save_failed &&
            std::find(raw_written.begin(), raw_written.end(), "capture.monitors") != raw_written.end();
        // audio.sources is persisted above and applied live below (the audio target watcher).
        // Left in the typed patch, its schema tier (Realloc) made ApplyLiveConfig reallocate the
        // ring and drop the buffer on every gain, grouping or on/off edit (seen live 2026-09-27).
        if (audio_sources_written) drop_raw(filtered_patch, "audio.sources");
    }

    if (const JsonValue* at_v = patch_v->Find("engine.autotune"); at_v && at_v->type == JsonValue::Type::String) {
        if (at_v->str == "run") {
            JsonValue resp = JsonValue::MakeObject();
            resp.Set("tier", JsonValue::MakeStr("free"));
            resp.Set("buffer_dropped", JsonValue::MakeBool(false));

            if (!autotune_ctx) {
                resp.Set("ok", JsonValue::MakeBool(false));
                resp.Set("error", JsonValue::MakeStr("autotune not available in this context"));
                return resp;
            }
            // capturebench draws a window on the desktop; an isolated instance (OMBRA_HOME:
            // tests, ombra-ui --drive) puts nothing on the user's screen.
            if (Instance().isolated) {
                resp.Set("ok", JsonValue::MakeBool(false));
                resp.Set("error", JsonValue::MakeStr("autotune is not run by an isolated instance"));
                return resp;
            }
            AutotuneContext::State expected = AutotuneContext::State::Idle;
            if (!autotune_ctx->state.compare_exchange_strong(expected, AutotuneContext::State::Running)) {
                // Done/Failed also refuse a second "run" -- the UI is expected to "ack" a
                // latched result (see AutotuneContext's comment) before starting another.
                resp.Set("ok", JsonValue::MakeBool(false));
                resp.Set("error", JsonValue::MakeStr(
                    expected == AutotuneContext::State::Running
                        ? "a benchmark is already running"
                        : "a previous benchmark result hasn't been acknowledged yet"));
                return resp;
            }

            STARTUPINFOW si = { sizeof(si) };
            PROCESS_INFORMATION pi = {};
            wchar_t cmd[] = L"" OMBRA_ENGINE_EXE " capturebench";
            if (!CreateProcessW(nullptr, cmd, nullptr, nullptr, FALSE, CREATE_NEW_CONSOLE, nullptr, nullptr, &si, &pi)) {
                autotune_ctx->state.store(AutotuneContext::State::Idle, std::memory_order_release);
                resp.Set("ok", JsonValue::MakeBool(false));
                resp.Set("error", JsonValue::MakeStr("failed to launch capturebench"));
                return resp;
            }
            CloseHandle(pi.hThread);
            // Without this, capturebench.cpp's own SetForegroundWindow(window.Hwnd()) call
            // (after its countdown) is a different, unrelated process from Windows' point of
            // view -- this engine process is a headless background service that was never
            // itself the foreground window, so it has no foreground-setting right of its own to
            // implicitly hand to a child it spawns. Confirmed live: closing
            // the Settings overlay before firing "run" (screens.cpp) was necessary but not
            // sufficient -- capturebench still logged frames=0 aborted_focus=1, instantly, even
            // with the overlay gone. AllowSetForegroundWindow explicitly grants capturebench's
            // PID the right regardless of which process currently owns the foreground, which is
            // the standard fix for exactly this "spawned helper needs to grab focus itself"
            // pattern.
            AllowSetForegroundWindow(pi.dwProcessId);
            autotune_ctx->process = pi.hProcess;  // owned by the watcher thread from here on
            std::thread(WaitForAutotuneCompletion, autotune_ctx).detach();

            resp.Set("ok", JsonValue::MakeBool(true));
            return resp;
        }
        if (at_v->str == "ack") {
            JsonValue resp = JsonValue::MakeObject();
            resp.Set("tier", JsonValue::MakeStr("free"));
            resp.Set("buffer_dropped", JsonValue::MakeBool(false));
            // Only a latched result: a run's watcher thread owns the context until it finishes, and
            // shutdown waits on Running to know that.
            if (autotune_ctx) {
                auto state = autotune_ctx->state.load(std::memory_order_acquire);
                if (state == AutotuneContext::State::Running) {
                    resp.Set("ok", JsonValue::MakeBool(false));
                    resp.Set("error", JsonValue::MakeStr("a benchmark is still running"));
                    return resp;
                }
                autotune_ctx->state.compare_exchange_strong(state, AutotuneContext::State::Idle);
            }
            resp.Set("ok", JsonValue::MakeBool(true));
            return resp;
        }
    }
    // Matches ApplyConfigPatch's own "nothing valid in this patch" convention: a patch that,
    // after raw-key filtering, has nothing left for ApplyLiveConfig to accept and nothing this
    // block itself wrote is a wholesale failure, not a silent no-op success.
    const bool filtered_patch_empty = filtered_patch.obj.empty();
    std::vector<LivePipeline> live_pipelines;
    if (all_pipelines) {
        for (const auto& mp : *all_pipelines)
            live_pipelines.push_back({*mp->supervisor, mp->save_ctx, mp->ring, mp->spec.suffix});
    } else {
        live_pipelines.push_back({supervisor, save_ctx, *save_ctx.ring, ""});
    }
    LiveApplyResult live_res = ApplyLiveConfig(cfg, filtered_patch, live_pipelines, controller, tray,
                                               RecordingGpuCapsOf(gpu_summary));
    // `tray` is only non-null in the real resident engine, so test harnesses driving this
    // function never switch telemetry on.
    if (tray) Telemetry::SetEnabled(cfg.engine_telemetry);
    crash::SetSharingEnabled(cfg.diagnostics_sharing != "off", cfg.diagnostics_sharing == "usage");
    {
        const std::string changed = DescribeNonDefaultSettings(cfg, raw_store ? *raw_store : RawConfigMap{});
        crash::SetContext(crash::Context::Settings, changed.empty() ? "all defaults" : changed);
    }
    if (memory && live_res.ok && live_res.realloc_sizing) {
        memory->sizing      = *live_res.realloc_sizing;
        memory->file_backed = live_res.realloc_file_backed;
    }

    if (api && api->addons && live_res.ok &&
        std::find(live_res.accepted.begin(), live_res.accepted.end(), "developer.addons") != live_res.accepted.end())
        api->addons->DevSwitched();
    if (api && api->addons && live_res.ok &&
        std::find(live_res.accepted.begin(), live_res.accepted.end(), "ui.toast_position") != live_res.accepted.end())
        api->addons->RefreshPanels();  // they keep out of the toasts' corner
    if (api && api->addons && live_res.ok &&
        std::find(live_res.accepted.begin(), live_res.accepted.end(), "ui.panels") != live_res.accepted.end())
        api->addons->SetPanelsOn(cfg.ui_panels);
    if (HotkeyRegistry* hk = g_hotkeys_for_engine.load(); hk && live_res.ok &&
        std::any_of(live_res.accepted.begin(), live_res.accepted.end(),
                    [](const std::string& key) { return key.rfind("hotkeys.", 0) == 0; })) {
        hk->RequestBindings(ParseHotkeyPolicy(cfg.hotkeys_backend), HotkeySpecsFromConfig(cfg));
    }

    // A new audio.sources list or a Simple/Per-app switch goes to the audio target watcher, which
    // opens, closes and reopens only the captures that changed (DiffAudioSources) and keeps the
    // buffer. Read after ApplyLiveConfig, so cfg holds the mode that actually applied.
    if (audio_sources && raw_store && (audio_sources_written || cfg.audio_per_app_mode != old_per_app_mode)) {
        auto recordable = RecordableAudioSources(ResolveAudioSources((*raw_store)["audio.sources"]),
                                                 cfg.audio_per_app_mode);
        if (memory) memory->audio_sources = recordable.size();
        audio_sources->Post(std::move(recordable));
    }
    if (tray && restart_needed) {
        // Debounced: two startup-only key changes within 300 ms used to each spawn
        // a detached thread calling EngineSelfRestart(), two CreateProcessW calls racing for
        // the single-instance mutex with the loser dying loudly. A generation counter makes
        // only the last change in a burst restart.
        static std::atomic<uint64_t> restart_generation{0};
        const uint64_t my_generation = ++restart_generation;
        std::thread([my_generation]() {
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
            if (restart_generation.load(std::memory_order_acquire) == my_generation) {
                EngineSelfRestart("config_change");
            }
        }).detach();
    }
    if (!live_res.accepted.empty() || !raw_written.empty()) {
        std::string keys;
        for (const auto& key : live_res.accepted) keys += (keys.empty() ? "" : " ") + key;
        for (const auto& key : raw_written) keys += (keys.empty() ? "" : " ") + key;
        Telemetry::Event("settings_change", "tier=%s keys=%s", ApplyTierStr(live_res.tier),
                         keys.c_str());
    }
    JsonValue resp = JsonValue::MakeObject();
    const bool nothing_applied = filtered_patch_empty && raw_written.empty() && !raw_rejected.empty();
    // Fix: this used to be `live_res.ok || !raw_written.empty()` -- a raw key
    // (e.g. audio.sources, always bundled with audio.per_app_mode by the audio panel's Save)
    // being written made the response report "ok":true even when ApplyLiveConfig itself
    // rejected the typed portion of the same patch (e.g. its Realloc-tier guard). The typed
    // portion's own success now has to hold whenever there was a typed portion at all, and a
    // raw write that silently failed to reach disk (raw_save_failed, config.cpp's
    // WriteConfigFileAtomic) can no longer be reported as success either.
    const bool ok = !nothing_applied && !raw_save_failed &&
                    (filtered_patch_empty ? !raw_written.empty() : live_res.ok);
    resp.Set("ok", JsonValue::MakeBool(ok));
    if (nothing_applied && live_res.error.empty()) live_res.error = "no valid keys to apply";
    if (raw_save_failed && live_res.error.empty()) {
        live_res.error = "config.json could not be updated (write failed) -- setting not saved";
    }
    resp.Set("tier", JsonValue::MakeStr(ApplyTierStr(live_res.tier)));
    resp.Set("buffer_dropped", JsonValue::MakeBool(live_res.buffer_dropped));
    if (!live_res.error.empty()) {
        resp.Set("error", JsonValue::MakeStr(live_res.error));
    }
    JsonValue accepted = JsonValue::MakeArray();
    for (const auto& key : live_res.accepted) accepted.arr.push_back(JsonValue::MakeStr(key));
    JsonValue rejected = JsonValue::MakeArray();
    for (const auto& issue : live_res.rejected) {
        JsonValue entry = JsonValue::MakeObject();
        entry.Set("key", JsonValue::MakeStr(issue.key));
        entry.Set("reason", JsonValue::MakeStr(issue.message));
        rejected.arr.push_back(std::move(entry));
    }
    // ApplyConfigPatch's MarkRaw already marks a present-and-well-formed Raw key "visited" (it
    // has no shape validation of its own), so a raw key that made it through filtering above is
    // typically already in live_res.accepted — add it here only if it somehow isn't.
    for (const auto& key : raw_written) {
        if (std::find(live_res.accepted.begin(), live_res.accepted.end(), key) ==
            live_res.accepted.end()) {
            accepted.arr.push_back(JsonValue::MakeStr(key));
        }
    }
    for (const auto& issue : raw_rejected) {
        JsonValue entry = JsonValue::MakeObject();
        entry.Set("key", JsonValue::MakeStr(issue.key));
        entry.Set("reason", JsonValue::MakeStr(issue.message));
        rejected.arr.push_back(std::move(entry));
    }
    resp.Set("accepted", std::move(accepted));
    resp.Set("rejected", std::move(rejected));
    std::string note = live_res.note;
    if (!raw_written.empty()) {
        std::string names;
        for (const auto& key : raw_written) { if (!names.empty()) names += ", "; names += key; }
        if (!note.empty()) note += "; ";
        // Exclusions, game overrides and a same-topology audio.sources edit are applied live
        // above; capture.monitors and an audio add/remove/retarget self-restart the engine.
        note += names + (restart_needed ? ": written to config.json, restarting the engine"
                                        : ": written to config.json and applied");
    }
    if (!note.empty()) resp.Set("note", JsonValue::MakeStr(note));
    return resp;
}

namespace {

// The one app every script using Ombra's command line is to the clip and recording registries
// and the marker cap: "--as" only names its toasts.
constexpr const char* kCommandLineApp = "command line";

bool MayMarkAndClip(const PipeCaller* caller) { return caller && (caller->command_line || caller->addon_run_id != 0); }

// Whose clip or marker it is: an add-on's id, which has no space and so is never the command line's.
std::string AppKeyOf(const PipeCaller& caller) { return caller.addon_run_id ? caller.addon : kCommandLineApp; }

}  // namespace

std::vector<SaveContext*> PipeRequest::Contexts() const {
    std::vector<SaveContext*> contexts;
    if (all_pipelines) {
        for (const auto& pipeline : *all_pipelines) contexts.push_back(&pipeline->save_ctx);
    } else {
        contexts.push_back(&save_ctx);
    }
    return contexts;
}

// The public API's status: a small, stable subset of get_status (protocol.h).
JsonValue PipeRequest::OnApiStatus() {
    const std::wstring game = controller.CurrentGamePid() ? controller.CurrentGameFolder() : std::wstring{};
    JsonValue resp = JsonValue::MakeObject();
    resp.Set("replay", JsonValue::MakeBool(controller.UserEnabled()));
    resp.Set("buffering", JsonValue::MakeBool(supervisor.Armed()));
    resp.Set("game", game.empty() ? JsonValue{} : JsonValue::MakeStr(NarrowUtf8(game)));
    resp.Set("buffer_seconds", JsonValue::MakeNum(cfg.buffer_seconds));
    // The caller's own recordings running now; another app's aren't its business.
    JsonValue recordings = JsonValue::MakeArray();
    if (api && api->recordings && caller && caller->command_line) {
        for (const Recordings::Running& running : api->recordings->List(kCommandLineApp)) {
            JsonValue entry = JsonValue::MakeObject();
            entry.Set("recording", JsonValue::MakeNum(static_cast<double>(running.id)));
            entry.Set("seconds", JsonValue::MakeNum(std::round(running.seconds * 100) / 100));
            recordings.arr.push_back(std::move(entry));
        }
    }
    resp.Set("recordings", std::move(recordings));
    // The caller's own recordings an earlier run left unfinished, made playable at this start.
    JsonValue recovered = JsonValue::MakeArray();
    if (api && api->recordings && caller && caller->command_line) {
        for (const Recordings::Recovered& r : api->recordings->ListRecovered(kCommandLineApp)) {
            JsonValue entry = JsonValue::MakeObject();
            entry.Set("recording", JsonValue::MakeNum(static_cast<double>(r.id)));
            entry.Set("seconds", JsonValue::MakeNum(std::round(r.seconds * 100) / 100));
            // Ombra's command line sees paths, as in its events (protocol.h "subscribe").
            JsonValue paths = JsonValue::MakeArray();
            for (const std::wstring& p : r.paths) paths.arr.push_back(JsonValue::MakeStr(NarrowUtf8(p)));
            entry.Set("paths", std::move(paths));
            recovered.arr.push_back(std::move(entry));
        }
    }
    resp.Set("recovered", std::move(recovered));
    return resp;
}

namespace {

JsonValue ApiError(const char* code, const std::string& message) {
    JsonValue resp = JsonValue::MakeObject();
    resp.Set("ok", JsonValue::MakeBool(false));
    resp.Set("error", JsonValue::MakeStr(code));
    resp.Set("message", JsonValue::MakeStr(message));
    return resp;
}

// A clip's "before"/"after": absent (`fallback`), or a finite number of seconds, 0 or more.
std::optional<double> SecondsField(const JsonValue& req, const char* key, double fallback) {
    const JsonValue* v = req.Find(key);
    if (!v) return fallback;
    if (v->type != JsonValue::Type::Number || !std::isfinite(v->num) || v->num < 0) return std::nullopt;
    return v->num;
}

}  // namespace

// Ends this connection's hold on its app's clip. Nothing held is an answer, not an error: the hold
// may have run into its limit.
JsonValue PipeRequest::OnApiClipRelease() {
    if (!MayMarkAndClip(caller))
        return ApiError("not_allowed", "only Ombra's command line and add-ons can hold a clip");
    JsonValue resp = JsonValue::MakeObject();
    resp.Set("released", JsonValue::MakeBool(api && api->clips && api->clips->Release(caller->connection)));
    return resp;
}

// The public API's clip (protocol.h, clip.h): Ombra's command line, and add-ons with scope "clips"
// (the transport checked it); apps once consent for them exists.
JsonValue PipeRequest::OnApiClip() {
    const int64_t event_qpc = QpcNow();  // the moment asked for: before anything below takes time
    if (!MayMarkAndClip(caller))
        return ApiError("not_allowed", "apps need the user's approval to save clips, which this Ombra "
                                       "can't ask for yet; only Ombra's command line can");
    const double buffer_seconds = ReadLiveConfig(cfg, [](const Config& c) { return c.buffer_seconds; });
    const std::optional<double> before = SecondsField(req, "before", buffer_seconds);
    const std::optional<double> after  = SecondsField(req, "after", 0);
    if (!before || !after)
        return ApiError("bad_request", "\"before\" and \"after\" are seconds: a number, 0 or more");
    const JsonValue* title_v = req.Find("title");
    if (title_v && title_v->type != JsonValue::Type::String)
        return ApiError("bad_request", "\"title\" must be a string");
    const JsonValue* wait_v = req.Find("wait");
    if (wait_v && wait_v->type != JsonValue::Type::Bool)
        return ApiError("bad_request", "\"wait\" must be true or false");
    const JsonValue* hold_v = req.Find("hold");
    if (hold_v && hold_v->type != JsonValue::Type::Bool)
        return ApiError("bad_request", "\"hold\" must be true or false");
    if (hold_v && hold_v->b && wait_v && wait_v->b)  // it would wait for a release it can't send
        return ApiError("bad_request", "\"hold\" and \"wait\" don't go together: a waiting connection can't release");
    if (!api || !api->clips) return ApiError("not_allowed", "this engine takes no clips");
    if (wait_v && wait_v->b && api->clips->Holds(caller->connection))
        return ApiError("bad_request", "this connection holds a clip: release it before a request with \"wait\"");
    if (!controller.UserEnabled())
        return ApiError("replay_off", "Instant Replay is off: there is no footage to clip");

    ClipRequest request;
    request.event_qpc      = event_qpc;
    request.before_seconds = *before;
    request.before_given   = req.Find("before") != nullptr;
    request.after_seconds  = *after;
    if (title_v) request.title = WideFromUtf8(title_v->str);
    request.app = caller->app;
    request.from_saved_run = caller->addon_on_save;
    request.hold   = hold_v && hold_v->b;
    request.holder = caller->connection;
    const std::vector<SaveContext*> contexts = Contexts();
    // A tool's clip is never silent: its toast doesn't follow the user's save-toast setting. Every
    // script using the command line is one app ("--as" only names it), so they share one open clip.
    const auto started = api->clips->Request(AppKeyOf(*caller), contexts, request, api->clip_feedback);
    if (!started) return ApiError("failed", "Ombra is exiting");

    JsonValue resp = JsonValue::MakeObject();
    resp.Set("clip", JsonValue::MakeNum(static_cast<double>(started->id)));
    resp.Set("extended", JsonValue::MakeBool(started->extended));
    // Without "wait" the answer comes at once, unless every monitor refused already.
    const bool wait = wait_v && wait_v->b;
    if (!wait && started->done.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return resp;

    const ReplaySaveResults& result = started->done.get();
    JsonValue monitors = JsonValue::MakeArray();
    std::wstring first_path;
    for (size_t i = 0; i < result.monitors.size(); ++i) {
        const auto& monitor = result.monitors[i];
        JsonValue entry = JsonValue::MakeObject();
        entry.Set("monitor", JsonValue::MakeStr(i < contexts.size() ? contexts[i]->monitor_device : ""));
        entry.Set("reason", JsonValue::MakeStr(SaveOutcomeName(monitor.outcome)));
        const bool saved = monitor.outcome == SaveOutcome::kSaved;  // else no file is there
        entry.Set("path", saved ? JsonValue::MakeStr(NarrowUtf8(monitor.path)) : JsonValue{});
        entry.Set("fell_back", JsonValue::MakeBool(monitor.fell_back));
        entry.Set("seconds", JsonValue::MakeNum(monitor.seconds));
        if (monitor.outcome == SaveOutcome::kSaved && first_path.empty()) first_path = monitor.path;
        monitors.arr.push_back(std::move(entry));
    }
    resp.Set("monitors", std::move(monitors));
    resp.Set("path", first_path.empty() ? JsonValue{} : JsonValue::MakeStr(NarrowUtf8(first_path)));
    if (result.outcome != SaveOutcome::kSaved) {
        // The group folds a busy monitor into failed; busy alone (a buffer resize) is worth retrying.
        bool busy = false, failed = false;
        for (const auto& monitor : result.monitors) {
            busy |= monitor.outcome == SaveOutcome::kBusy;
            failed |= monitor.outcome == SaveOutcome::kFailed;
        }
        const SaveOutcome outcome = busy && !failed ? SaveOutcome::kBusy : result.outcome;
        resp.Set("ok", JsonValue::MakeBool(false));
        resp.Set("error", JsonValue::MakeStr(SaveOutcomeName(outcome)));
        resp.Set("message", JsonValue::MakeStr(
            outcome == SaveOutcome::kNothingNew && result.down_seconds > 0
                ? "no footage in reach: recording is down and Ombra keeps trying to start it again"
            : outcome == SaveOutcome::kNothingNew ? "no footage in reach: Ombra isn't recording right now"
            : outcome == SaveOutcome::kBusy     ? "the buffer is being resized; try again in a moment"
                                                : "one or more monitors couldn't write the clip; see the log"));
    }
    return resp;
}

namespace {

// Why a recording ended without a file, as the API's error.
JsonValue RecordFailure(const RecordingResults& result) {
    bool busy = false, failed = false;
    for (const RecordingSession::Result& monitor : result.monitors) {
        busy |= monitor.outcome == SaveOutcome::kBusy;
        failed |= monitor.outcome == SaveOutcome::kFailed;
    }
    if (busy && !failed) return ApiError("busy", "the buffer is being resized; try again in a moment");
    if (result.outcome == SaveOutcome::kNothingNew || result.end == RecordEnd::kNoFootage)
        return ApiError("nothing_new", "nothing to record: no footage arrived within " +
                                           std::to_string(static_cast<int>(kRecordStartSeconds)) +
                                           " s (every display off, or the recorded window is gone)");
    return ApiError("failed", "one or more monitors couldn't write the recording; see the log");
}

}  // namespace

Recordings::Started StartHeldRecording(Recordings& recordings, BufferController& controller,
                                       const std::vector<SaveContext*>& contexts, const std::string& key,
                                       RecordRequest request, RecordFeedback feedback, const std::wstring& exe) {
    // The hold first: with it, switching Instant Replay off no longer ends capture, so the switch
    // read after it decides how far back the recording may reach.
    const auto arm = [&controller, &contexts](RecordRequest& r) {
        std::shared_ptr<void> hold = controller.HoldRecording();
        if (!controller.UserEnabled()) {
            r.floor_qpc = r.start_qpc;  // what the ring holds is a recording's, not this one's
        } else {
            for (const SaveContext* ctx : contexts)
                r.floor_qpc = (std::max)(r.floor_qpc, ctx->replay_floor_qpc.load(std::memory_order_acquire));
        }
        return hold;
    };
    return recordings.Start(key, contexts, std::move(request), arm, std::move(feedback), exe);
}

// The public API's recording (protocol.h, recording.h): only Ombra's command line until consent
// exists. Answers once the first file opens, or with why none did, or after record_answer_seconds for
// one still waiting for the picture to come back: it runs, and record_stop ends it as any other.
// It runs with Instant Replay off too: then it starts now, and the ring keeps only its tail.
JsonValue PipeRequest::OnApiRecordStart() {
    const int64_t start_qpc = QpcNow();
    if (!caller || !caller->command_line)
        return ApiError("not_allowed", "apps need the user's approval to record, which this Ombra "
                                       "can't ask for yet; only Ombra's command line can");
    const std::optional<double> before = SecondsField(req, "before", 0);
    if (!before) return ApiError("bad_request", "\"before\" is seconds: a number, 0 or more");
    const JsonValue* title_v = req.Find("title");
    if (title_v && title_v->type != JsonValue::Type::String)
        return ApiError("bad_request", "\"title\" must be a string");
    if (!api || !api->recordings) return ApiError("not_allowed", "this engine takes no recordings");

    RecordRequest request;
    request.start_qpc      = start_qpc;
    request.before_seconds = *before;
    if (title_v) request.title = WideFromUtf8(title_v->str);
    request.app = caller->app;
    // Every script using the command line is one app ("--as" only names it), so `record stop`
    // from another process finds what `record start` began. No exe for it: the script is the app,
    // and the process asking is only ombra.com.
    const Recordings::Started started = StartHeldRecording(
        *api->recordings, controller, Contexts(), kCommandLineApp, std::move(request),
        api->record_feedback ? api->record_feedback(caller->app) : RecordFeedback{});
    if (started.refusal == Recordings::Refusal::kClosed) return ApiError("failed", "Ombra is exiting");
    if (started.refusal == Recordings::Refusal::kAlreadyRecording) {
        JsonValue resp = ApiError("already_recording", "this app is recording already; stop that one first");
        resp.Set("recording", JsonValue::MakeNum(static_cast<double>(started.id)));
        return resp;
    }
    // Outside the registry's lock: another app's start or stop doesn't wait out this one's footage.
    const auto first_file = started.group->Started();
    const bool answered = first_file.wait_for(std::chrono::duration<double>(api->record_answer_seconds)) ==
                          std::future_status::ready;
    if (answered && !first_file.get()) {
        // Answered here, so forgotten here: a later record_stop says not_recording, not this again.
        api->recordings->Stop(kCommandLineApp, started.id);
        JsonValue resp = RecordFailure(started.group->Done().get());
        resp.Set("recording", JsonValue::MakeNum(static_cast<double>(started.id)));
        return resp;
    }
    JsonValue resp = JsonValue::MakeObject();
    resp.Set("recording", JsonValue::MakeNum(static_cast<double>(started.id)));
    return resp;
}

// Stops the app's recording and answers once every file is finished.
JsonValue PipeRequest::OnApiRecordStop() {
    if (!caller || !caller->command_line)
        return ApiError("not_allowed", "apps need the user's approval to record, which this Ombra "
                                       "can't ask for yet; only Ombra's command line can");
    uint64_t id = 0;
    if (const JsonValue* id_v = req.Find("recording")) {
        if (id_v->type != JsonValue::Type::Number || !std::isfinite(id_v->num) || id_v->num < 1 ||
            id_v->num != std::floor(id_v->num) || id_v->num > 9007199254740991.0)
            return ApiError("bad_request", "\"recording\" is a recording's id: a whole number, 1 or more");
        id = static_cast<uint64_t>(id_v->num);
    }
    if (!api || !api->recordings) return ApiError("not_allowed", "this engine takes no recordings");
    const std::shared_ptr<RecordingGroup> group = api->recordings->Stop(kCommandLineApp, id);
    if (!group)
        return ApiError("not_recording", id ? "this app has no recording with that id"
                                            : "this app isn't recording");

    const RecordingResults& result = group->Done().get();
    const std::vector<SaveContext*> contexts = Contexts();
    JsonValue resp = result.outcome == SaveOutcome::kSaved ? JsonValue::MakeObject() : RecordFailure(result);
    resp.Set("recording", JsonValue::MakeNum(static_cast<double>(group->Id())));
    resp.Set("end", JsonValue::MakeStr(RecordEndName(result.end)));
    resp.Set("seconds", JsonValue::MakeNum(std::round(result.Seconds() * 100) / 100));
    JsonValue monitors = JsonValue::MakeArray();
    JsonValue all_paths = JsonValue::MakeArray();
    for (size_t i = 0; i < result.monitors.size(); ++i) {
        const RecordingSession::Result& monitor = result.monitors[i];
        JsonValue entry = JsonValue::MakeObject();
        entry.Set("monitor", JsonValue::MakeStr(i < contexts.size() ? contexts[i]->monitor_device : ""));
        entry.Set("reason", JsonValue::MakeStr(SaveOutcomeName(monitor.outcome)));
        entry.Set("end", JsonValue::MakeStr(RecordEndName(monitor.end)));
        JsonValue paths = JsonValue::MakeArray();
        for (const std::wstring& path : monitor.paths) {
            paths.arr.push_back(JsonValue::MakeStr(NarrowUtf8(path)));
            all_paths.arr.push_back(JsonValue::MakeStr(NarrowUtf8(path)));
        }
        entry.Set("paths", std::move(paths));
        entry.Set("fell_back", JsonValue::MakeBool(monitor.fell_back));
        entry.Set("seconds", JsonValue::MakeNum(std::round(monitor.seconds * 100) / 100));
        monitors.arr.push_back(std::move(entry));
    }
    resp.Set("paths", std::move(all_paths));
    resp.Set("monitors", std::move(monitors));
    return resp;
}

// The public API's marker (protocol.h, marker.h): from the same callers as clip.
JsonValue PipeRequest::OnApiMarker() {
    const int64_t now = QpcNow();  // "at" counts back from the moment asked, as clip's event does
    if (!MayMarkAndClip(caller))
        return ApiError("not_allowed", "apps need the user's approval to place markers, which this Ombra "
                                       "can't ask for yet; only Ombra's command line can");
    const double buffer_seconds = ReadLiveConfig(cfg, [](const Config& c) { return c.buffer_seconds; });
    std::string label;
    if (const JsonValue* label_v = req.Find("label")) {
        const std::optional<std::string> clean =
            label_v->type == JsonValue::Type::String ? CleanMarkerLabel(label_v->str) : std::nullopt;
        if (!clean)
            return ApiError("bad_request", "\"label\" must be text of at most " +
                                               std::to_string(kMarkerLabelMaxChars) + " characters");
        label = *clean;
    }
    MarkerType type = MarkerType::kGeneric;
    if (const JsonValue* type_v = req.Find("kind")) {
        const std::optional<MarkerType> parsed =
            type_v->type == JsonValue::Type::String ? ParseMarkerType(type_v->str) : std::nullopt;
        if (!parsed) {
            std::string names;
            for (int t = 0; t <= static_cast<int>(kLastAppType); ++t)
                names += std::string(names.empty() ? "" : ", ") + MarkerTypeName(static_cast<MarkerType>(t));
            return ApiError("bad_request", "\"kind\" must be one of: " + names);
        }
        type = *parsed;
    }
    const JsonValue* important_v = req.Find("important");
    if (important_v && important_v->type != JsonValue::Type::Bool)
        return ApiError("bad_request", "\"important\" must be true or false");
    double at = 0;
    if (const JsonValue* at_v = req.Find("at")) {
        if (at_v->type != JsonValue::Type::Number || !std::isfinite(at_v->num) || at_v->num > 0 ||
            at_v->num < -buffer_seconds)
            return ApiError("bad_request", "\"at\" is seconds before now: a number from -buffer_seconds to 0");
        at = at_v->num;
    }
    if (!save_ctx.markers) return ApiError("not_allowed", "this engine takes no markers");
    if (!controller.UserEnabled())
        return ApiError("replay_off", "Instant Replay is off: there is no footage to mark");

    const int64_t qpc = now + std::llround(at * static_cast<double>(QpcFrequency()));
    const std::vector<SaveContext*> contexts = Contexts();
    // Footage must cover the moment, or no file could ever show the marker. A disarmed ring keeps
    // stale footage until it's freed; that covers only its own past.
    const MarkerReach reach = MarkerReachAt(contexts, qpc);
    if (!reach.covered) return ApiError("replay_off", "no footage covers that moment: Ombra isn't recording");

    Marker marker;
    marker.qpc       = qpc;
    marker.type      = type;
    marker.label     = std::move(label);
    marker.owner     = caller->app;
    marker.important = important_v && important_v->b;
    marker.bundled   = caller->addon_bundled;
    // Every script using the command line is one app ("--as" only names it), so they share a cap.
    const MarkerTimeline::AddResult added = save_ctx.markers->Add(marker, AppKeyOf(*caller), reach.oldest_qpc);
    if (added != MarkerTimeline::AddResult::kAdded)
        return ApiError("too_many_markers",
                        (added == MarkerTimeline::AddResult::kAppFull
                             ? "this app has " + std::to_string(kMarkersPerApp) + " markers"
                             : "apps have " + std::to_string(kMarkersTotal) + " markers") +
                            " in the footage Ombra holds; older ones free up as the buffer moves on");
    JsonValue resp = JsonValue::MakeObject();
    resp.Set("marker", JsonValue::MakeNum(static_cast<double>(marker.id)));
    return resp;
}

// The public API's Instant Replay switch (protocol.h): only Ombra's command line until consent
// exists. The same switch as the overlay's tile and the hotkey; a change always toasts, naming the
// app, whatever the user's toast settings (a tool's action is never silent).
JsonValue PipeRequest::OnApiReplay() {
    if (!caller || !caller->command_line)
        return ApiError("not_allowed", "apps need the user's approval to switch Instant Replay, which "
                                       "this Ombra can't ask for yet; only Ombra's command line can");
    const JsonValue* replay_v = req.Find("replay");
    if (!replay_v || replay_v->type != JsonValue::Type::Bool)
        return ApiError("bad_request", "\"replay\" must be true or false");
    const bool on      = replay_v->b;
    const bool changed = controller.UserEnabled() != on;
    controller.SetUserEnabled(on);
    if (tray) tray->SetTooltip(TrayTooltip(on));
    if (changed && api && api->replay_toast) api->replay_toast(caller->app, on);
    JsonValue resp = JsonValue::MakeObject();
    resp.Set("replay", JsonValue::MakeBool(on));
    resp.Set("changed", JsonValue::MakeBool(changed));
    return resp;
}

// The public API's Exit (protocol.h): the internal shutdown, for Ombra's own command line only.
JsonValue PipeRequest::OnApiExit() {
    if (!caller || !caller->command_line)
        return ApiError("not_allowed", "only Ombra's command line can close Ombra");
    if (!QuitMessageLoop()) return ApiError("failed", "Ombra's message loop isn't running (starting or exiting)");
    return JsonValue::MakeObject();
}

// The frames a save would hold now (the last buffer.seconds): how many the source repeated and how
// many the pacer dropped. Zero frames while the ring holds nothing.
static FrameCounts CountFrames(const Ring& ring, double buffer_seconds) {
    const int64_t     freq = QpcFrequency();
    const FrameHealth h = ring.GetFrameHealth(QpcNow() - static_cast<int64_t>(buffer_seconds * static_cast<double>(freq)));
    FrameCounts c;
    if (h.frames == 0) return c;
    c.seconds  = std::round(static_cast<double>(h.last_qpc - h.first_qpc) / static_cast<double>(freq) * 10) / 10;
    c.frames   = static_cast<double>(h.frames);
    c.repeated = static_cast<double>(h.repeated);
    c.dropped  = static_cast<double>(h.dropped);
    return c;
}

// Null while the ring holds nothing.
static JsonValue FrameHealthJson(const FrameCounts& c) {
    if (c.frames <= 0) return JsonValue{};
    JsonValue o = JsonValue::MakeObject();
    o.Set("seconds", JsonValue::MakeNum(c.seconds));
    o.Set("frames", JsonValue::MakeNum(c.frames));
    o.Set("repeated", JsonValue::MakeNum(c.repeated));
    o.Set("dropped", JsonValue::MakeNum(c.dropped));
    return o;
}

// get_status.conditions' entry for `c`, null for None. Numbers unrounded: a client rounds to show
// them, and "dropped none" needs an exact 0.
static JsonValue FrameConditionJson(const FrameCondition& c) {
    using K = FrameCondition::Kind;
    if (c.kind == K::None) return JsonValue{};
    JsonValue o = JsonValue::MakeObject();
    o.Set("kind", JsonValue::MakeStr(c.kind == K::FramesDropped ? "frames_dropped"
                                     : c.kind == K::SourceFps   ? "source_fps"
                                                                : "preset_slow"));
    o.Set("severity", JsonValue::MakeStr(c.severity == ConditionSeverity::Danger ? "danger" : "warning"));
    o.Set("seconds", JsonValue::MakeNum(c.seconds));
    o.Set("dropped_pct", JsonValue::MakeNum(c.dropped_pct));
    if (c.kind == K::SourceFps) {
        o.Set("sent_fps", JsonValue::MakeNum(c.sent_fps));
        o.Set("fps", JsonValue::MakeNum(c.fps));
    }
    if (c.kind == K::PresetSlow) o.Set("preset", JsonValue::MakeStr(PresetName(c.preset)));
    return o;
}

JsonValue PipeRequest::OnGetStatus() {
    double ws_mb = 0, private_mb = 0;
    GetProcessRssMb(ws_mb, private_mb);
    // Recording a game now, not the name kept for saves after a disarm.
    const std::wstring game = controller.CurrentGamePid() ? controller.CurrentGameFolder() : std::wstring{};
    JsonValue resp = JsonValue::MakeObject();
    // `enabled` is the Instant Replay switch; `armed` is whether pipeline[0] records right now.
    // Switched on and not armed: waiting for a game, or for the One window program.
    resp.Set("enabled", JsonValue::MakeBool(controller.UserEnabled()));
    resp.Set("armed", JsonValue::MakeBool(supervisor.Armed()));
    resp.Set("mode", JsonValue::MakeStr(cfg.capture_mode));
    resp.Set("target", JsonValue::MakeStr(cfg.capture_target));
    resp.Set("current_game", game.empty() ? JsonValue{} : JsonValue::MakeStr(NarrowUtf8(game)));
    JsonValue exclusive = JsonValue{};
    if (const auto g = controller.CurrentExclusiveGame()) {
        exclusive = JsonValue::MakeObject();
        exclusive.Set("game", JsonValue::MakeStr(NarrowUtf8(g->name)));
        exclusive.Set("exe", JsonValue::MakeStr(NarrowUtf8(g->exe_path)));
        exclusive.Set("flag", JsonValue::MakeStr(FullscreenFlagName(g->flag)));
        // Read again: the box may have been unticked since, here or in Windows.
        exclusive.Set("fixed", JsonValue::MakeBool(g->flag != FullscreenFlag::None &&
                                                   ReadFullscreenFlag(g->exe_path) == FullscreenFlag::None));
    }
    resp.Set("exclusive_fullscreen", std::move(exclusive));
    resp.Set("buffer_seconds", JsonValue::MakeNum(cfg.buffer_seconds));
    // Recording now: the user's own (`my_recording`, null when none) and every app's.
    JsonValue mine = JsonValue{};
    JsonValue apps = JsonValue::MakeArray();
    if (api && api->recordings) {
        for (const Recordings::Running& running : api->recordings->List()) {
            JsonValue entry = JsonValue::MakeObject();
            entry.Set("recording", JsonValue::MakeNum(static_cast<double>(running.id)));
            entry.Set("seconds", JsonValue::MakeNum(std::round(running.seconds * 100) / 100));
            if (running.app == kUserRecordingApp) {
                // Negative until the first disk check, a few seconds in.
                entry.Set("seconds_left", running.seconds_left < 0 ? JsonValue{}
                                                                    : JsonValue::MakeNum(std::floor(running.seconds_left)));
                mine = std::move(entry);
                continue;
            }
            entry.Set("app", JsonValue::MakeStr(running.name));
            entry.Set("exe", running.exe.empty() ? JsonValue{} : JsonValue::MakeStr(NarrowUtf8(running.exe)));
            apps.arr.push_back(std::move(entry));
        }
    }
    resp.Set("my_recording", std::move(mine));
    resp.Set("app_recordings", std::move(apps));
    // The user's switch for add-ons' panels, null while no add-on has any.
    JsonValue panels = JsonValue{};
    if (api && api->addons && api->addons->HasPanels()) {
        panels = JsonValue::MakeObject();
        panels.Set("on", JsonValue::MakeBool(cfg.ui_panels));
    }
    resp.Set("panels", std::move(panels));
    // The rate the pipeline was built at: "match display" resolved at the last build/rebuild.
    resp.Set("fps", JsonValue::MakeNum(save_ctx.fps.load()));
    {
        std::lock_guard<std::mutex> lock(save_ctx.last_save_mutex);
        resp.Set("last_save_path", save_ctx.last_save_path.empty()
                     ? JsonValue{} : JsonValue::MakeStr(NarrowUtf8(save_ctx.last_save_path)));
        resp.Set("last_save_time_qpc",
                 save_ctx.last_save_qpc < 0
                     ? JsonValue{}
                     : JsonValue::MakeNum(static_cast<double>(save_ctx.last_save_qpc)));
    }
    resp.Set("rss_ws_mb", JsonValue::MakeNum(ws_mb));
    resp.Set("rss_private_mb", JsonValue::MakeNum(private_mb));
    {
        // Device RAM, so the memory card can say what share of the machine Ombra holds.
        MEMORYSTATUSEX mem{};
        mem.dwLength = sizeof(mem);
        if (GlobalMemoryStatusEx(&mem)) {
            resp.Set("sys_mem_total_mb", JsonValue::MakeNum(static_cast<double>(mem.ullTotalPhys) / (1024.0 * 1024.0)));
            resp.Set("sys_mem_load_pct", JsonValue::MakeNum(static_cast<double>(mem.dwMemoryLoad)));
        }
    }
    // VRAM (capture textures + NVENC surfaces). The telemetry sampler's last read rather than
    // a second PDH query here; left out when telemetry is off.
    if (const double vram_mb = Telemetry::LastGpuDedicatedMb(); vram_mb >= 0.0) {
        resp.Set("gpu_dedicated_mb", JsonValue::MakeNum(vram_mb));
    }
    double fill_pct = 0.0;
    double live_bytes = 0.0;
    if (Ring* r = supervisor.GetRing()) {
        live_bytes = static_cast<double>(r->LiveBytes());
        fill_pct = r->Capacity() > 0 ? (live_bytes / r->Capacity()) * 100.0 : 0.0;
    }
    resp.Set("buffer_fill_pct", JsonValue::MakeNum(fill_pct));
    // What hurts clips now (conditions.h). Frames only while recording: a disarmed ring still
    // holds the last game's footage. Not of a game in exclusive fullscreen, which isn't in the picture.
    JsonValue conditions = JsonValue::MakeArray();
    // A display that's down comes without a frame verdict: its ring only holds frames from before it.
    const std::optional<RecordingOutage> outage = supervisor.CurrentOutage();
    if (const RecordingDown down = RecordingDownNow(Contexts()); down.displays.Any()) {
        const bool some = down.displays.Partial();  // the others still record, and it says which don't
        JsonValue c = JsonValue::MakeObject();
        c.Set("kind", JsonValue::MakeStr("recording_down"));
        c.Set("severity", JsonValue::MakeStr(some ? "warning" : "danger"));
        c.Set("cause", JsonValue::MakeStr(down.gpu ? "gpu" : "other"));
        c.Set("seconds", JsonValue::MakeNum(down.Seconds()));
        if (some) c.Set("displays", DisplaysDownToJson(down.displays));
        conditions.arr.push_back(std::move(c));
    }
    if (Ring* r = supervisor.GetRing()) {
        const FrameCounts counts = CountFrames(*r, cfg.buffer_seconds);
        resp.Set("frames", FrameHealthJson(counts));
        if (!outage && supervisor.Armed() && !controller.CurrentExclusiveGame()) {
            const bool judge_source = cfg.capture_target == "game" && !game.empty();
            FrameCondition frames = JudgeFrames(counts, save_ctx.fps.load(), judge_source);
            // "Use Auto" is the fix, so only a preset Auto could beat: not Auto itself, nor p1, the
            // fastest (overloaded there, the drops stay frames_dropped).
            if (const int running = supervisor.RunningPreset();
                running > 1 && supervisor.PresetOverloaded() && !supervisor.PresetAuto())
                frames = WithSlowPreset(frames, counts, running);
            JsonValue c = FrameConditionJson(frames);
            if (c.type == JsonValue::Type::Object) conditions.arr.push_back(std::move(c));
        }
    }
    resp.Set("conditions", std::move(conditions));
    // Real measured bytes, not the bitrate*seconds estimate preview_config computes -- Settings
    // prefers this once the engine is actually buffering.
    resp.Set("buffer_live_bytes", JsonValue::MakeNum(live_bytes));
    // The engine's own LogGpuTopologyStartup() classification, cached at
    // startup and reported here rather than ombra-ui probing topology a second time — see
    // gputopo.h's StartupGpuSummary comment for why (two independent probes have already been
    // observed disagreeing across sessions on a test machine).
    // Classified against the adapter the pipeline is actually on, not the startup guess:
    // encode.adapter can change without a restart.
    const EncodeAdapter encode_adapter = supervisor.CurrentEncodeAdapter();
    const Topology      topology       = ClassifyForEncoder(gpu_summary, encode_adapter.luid);
    resp.Set("gpu_topology", JsonValue::MakeStr(TopologyLabel(topology)));
    resp.Set("gpu_topology_desc", JsonValue::MakeStr(TopologyDescription(topology)));
    resp.Set("gpu_display_owner", gpu_summary.display_owner_description.empty()
                 ? JsonValue{} : JsonValue::MakeStr(NarrowUtf8(gpu_summary.display_owner_description)));
    resp.Set("encoder_backend", JsonValue::MakeStr(BackendName(encode_adapter.backend)));
    // Why it is on the CPU when that wasn't the pick: only a reason the user can act on.
    if (encode_adapter.backend == EncoderBackend::X264) {
        const std::string code = supervisor.CpuFallbackCode();
        if (code == IVideoEncoder::kFaultDriverTooOld)
            resp.Set("encoder_fallback", JsonValue::MakeStr("driver_too_old"));
        else if (IVideoEncoder::NoHardwareEncoder(code))
            resp.Set("encoder_fallback", JsonValue::MakeStr("no_encoder"));
    }
    // What the running pipeline opened (AV1 falls back to H.264 inside the encoder); absent
    // before the first pipeline build.
    if (const auto params = supervisor.CurrentParams(); params.width > 0)
        resp.Set("encoder_codec", JsonValue::MakeStr(VideoCodecName(params.codec)));
    // The preset the encoder runs, and whether Auto picked it; both absent with no pipeline.
    if (const int preset = supervisor.RunningPreset(); preset > 0) {
        resp.Set("encoder_preset", JsonValue::MakeStr(PresetName(preset)));
        resp.Set("encoder_preset_auto", JsonValue::MakeBool(supervisor.PresetAuto()));
    }
    if (HotkeyRegistry* hk = g_hotkeys_for_engine.load()) {
        const HotkeyStatus hs = hk->Status();
        JsonValue o = JsonValue::MakeObject();
        o.Set("policy", JsonValue::MakeStr(hs.policy));
        o.Set("suspended", JsonValue::MakeBool(hs.suspended));
        JsonValue list = JsonValue::MakeArray();
        for (const auto& b : hs.bindings) {
            JsonValue e = JsonValue::MakeObject();
            e.Set("key", JsonValue::MakeStr(b.key));
            e.Set("spec", JsonValue::MakeStr(b.spec));
            e.Set("ok", JsonValue::MakeBool(b.ok));
            e.Set("backend", b.backend.empty() ? JsonValue{} : JsonValue::MakeStr(b.backend));
            list.arr.push_back(std::move(e));
        }
        o.Set("bindings", std::move(list));
        resp.Set("hotkeys", std::move(o));
    }
    {
        JsonValue gpus = JsonValue::MakeArray();
        for (const auto& g : gpu_summary.recording_gpus) {
            JsonValue o = JsonValue::MakeObject();
            o.Set("vendor", JsonValue::MakeStr(g.vendor));
            o.Set("backend", JsonValue::MakeStr(g.backend));
            o.Set("name", JsonValue::MakeStr(NarrowUtf8(g.description)));
            o.Set("hevc", JsonValue::MakeBool(g.hevc));
            o.Set("av1", JsonValue::MakeBool(g.av1));
            o.Set("av1_align_w", JsonValue::MakeNum(g.av1_align_w));
            o.Set("av1_align_h", JsonValue::MakeNum(g.av1_align_h));
            o.Set("drives_display", JsonValue::MakeBool(g.drives_display));
            if (g.driver_too_old) o.Set("driver_too_old", JsonValue::MakeBool(true));
            if (g.av1_needs_driver) o.Set("av1_needs_driver", JsonValue::MakeBool(true));
            gpus.arr.push_back(std::move(o));
        }
        resp.Set("recording_gpus", std::move(gpus));
    }
    resp.Set("encoder_adapter", encode_adapter.description.empty()
                 ? JsonValue{} : JsonValue::MakeStr(NarrowUtf8(encode_adapter.description)));
    if (autotune_ctx) {
        const char* state_str = "idle";
        switch (autotune_ctx->state.load(std::memory_order_acquire)) {
            case AutotuneContext::State::Running: state_str = "running"; break;
            case AutotuneContext::State::Done:     state_str = "done"; break;
            case AutotuneContext::State::Failed:   state_str = "failed"; break;
            case AutotuneContext::State::Idle:     default: break;
        }
        resp.Set("autotune_state", JsonValue::MakeStr(state_str));
        std::lock_guard<std::mutex> lock(autotune_ctx->result_mutex);
        resp.Set("autotune_result", autotune_ctx->last_result);
    }
    // Additive per-pipeline array. Every field above stays sourced from
    // pipeline[0] and keeps meaning what it means today — ombra-ui's existing 2 Hz get_status
    // poll parses this response unmodified against an N-monitor engine. No panel row reads
    // this yet (Advanced-tier surfacing is a later UI change, out of scope here).
    if (all_pipelines) {
        JsonValue pipelines_json = JsonValue::MakeArray();
        for (const auto& mp : *all_pipelines) {
            JsonValue entry = JsonValue::MakeObject();
            entry.Set("device", JsonValue::MakeStr(mp->spec.device));
            entry.Set("suffix", JsonValue::MakeStr(mp->spec.suffix));
            entry.Set("armed", JsonValue::MakeBool(mp->supervisor->Armed()));
            entry.Set("rebuild_count",
                      JsonValue::MakeNum(static_cast<double>(mp->supervisor->RebuildCount())));
            double pipeline_live_bytes = static_cast<double>(mp->ring.LiveBytes());
            double pipeline_fill_pct = 0.0;
            if (mp->ring.Capacity() > 0) {
                pipeline_fill_pct = (pipeline_live_bytes / mp->ring.Capacity()) * 100.0;
            }
            entry.Set("buffer_fill_pct", JsonValue::MakeNum(pipeline_fill_pct));
            entry.Set("buffer_live_bytes", JsonValue::MakeNum(pipeline_live_bytes));
            entry.Set("frames", FrameHealthJson(CountFrames(mp->ring, cfg.buffer_seconds)));
            pipelines_json.arr.push_back(std::move(entry));
        }
        resp.Set("pipelines", std::move(pipelines_json));
    }
    if (memory) {
        // Ring sizes (capacity + overshoot per ring, the most they take), not fill -- MemoryLayout.
        JsonValue m = JsonValue::MakeObject();
        m.Set("video_pipelines", JsonValue::MakeNum(static_cast<double>(memory->video_pipelines)));
        m.Set("video_capacity_bytes", JsonValue::MakeNum(static_cast<double>(memory->sizing.video_capacity)));
        m.Set("video_overshoot_bytes", JsonValue::MakeNum(static_cast<double>(memory->sizing.video_overshoot)));
        m.Set("audio_sources", JsonValue::MakeNum(static_cast<double>(memory->audio_sources)));
        m.Set("audio_capacity_bytes", JsonValue::MakeNum(static_cast<double>(memory->sizing.audio_capacity)));
        m.Set("audio_overshoot_bytes", JsonValue::MakeNum(static_cast<double>(memory->sizing.audio_overshoot)));
        m.Set("file_backed", JsonValue::MakeBool(memory->file_backed));
        // What the rings hold in memory right now: they commit as footage arrives and are
        // freed a buffer length after a disarm, so this is below capacity + overshoot until
        // the buffer has filled once. The UI's engine baseline is private bytes minus these.
        if (all_pipelines) {
            size_t video_committed = 0;
            if (!memory->file_backed)
                for (const auto& mp : *all_pipelines) video_committed += mp->ring.CommittedBytes();
            m.Set("video_committed_bytes", JsonValue::MakeNum(static_cast<double>(video_committed)));
        }
        if (save_ctx.audio)
            m.Set("audio_committed_bytes", JsonValue::MakeNum(static_cast<double>(save_ctx.audio->CommittedBytes())));
        resp.Set("memory", std::move(m));
    }
    return resp;
}

JsonValue PipeRequest::OnSaveNow() {
    // The toast follows its rows, read as the save starts (engine.cpp ReplayFeedback).
    const StartSaveFeedback feedback = save_feedback;
    config_lock.unlock();
    const std::vector<SaveContext*> contexts = Contexts();
    // Wait only on this pipe worker. Hotkeys dispatch the same operation without waiting.
    const auto result = SaveReplay(contexts, feedback).get();
    JsonValue resp = JsonValue::MakeObject();
    JsonValue monitors = JsonValue::MakeArray();
    std::wstring first_path;
    bool any_saved = false;
    for (size_t i = 0; i < result.monitors.size(); ++i) {
        const auto& monitor = result.monitors[i];
        JsonValue entry = JsonValue::MakeObject();
        entry.Set("monitor", JsonValue::MakeStr(contexts[i]->monitor_device));
        entry.Set("reason", JsonValue::MakeStr(SaveOutcomeName(monitor.outcome)));
        entry.Set("path", monitor.path.empty() ? JsonValue{} : JsonValue::MakeStr(NarrowUtf8(monitor.path)));
        JsonValue paths = JsonValue::MakeArray();
        for (const std::wstring& path : monitor.paths) paths.arr.push_back(JsonValue::MakeStr(NarrowUtf8(path)));
        entry.Set("paths", std::move(paths));
        entry.Set("fell_back", JsonValue::MakeBool(monitor.fell_back));
        if (!monitor.paths.empty()) {
            any_saved = true;
            if (first_path.empty()) first_path = monitor.path;
        }
        monitors.arr.push_back(std::move(entry));
    }
    resp.Set("monitors", std::move(monitors));
    resp.Set("saved", JsonValue::MakeBool(any_saved));
    resp.Set("reason", JsonValue::MakeStr(SaveOutcomeName(result.outcome)));
    resp.Set("path", first_path.empty() ? JsonValue{} : JsonValue::MakeStr(NarrowUtf8(first_path)));
    if (result.outcome == SaveOutcome::kSaved) resp.Set("error", JsonValue{});
    else resp.Set("error", JsonValue::MakeStr(
        result.outcome == SaveOutcome::kBusy ? "a save is already in progress"
        : result.outcome == SaveOutcome::kNothingNew && result.down_seconds > 0
            ? "nothing to save: recording is down and Ombra keeps trying to start it again"
        : result.outcome == SaveOutcome::kNothingNew ? "nothing new to save: under 1 s of footage"
        : "one or more monitors could not be saved completely - see monitor results and the log"));
    return resp;
}

JsonValue PipeRequest::OnScreenshot() {
    JsonValue resp = JsonValue::MakeObject();
    if (!screenshot_ctx) {
        resp.Set("ok", JsonValue::MakeBool(false));
        resp.Set("error", JsonValue::MakeStr("screenshot worker not available"));
        return resp;
    }
    if (!supervisor.Armed()) {
        resp.Set("ok", JsonValue::MakeBool(false));
        resp.Set("error", JsonValue::MakeStr("not currently recording — nothing to capture"));
        return resp;
    }
    const auto [root, per_game] = ReadLiveConfig(cfg, [](const Config& c) {
        return std::pair(c.output_root, c.output_per_game_folders);
    });
    RequestScreenshot(screenshot_ctx, &supervisor, &controller, root, per_game, L"out\\ombra_shot.png");
    resp.Set("ok", JsonValue::MakeBool(true));
    return resp;
}

// Buffer On/Off, driven from the overlay's Instant Replay tile — replaces the old Home-screen
// pattern of set_config'ing capture.mode to fake a pause (that conflated "desktop vs game
// mode" with "armed vs disarmed"). Fans out across every monitor pipeline, same as
// hotkeys.toggle_buffer's handler in wmain, since arm/disarm is a mode decision,
// not a per-monitor one.
JsonValue PipeRequest::OnSetArmed() {
    JsonValue resp = JsonValue::MakeObject();
    const JsonValue* armed_v = req.Find("armed");
    if (!armed_v || armed_v->type != JsonValue::Type::Bool) {
        resp.Set("ok", JsonValue::MakeBool(false));
        resp.Set("error", JsonValue::MakeStr("missing or non-bool \"armed\" parameter"));
        return resp;
    }
    const bool armed = armed_v->b;
    // The switch, not the pipelines: the controller fans it out and decides, with When/What,
    // whether anything records right now (a switched-on buffer can be waiting for a game).
    controller.SetUserEnabled(armed);
    if (tray) tray->SetTooltip(TrayTooltip(armed));
    resp.Set("ok", JsonValue::MakeBool(true));
    resp.Set("armed", JsonValue::MakeBool(armed));
    return resp;
}

namespace {

JsonValue InternalResult(bool ok, const char* error = nullptr) {
    JsonValue resp = JsonValue::MakeObject();
    resp.Set("ok", JsonValue::MakeBool(ok));
    if (error) resp.Set("error", JsonValue::MakeStr(error));
    return resp;
}

}  // namespace

// The overlay's Record: answered as soon as it starts, before its first frame (the toasts tell how
// it went), so the overlay never waits out kRecordStartSeconds.
JsonValue PipeRequest::OnMyRecordStart() {
    const int64_t start_qpc = QpcNow();
    if (!api || !api->recordings) return InternalResult(false, "this engine takes no recordings");
    const JsonValue* before_v = req.Find("before");
    if (before_v && (before_v->type != JsonValue::Type::Number || !std::isfinite(before_v->num) || before_v->num < 0))
        return InternalResult(false, "\"before\" is seconds: a number, 0 or more");
    RecordRequest request;
    request.start_qpc      = start_qpc;
    request.before_seconds = before_v ? before_v->num : 0;
    const Recordings::Started started =
        StartHeldRecording(*api->recordings, controller, Contexts(), kUserRecordingApp, std::move(request),
                           api->user_record_feedback ? api->user_record_feedback() : RecordFeedback{});
    if (started.refusal == Recordings::Refusal::kClosed) return InternalResult(false, "Ombra is exiting");
    JsonValue resp = InternalResult(true);
    // Already recording: the one running, which a double click must not stop.
    resp.Set("recording", JsonValue::MakeNum(static_cast<double>(started.id)));
    return resp;
}

// Stops the user's own recording without waiting for its files: its toast says how it ended.
JsonValue PipeRequest::OnMyRecordStop() {
    if (!api || !api->recordings) return InternalResult(false, "this engine takes no recordings");
    // ok only for one still running: one already ended on its own (disk low) is just collected here.
    const auto group = api->recordings->Stop(kUserRecordingApp, 0);
    const bool running = group && group->Done().wait_for(std::chrono::seconds(0)) != std::future_status::ready;
    return InternalResult(running, running ? nullptr : "no recording of yours is running");
}

// The user stops an app's recording (its Stop in the overlay): the app's record_stop then answers
// with end "user".
JsonValue PipeRequest::OnStopAppRecording() {
    const JsonValue* id_v = req.Find("recording");
    if (!id_v || id_v->type != JsonValue::Type::Number || !(id_v->num >= 1) || id_v->num != std::floor(id_v->num) ||
        id_v->num > 9007199254740991.0)
        return InternalResult(false, "\"recording\" is a recording's id");
    if (!api || !api->recordings) return InternalResult(false, "this engine takes no recordings");
    return InternalResult(api->recordings->StopByUser(static_cast<uint64_t>(id_v->num)), nullptr);
}

// The user picked add-on `addon`'s clip action `action` on the clip at `path`: answered once the
// add-on started (or why it didn't); how the run ends is the add-on host's to report.
JsonValue PipeRequest::OnAddonRun() {
    if (!api || !api->addons) return InternalResult(false, "this engine runs no add-ons");
    const JsonValue* addon  = req.Find("addon");
    const JsonValue* action = req.Find("action");
    const JsonValue* path   = req.Find("path");
    for (const JsonValue* v : {addon, action, path})
        if (!v || v->type != JsonValue::Type::String || v->str.empty())
            return InternalResult(false, "expected {\"addon\", \"action\", \"path\"} strings");
    std::string error;
    const bool  started = api->addons->RunClipAction(addon->str, action->str, WideFromUtf8(path->str), error);
    return InternalResult(started, started ? nullptr : error.c_str());
}

JsonValue PipeRequest::OnAddonRuns() {
    JsonValue resp = JsonValue::MakeObject();
    JsonValue runs = JsonValue::MakeArray();
    JsonValue failures = JsonValue::MakeArray();
    // Read before the failures: one that comes in between is then told again by the next answer.
    const double ended = static_cast<double>(api && api->addons ? api->addons->EndedRuns() : 0);
    if (api && api->addons) {
        for (const AddonFailure& f : api->addons->Failures()) {
            JsonValue failure = JsonValue::MakeObject();
            failure.Set("addon", JsonValue::MakeStr(f.id));
            failure.Set("action", JsonValue::MakeStr(f.action));
            failure.Set("path", JsonValue::MakeStr(NarrowUtf8(f.clip)));
            failure.Set("reason", JsonValue::MakeStr(f.reason));
            failures.arr.push_back(std::move(failure));
        }
        for (const AddonRunInfo& r : api->addons->Runs()) {
            JsonValue run = JsonValue::MakeObject();
            run.Set("addon", JsonValue::MakeStr(r.id));
            run.Set("name", JsonValue::MakeStr(r.name));
            run.Set("action", JsonValue::MakeStr(r.action));
            run.Set("path", JsonValue::MakeStr(NarrowUtf8(r.clip)));
            run.Set("fraction", r.fraction < 0 ? JsonValue() : JsonValue::MakeNum(r.fraction));
            run.Set("text", JsonValue::MakeStr(r.text));
            run.Set("waiting", JsonValue::MakeNum(static_cast<double>(r.waiting)));
            runs.arr.push_back(std::move(run));
        }
    }
    resp.Set("ok", JsonValue::MakeBool(true));
    resp.Set("runs", std::move(runs));
    resp.Set("failures", std::move(failures));
    resp.Set("ended", JsonValue::MakeNum(ended));
    return resp;
}

// An add-on's picture, for the overlay to read. `icon_time` changes when the file does: a linked
// folder's picture can change at the same path.
static void SetAddonIcon(JsonValue& entry, const std::wstring& icon) {
    if (icon.empty()) return;
    entry.Set("icon", JsonValue::MakeStr(NarrowUtf8(icon)));
    std::error_code ec;
    const auto      time = std::filesystem::last_write_time(icon, ec).time_since_epoch();
    if (ec) return;
    entry.Set("icon_time", JsonValue::MakeNum(static_cast<double>(
                               std::chrono::duration_cast<std::chrono::milliseconds>(time).count())));
}

// The clip menu's Add-ons submenu: what each add-on offers and whether it would start.
JsonValue PipeRequest::OnAddonClipActions() {
    JsonValue list = JsonValue::MakeArray();
    if (api && api->addons) {
        for (const AddonClipActions& a : api->addons->ClipActions()) {
            JsonValue entry = JsonValue::MakeObject();
            entry.Set("addon", JsonValue::MakeStr(a.id));
            entry.Set("name", JsonValue::MakeStr(a.name));
            JsonValue actions = JsonValue::MakeArray();
            for (const AddonClipAction& c : a.actions) {
                JsonValue action = JsonValue::MakeObject();
                action.Set("id", JsonValue::MakeStr(c.id));
                action.Set("title", JsonValue::MakeStr(c.title));
                actions.arr.push_back(std::move(action));
            }
            entry.Set("actions", std::move(actions));
            entry.Set("dev", JsonValue::MakeBool(a.dev));
            SetAddonIcon(entry, a.icon);
            const char* state = a.state == AddonActionsState::kOff          ? "off"
                                : a.state == AddonActionsState::kCrashed      ? "crashed"
                                : a.state == AddonActionsState::kNotAllowed   ? "not_allowed"
                                : a.state == AddonActionsState::kNeedsSetting ? "needs_setting"
                                : a.state == AddonActionsState::kOutdated     ? "outdated"
                                                                              : "ready";
            entry.Set("state", JsonValue::MakeStr(state));
            list.arr.push_back(std::move(entry));
        }
    }
    JsonValue resp = JsonValue::MakeObject();
    resp.Set("ok", JsonValue::MakeBool(true));
    resp.Set("addons", std::move(list));
    return resp;
}

namespace {

const char* AddonListStateName(AddonListState s) {
    switch (s) {
    case AddonListState::kReady:        return "ready";
    case AddonListState::kTooNew:       return "too_new";
    case AddonListState::kOutdated:     return "outdated";
    case AddonListState::kNotAllowed:   return "not_allowed";
    case AddonListState::kCrashed:      return "crashed";
    case AddonListState::kTurnedOff:    return "off";
    case AddonListState::kNeedsSetting: return "needs_setting";
    case AddonListState::kBroken:       return "broken";
    }
    return "ready";
}

const char* AddonSettingKindName(AddonSettingKind k) {
    switch (k) {
    case AddonSettingKind::kCheckbox: return "checkbox";
    case AddonSettingKind::kNumber:   return "number";
    case AddonSettingKind::kDropdown: return "dropdown";
    case AddonSettingKind::kText:     return "text";
    case AddonSettingKind::kTemplate: return "template";
    case AddonSettingKind::kInfo:     return "info";
    case AddonSettingKind::kEvent:    return "event";
    }
    return "info";
}

// A declared setting as the page draws it: the manifest's own fields, its text in Ombra's language.
JsonValue AddonSettingJson(const AddonSetting& s) {
    JsonValue out = JsonValue::MakeObject();
    out.Set("id", JsonValue::MakeStr(s.id));
    out.Set("type", JsonValue::MakeStr(AddonSettingKindName(s.kind)));
    out.Set("title", JsonValue::MakeStr(s.title));
    if (!s.description.empty()) out.Set("description", JsonValue::MakeStr(s.description));
    if (s.kind == AddonSettingKind::kInfo) return out;
    out.Set("default", s.def);
    if (s.kind == AddonSettingKind::kNumber) {
        out.Set("min", JsonValue::MakeNum(s.min));
        out.Set("max", JsonValue::MakeNum(s.max));
        out.Set("step", JsonValue::MakeNum(s.step));
    } else if (s.kind == AddonSettingKind::kDropdown) {
        JsonValue options = JsonValue::MakeArray();
        for (const AddonSettingOption& o : s.options) {
            JsonValue option = JsonValue::MakeObject();
            option.Set("value", JsonValue::MakeStr(o.value));
            option.Set("title", JsonValue::MakeStr(o.title));
            options.arr.push_back(std::move(option));
        }
        out.Set("options", std::move(options));
    } else if (s.kind == AddonSettingKind::kText || s.kind == AddonSettingKind::kTemplate) {
        if (s.kind == AddonSettingKind::kTemplate) {
            JsonValue variables = JsonValue::MakeArray();
            for (const AddonSettingOption& o : s.options) {
                JsonValue variable = JsonValue::MakeObject();
                variable.Set("id", JsonValue::MakeStr(o.value));
                variable.Set("title", JsonValue::MakeStr(o.title));
                variable.Set("sample", JsonValue::MakeStr(o.sample));
                variables.arr.push_back(std::move(variable));
            }
            out.Set("variables", std::move(variables));
        }
        out.Set("max_length", JsonValue::MakeNum(static_cast<double>(s.max_length)));
        out.Set("required", JsonValue::MakeBool(s.required));
    } else if (s.kind == AddonSettingKind::kEvent) {
        out.Set("kind", JsonValue::MakeStr(MarkerTypeName(s.marker)));
        out.Set("important", JsonValue::MakeBool(s.important));
    }
    return out;
}

JsonValue ScopeNames(AddonScopes set) {
    JsonValue names = JsonValue::MakeArray();
    for (uint32_t bit = 1; bit; bit <<= 1)
        if (set & bit) names.arr.push_back(JsonValue::MakeStr(AddonScopeName(static_cast<AddonScope>(bit))));
    return names;
}

// A game's settings as the page draws them, with the picture it has in the Games list.
JsonValue AddonGameJson(const AddonGameSettings& g, const std::vector<GameEntry>& games) {
    JsonValue out = JsonValue::MakeObject();
    out.Set("game", JsonValue::MakeStr(g.game));
    out.Set("title", JsonValue::MakeStr(g.title));
    if (!g.description.empty()) out.Set("description", JsonValue::MakeStr(g.description));
    out.Set("switch", JsonValue::MakeStr(g.switch_id));
    JsonValue ids = JsonValue::MakeArray();
    for (const std::string& id : g.settings) ids.arr.push_back(JsonValue::MakeStr(id));
    out.Set("settings", std::move(ids));
    for (const GameEntry& e : games) {
        // The user's own entry is the exe itself; a launcher's is a folder, under the game's name.
        const std::string path = NarrowUtf8(e.path);
        const bool        exe  = SameFileName(path.substr(path.find_last_of('\\') + 1), g.game);
        if (!exe && !SameFileName(NarrowUtf8(e.name), g.name)) continue;
        const std::string icon = !e.icon.empty() ? NarrowUtf8(e.icon) : exe ? path : std::string();
        if (icon.empty()) continue;
        out.Set("icon", JsonValue::MakeStr(icon));
        break;
    }
    return out;
}

// The games an add-on starts with, to show: its manifest names exes. One with settings of its own
// has a title there, one whose exe says too little goes by its title, any other by the exe's name;
// kAddonAnyGame stays.
JsonValue GameTitles(const AddonManifest& m) {
    JsonValue titles = JsonValue::MakeArray();
    for (std::string name : m.games) {
        const auto own = std::find_if(m.game_settings.begin(), m.game_settings.end(), [&](const AddonGameSettings& g) {
            return SameFileName(g.game, name);
        });
        if (own != m.game_settings.end()) name = own->title;
        else if (_stricmp(name.c_str(), "cs2.exe") == 0) name = "Counter-Strike 2";
        else if (name.size() > 4 && _stricmp(name.c_str() + name.size() - 4, ".exe") == 0) name.resize(name.size() - 4);
        titles.arr.push_back(JsonValue::MakeStr(std::move(name)));
    }
    return titles;
}

}  // namespace

// The Add-ons page: every add-on, what it declares and where it stands. Values are config's.
JsonValue PipeRequest::OnAddonList() {
    JsonValue  list      = JsonValue::MakeArray();
    const auto set_newer = [](JsonValue& entry, const AddonNewer& newer) {
        if (!newer.version.empty()) entry.Set("newer", JsonValue::MakeStr(newer.version));
        if (newer.blocked.empty()) return;
        entry.Set("blocked", JsonValue::MakeStr(newer.blocked));
        entry.Set("needs_ombra", JsonValue::MakeStr(newer.needs_ombra));
    };
    if (api && api->addons) {
        for (const AddonListing& a : api->addons->List()) {
            const AddonManifest& m     = a.manifest;
            JsonValue            entry = JsonValue::MakeObject();
            entry.Set("addon", JsonValue::MakeStr(m.id));
            entry.Set("state", JsonValue::MakeStr(AddonListStateName(a.state)));
            entry.Set("dev", JsonValue::MakeBool(a.dev));
            if (a.dev) entry.Set("folder", JsonValue::MakeStr(NarrowUtf8(a.dev_folder)));
            if (a.bundled) entry.Set("bundled", JsonValue::MakeBool(true));
            if (!a.error.empty()) entry.Set("error", JsonValue::MakeStr(a.error));
            if (a.state == AddonListState::kBroken) {
                list.arr.push_back(std::move(entry));
                continue;
            }
            entry.Set("name", JsonValue::MakeStr(m.name));
            entry.Set("author", JsonValue::MakeStr(m.author));
            entry.Set("version", JsonValue::MakeStr(AddonVersionText(m.version)));
            entry.Set("description", JsonValue::MakeStr(m.description));
            SetAddonIcon(entry, a.icon);
            entry.Set("access", JsonValue::MakeStr(m.access == AddonAccess::kFull ? "full" : "confined"));
            if (!a.missing_setting.empty()) entry.Set("missing_setting", JsonValue::MakeStr(a.missing_setting));
            if (a.cs2_restart) entry.Set("cs2_restart", JsonValue::MakeBool(true));
            if (!a.link.empty()) {
                entry.Set("link", JsonValue::MakeStr(a.link));
                if (api->addon_catalog) set_newer(entry, api->addon_catalog->NewerRelease(a.link, m.id, m.version));
            } else if (!a.dev && !a.source.empty() && a.source == NarrowUtf8(AddonCatalogSource())) {
                // From the catalog: it may update by itself ("updates"), else waits on Update.
                entry.Set("catalog", JsonValue::MakeBool(true));
                entry.Set("updates", JsonValue::MakeBool(a.updates));
                if (api->addon_catalog) set_newer(entry, api->addon_catalog->NewerInCatalog(m.id, m.version));
            }
            // What the installed version needs, also when a newer one is blocked too.
            if (a.state == AddonListState::kTooNew)
                entry.Set("needs_ombra", JsonValue::MakeStr(AddonNeedsOmbra(m.min_ombra, api->addons->Platform())));
            JsonValue actions = JsonValue::MakeArray();
            for (const AddonClipAction& c : m.clip_actions) actions.arr.push_back(JsonValue::MakeStr(c.title));
            entry.Set("clip_actions", std::move(actions));
            entry.Set("games", GameTitles(m));
            entry.Set("on_save", JsonValue::MakeBool(HasTrigger(m.triggers, AddonTrigger::kClipSaved)));
            entry.Set("desktop", JsonValue::MakeBool(HasTrigger(m.triggers, AddonTrigger::kDesktop)));
            if (a.always) entry.Set("always", JsonValue::MakeBool(true));
            entry.Set("scopes", ScopeNames(m.scopes));
            JsonValue settings = JsonValue::MakeArray();
            for (const AddonSetting& s : m.settings) settings.arr.push_back(AddonSettingJson(s));
            entry.Set("settings", std::move(settings));
            if (!m.game_settings.empty()) {
                const GameLibrary* library = g_games_for_engine.load(std::memory_order_acquire);
                const std::vector<GameEntry> games = library ? library->Games() : std::vector<GameEntry>{};
                JsonValue per_game = JsonValue::MakeArray();
                for (const AddonGameSettings& g : m.game_settings) per_game.arr.push_back(AddonGameJson(g, games));
                entry.Set("game_settings", std::move(per_game));
            }
            list.arr.push_back(std::move(entry));
        }
    }
    JsonValue resp = JsonValue::MakeObject();
    resp.Set("ok", JsonValue::MakeBool(true));
    resp.Set("addons", std::move(list));
    return resp;
}

// The panels to arrange. Where each one goes is config's ui.hud_layout.
JsonValue PipeRequest::OnAddonPanels() {
    AddonPanelList found;
    if (api && api->addons) found = api->addons->ListPanels();
    JsonValue list = JsonValue::MakeArray();
    for (AddonPanelList::Item& p : found.panels) {
        JsonValue entry = JsonValue::MakeObject();
        entry.Set("addon", JsonValue::MakeStr(std::move(p.addon)));
        entry.Set("id", JsonValue::MakeStr(std::move(p.id)));
        entry.Set("name", JsonValue::MakeStr(std::move(p.name)));
        if (!p.title.empty()) entry.Set("title", JsonValue::MakeStr(std::move(p.title)));
        entry.Set("folder", JsonValue::MakeStr(NarrowUtf8(p.dir)));
        entry.Set("up", JsonValue::MakeBool(p.up));
        if (p.desktop) entry.Set("desktop", JsonValue::MakeBool(true));
        if (p.panel.type == JsonValue::Type::Object) entry.Set("panel", std::move(p.panel));
        list.arr.push_back(std::move(entry));
    }
    JsonValue resp = JsonValue::MakeObject();
    resp.Set("ok", JsonValue::MakeBool(true));
    if (!found.game.empty()) {
        JsonValue game = JsonValue::MakeObject();
        game.Set("exe", JsonValue::MakeStr(std::move(found.game)));
        game.Set("name", JsonValue::MakeStr(std::move(found.game_name)));
        if (found.game_window) game.Set("window", JsonValue::MakeNum(static_cast<double>(found.game_window)));
        resp.Set("game", std::move(game));
    }
    resp.Set("panels", std::move(list));
    return resp;
}

JsonValue PipeRequest::OnPanelsHold() {
    if (!api || !api->addons) return InternalResult(false, "this engine runs no add-ons");
    const JsonValue* on = req.Find("on");
    if (!on || on->type != JsonValue::Type::Bool) return InternalResult(false, "expected {\"on\":bool}");
    const JsonValue* settings = req.Find("settings");
    if (settings && settings->type != JsonValue::Type::Object) return InternalResult(false, "\"settings\" must be an object");
    if (!caller || !caller->connection) return InternalResult(false, "no connection to hold them for");
    api->addons->HoldPanels(caller->connection, on->b, settings ? *settings : JsonValue{});
    return InternalResult(true, nullptr);
}

JsonValue PipeRequest::OnPanelPress() {
    if (!api || !api->addons) return InternalResult(false, "this engine runs no add-ons");
    const JsonValue *addon = req.Find("addon"), *panel = req.Find("panel"), *button = req.Find("button");
    for (const JsonValue* v : {addon, panel, button})
        if (!v || v->type != JsonValue::Type::String)
            return InternalResult(false, "expected {\"addon\":string, \"panel\":string, \"button\":string}");
    const bool ok = api->addons->PressPanelButton(addon->str, panel->str, button->str);
    return InternalResult(ok, ok ? nullptr : "no such button to press now");
}

JsonValue PipeRequest::OnAddonSetEnabled() {
    if (!api || !api->addons) return InternalResult(false, "this engine runs no add-ons");
    const JsonValue* addon   = req.Find("addon");
    const JsonValue* enabled = req.Find("enabled");
    if (!addon || addon->type != JsonValue::Type::String || !enabled || enabled->type != JsonValue::Type::Bool)
        return InternalResult(false, "expected {\"addon\":string, \"enabled\":bool}");
    std::string error;
    const bool  ok = api->addons->SetEnabled(addon->str, enabled->b, error);
    return InternalResult(ok, ok ? nullptr : error.c_str());
}

JsonValue PipeRequest::OnAddonSetUpdates() {
    if (!api || !api->addons) return InternalResult(false, "this engine runs no add-ons");
    const JsonValue* addon   = req.Find("addon");
    const JsonValue* updates = req.Find("updates");
    if (!addon || addon->type != JsonValue::Type::String || !updates || updates->type != JsonValue::Type::Bool)
        return InternalResult(false, "expected {\"addon\":string, \"updates\":bool}");
    std::string error;
    const bool  ok = api->addons->SetUpdates(addon->str, updates->b, error);
    return InternalResult(ok, ok ? nullptr : error.c_str());
}

// The Add-ons page's "Check for updates": what the scheduled check does, now.
JsonValue PipeRequest::OnAddonCheckUpdates() {
    if (!api || !api->addons || !api->addon_catalog) return InternalResult(false, "this engine has no add-on catalog");
    const bool updates_on = ReadLiveConfig(cfg, [](const Config& c) { return c.updates_addons; });
    const AddonCatalogService::UpdateCheck check = api->addon_catalog->CheckUpdates(updates_on);
    api->addon_catalog->CheckLinkReleases();
    JsonValue resp = InternalResult(true);
    if (!check.fetch.ok) resp.Set("fetch_error", JsonValue::MakeStr(check.fetch.error));
    JsonValue installed = JsonValue::MakeArray();
    for (const std::string& s : check.installed) installed.arr.push_back(JsonValue::MakeStr(s));
    resp.Set("installed", std::move(installed));
    return resp;
}

JsonValue PipeRequest::OnAddonUnlink() {
    if (!api || !api->addons) return InternalResult(false, "this engine runs no add-ons");
    const JsonValue* addon = req.Find("addon");
    if (!addon || addon->type != JsonValue::Type::String) return InternalResult(false, "expected {\"addon\"}");
    std::string error;
    const bool  ok = api->addons->UnlinkDev(addon->str, error);
    return InternalResult(ok, ok ? nullptr : error.c_str());
}

// Install from a folder, or from the catalog ({"addon", "version"} as addon_catalog listed it:
// downloaded first, so it may take minutes; addon_fetch_cancel ends it). The add-on as its access
// card shows it, copied aside under "token".
JsonValue AddonOfferJson(const AddonInstallOffer& offer);
JsonValue PipeRequest::OnAddonInstallOffer() {
    if (!api || !api->addons) return InternalResult(false, "this engine runs no add-ons");
    const JsonValue*                 folder  = req.Find("folder");
    const JsonValue*                 addon   = req.Find("addon");
    const JsonValue*                 version = req.Find("version");
    std::string                      error;
    std::optional<AddonInstallOffer> offer;
    if (folder && folder->type == JsonValue::Type::String && !folder->str.empty()) {
        offer = api->addons->OfferInstall(WideFromUtf8(folder->str), error);
    } else if (addon && addon->type == JsonValue::Type::String && version && version->type == JsonValue::Type::String) {
        if (!api->addon_catalog) return InternalResult(false, "this engine has no add-on catalog");
        // "source": the kept list addon_catalog listed it under; none for the catalog's own.
        const JsonValue* source = req.Find("source");
        offer = api->addon_catalog->Offer(addon->str, version->str,
                                          source && source->type == JsonValue::Type::String ? source->str : std::string(),
                                          error);
    } else {
        return InternalResult(false, "expected {\"folder\"}, an absolute path, or {\"addon\", \"version\"}");
    }
    if (!offer) return InternalResult(false, error.c_str());
    return AddonOfferJson(*offer);
}

// An install offer as the access card reads it.
JsonValue AddonOfferJson(const AddonInstallOffer& offer) {
    const AddonManifest& m    = offer.manifest;
    JsonValue            resp = InternalResult(true);
    resp.Set("token", JsonValue::MakeStr(offer.token));
    resp.Set("addon", JsonValue::MakeStr(m.id));
    resp.Set("name", JsonValue::MakeStr(m.name));
    resp.Set("author", JsonValue::MakeStr(m.author));
    resp.Set("version", JsonValue::MakeStr(AddonVersionText(m.version)));
    resp.Set("description", JsonValue::MakeStr(m.description));
    SetAddonIcon(resp, offer.icon);
    resp.Set("access", JsonValue::MakeStr(m.access == AddonAccess::kFull ? "full" : "confined"));
    resp.Set("scopes", ScopeNames(m.scopes));
    if (offer.replaces) {
        resp.Set("replaces", JsonValue::MakeStr(AddonVersionText(*offer.replaces)));
        resp.Set("new_scopes", ScopeNames(offer.new_scopes));
        resp.Set("new_full_access", JsonValue::MakeBool(offer.new_full_access));
        resp.Set("new_on_save", JsonValue::MakeBool(offer.new_on_save));
    }
    JsonValue actions = JsonValue::MakeArray();
    for (const AddonClipAction& c : m.clip_actions) actions.arr.push_back(JsonValue::MakeStr(c.title));
    resp.Set("clip_actions", std::move(actions));
    resp.Set("games", GameTitles(m));
    resp.Set("on_save", JsonValue::MakeBool(HasTrigger(m.triggers, AddonTrigger::kClipSaved)));
    resp.Set("desktop", JsonValue::MakeBool(HasTrigger(m.triggers, AddonTrigger::kDesktop)));
    resp.Set("settings", JsonValue::MakeNum(static_cast<double>(m.settings.size())));
    return resp;
}

JsonValue PipeRequest::OnAddonInstall() {
    if (!api || !api->addons) return InternalResult(false, "this engine runs no add-ons");
    const JsonValue* token = req.Find("token");
    if (!token || token->type != JsonValue::Type::String) return InternalResult(false, "expected {\"token\"}");
    std::string id, error;
    if (!api->addons->Install(token->str, id, error)) return InternalResult(false, error.c_str());
    JsonValue resp = InternalResult(true);
    resp.Set("addon", JsonValue::MakeStr(id));
    return resp;
}

// The catalog's add-ons, the newest version of each this Ombra runs, its text in Ombra's language;
// {"refresh": true} fetches it first (seconds), {"icons": true} the pictures an earlier reply's
// "icons_missing" said aren't here yet. "missing": nothing is published at its address.
JsonValue PipeRequest::OnAddonCatalog() {
    if (!api || !api->addons || !api->addon_catalog) return InternalResult(false, "this engine has no add-on catalog");
    const auto asked = [&](const char* key) {
        const JsonValue* v = req.Find(key);
        return v && v->type == JsonValue::Type::Bool && v->b;
    };
    if (asked("icons")) api->addon_catalog->FetchIcons();
    const AddonCatalogService::Listing listing = api->addon_catalog->List(asked("refresh"));
    bool      icons_missing = false;
    JsonValue resp          = InternalResult(true);
    if (!listing.fetch.ok) resp.Set("fetch_error", JsonValue::MakeStr(listing.fetch.error));
    if (listing.fetch.missing) resp.Set("missing", JsonValue::MakeBool(true));
    JsonValue         list     = JsonValue::MakeArray();
    const std::string language = api->addons->Language();
    // Each add-on once per source ("source": the kept list's id; none for the catalog's own), so a
    // list may carry an id the catalog has too.
    const auto add = [&](const AddonCatalog& catalog, const std::string& source) {
        std::vector<std::string> seen;
        for (const AddonCatalogEntry& e : catalog.entries) {
            if (std::find(seen.begin(), seen.end(), e.id) != seen.end()) continue;
            seen.push_back(e.id);
            // One this Ombra can't run is listed all the same, with why.
            const auto [newest, fit] = BrowseAddonEntry(catalog, e.id);
            const AddonCatalogText text = LocalizedCatalogText(*newest, language);
            JsonValue              item = JsonValue::MakeObject();
            if (!source.empty()) item.Set("source", JsonValue::MakeStr(source));
            // A shared list's pictures are never fetched.
            if (const std::wstring icon = source.empty() ? AddonCatalogIconPath(*newest) : std::wstring(); !icon.empty()) {
                if (GetFileAttributesW(icon.c_str()) != INVALID_FILE_ATTRIBUTES)
                    item.Set("icon", JsonValue::MakeStr(NarrowUtf8(icon)));
                else
                    icons_missing = true;
            }
            if (!newest->access.empty()) item.Set("access", JsonValue::MakeStr(newest->access));
            item.Set("addon", JsonValue::MakeStr(newest->id));
            item.Set("version", JsonValue::MakeStr(AddonVersionText(newest->version)));
            item.Set("name", JsonValue::MakeStr(text.name.empty() ? newest->id : text.name));
            item.Set("author", JsonValue::MakeStr(newest->author));
            item.Set("description", JsonValue::MakeStr(text.description));
            if (!newest->group.empty()) item.Set("group", JsonValue::MakeStr(newest->group));
            item.Set("size", JsonValue::MakeNum(static_cast<double>(newest->size)));
            if (newest->published_unix)
                item.Set("published", JsonValue::MakeNum(static_cast<double>(newest->published_unix)));
            if (fit == AddonFit::kOutdated) item.Set("outdated", JsonValue::MakeBool(true));
            if (fit == AddonFit::kTooNew) {
                item.Set("needs_ombra", JsonValue::MakeStr(AddonNeedsOmbra(newest->min_ombra)));
            }
            list.arr.push_back(std::move(item));
        }
    };
    if (listing.catalog) {
        resp.Set("fetched", JsonValue::MakeNum(static_cast<double>(listing.fetched_unix)));
        add(*listing.catalog, {});
        if (icons_missing) resp.Set("icons_missing", JsonValue::MakeBool(true));
    }
    // The kept lists: "url" as people know it, a list in a GitHub repo by its repo.
    JsonValue sources = JsonValue::MakeArray();
    for (const AddonSharedList& l : listing.lists) {
        add(l.catalog, l.id);
        std::string     shown = l.url;
        constexpr char  kRaw[] = "https://raw.githubusercontent.com/";
        if (shown.starts_with(kRaw)) {
            const std::string rest  = shown.substr(sizeof(kRaw) - 1);
            const size_t      slash = rest.find('/');
            const size_t      end   = slash == std::string::npos ? slash : rest.find('/', slash + 1);
            if (end != std::string::npos) shown = "github.com/" + rest.substr(0, end);
        }
        JsonValue s = JsonValue::MakeObject();
        s.Set("id", JsonValue::MakeStr(l.id));
        s.Set("name", JsonValue::MakeStr(l.catalog.name));
        s.Set("author", JsonValue::MakeStr(l.catalog.author));
        s.Set("url", JsonValue::MakeStr(shown));
        sources.arr.push_back(std::move(s));
    }
    resp.Set("sources", std::move(sources));
    resp.Set("addons", std::move(list));
    return resp;
}

// {"link"}: a GitHub repo ("github.com/owner/repo") offers its latest release's add-on, the reply
// an install offer as addon_install_offer's plus "release" (its tag); {"addon"} with it asks only
// for a newer release of that installed add-on. A link to a list (.json) keeps the list: ok, no
// token; addon_catalog lists it. Seconds; addon_fetch_cancel stops it.
JsonValue PipeRequest::OnAddonLink() {
    if (!api || !api->addons || !api->addon_catalog) return InternalResult(false, "this engine has no add-on catalog");
    const JsonValue* link  = req.Find("link");
    const JsonValue* addon = req.Find("addon");
    if (!link || link->type != JsonValue::Type::String) return InternalResult(false, "expected {\"link\"}");
    std::string update;
    if (addon) {
        if (addon->type != JsonValue::Type::String) return InternalResult(false, "\"addon\" must be a string");
        update = addon->str;
    }
    std::string error;
    const auto  r = api->addon_catalog->Link(link->str, update, error);
    if (!r) return InternalResult(false, error.c_str());
    if (!r->offer) return InternalResult(true);
    JsonValue resp = AddonOfferJson(*r->offer);
    resp.Set("release", JsonValue::MakeStr(r->release));
    return resp;
}

// {"list"}: forgets a kept list (its id from addon_catalog's "sources"); its add-ons stay installed.
JsonValue PipeRequest::OnAddonListRemove() {
    if (!api || !api->addon_catalog) return InternalResult(false, "this engine has no add-on catalog");
    const JsonValue* id = req.Find("list");
    if (!id || id->type != JsonValue::Type::String) return InternalResult(false, "expected {\"list\"}");
    std::string error;
    if (!api->addon_catalog->RemoveList(id->str, error)) return InternalResult(false, error.c_str());
    return InternalResult(true);
}

JsonValue PipeRequest::OnAddonFetchCancel() {
    if (api && api->addon_catalog) api->addon_catalog->Cancel();
    return InternalResult(true);
}

JsonValue PipeRequest::OnAddonInstallDrop() {
    if (!api || !api->addons) return InternalResult(false, "this engine runs no add-ons");
    const JsonValue* token = req.Find("token");
    if (!token || token->type != JsonValue::Type::String) return InternalResult(false, "expected {\"token\"}");
    api->addons->DropOffer(token->str);
    return InternalResult(true);
}

// Under the config lock: its stored settings go with it, so a reinstall starts from its defaults.
JsonValue PipeRequest::OnAddonUninstall() {
    if (!api || !api->addons) return InternalResult(false, "this engine runs no add-ons");
    const JsonValue* addon = req.Find("addon");
    if (!addon || addon->type != JsonValue::Type::String) return InternalResult(false, "expected {\"addon\"}");
    std::string error;
    if (!api->addons->Uninstall(addon->str, error)) return InternalResult(false, error.c_str());
    config_lock.lock();
    const auto stored = raw_store ? raw_store->find("addons") : RawConfigMap::iterator{};
    if (raw_store && stored != raw_store->end() && stored->second.type == JsonValue::Type::Object &&
        std::erase_if(stored->second.obj, [&](const auto& kv) { return kv.first == addon->str; }) > 0) {
        if (!SaveRawConfigValues({{"addons", stored->second}}))
            Log::Warn("addons: uninstall: couldn't remove %s's settings from config.json", addon->str.c_str());
        api->addons->SettingsSaved(addon->str, JsonValue{});
    }
    return InternalResult(true);
}

JsonValue PipeRequest::OnAddonCancel() {
    if (!api || !api->addons) return InternalResult(false, "this engine runs no add-ons");
    const JsonValue* addon = req.Find("addon");
    if (!addon || addon->type != JsonValue::Type::String) return InternalResult(false, "expected {\"addon\"}");
    const JsonValue* path = req.Find("path");
    if (path && (path->type != JsonValue::Type::String || path->str.empty()))
        return InternalResult(false, "\"path\" must be a clip's path");
    const bool cancelled = api->addons->Cancel(addon->str, path ? WideFromUtf8(path->str) : std::wstring());
    return InternalResult(cancelled, cancelled ? nullptr : "that add-on isn't running");
}

// An add-on's requests about the run it was started for. The scope was checked by the transport
// (pipe.cpp AddonRefusal); an app has no run.
JsonValue PipeRequest::OnApiClipRead() {
    if (!api || !api->addons || !caller || !caller->addon_run_id) return ApiError("not_allowed", "only an add-on has a clip");
    return api->addons->ClipRead(caller->addon_run_id, req);
}

JsonValue PipeRequest::OnApiClipWrite() {
    if (!api || !api->addons || !caller || !caller->addon_run_id) return ApiError("not_allowed", "only an add-on has a clip");
    return api->addons->ClipWrite(caller->addon_run_id, req);
}

JsonValue PipeRequest::OnApiClipWriteFinish() {
    if (!api || !api->addons || !caller || !caller->addon_run_id) return ApiError("not_allowed", "only an add-on has a clip");
    return api->addons->ClipWriteFinish(caller->addon_run_id, req);
}

JsonValue PipeRequest::OnApiFramePass() {
    if (!api || !api->addons || !caller || !caller->addon_run_id) return ApiError("not_allowed", "only an add-on has a clip");
    return api->addons->FramePass(caller->addon_run_id, req);
}

JsonValue PipeRequest::OnApiProgress() {
    if (!api || !api->addons || !caller || !caller->addon_run_id) return ApiError("not_allowed", "only an add-on has a run");
    return api->addons->Progress(caller->addon_run_id, req);
}

JsonValue PipeRequest::OnApiLog() {
    if (!api || !api->addons || !caller || !caller->addon_run_id) return ApiError("not_allowed", "only an add-on has a run");
    return api->addons->LogText(caller->addon_run_id, req);
}

JsonValue PipeRequest::OnApiFail() {
    if (!api || !api->addons || !caller || !caller->addon_run_id) return ApiError("not_allowed", "only an add-on has a run");
    return api->addons->FailText(caller->addon_run_id, req);
}

JsonValue PipeRequest::OnApiCs2Data() {
    if (!api || !api->addons || !caller || !caller->addon_run_id) return ApiError("not_allowed", "only an add-on has a run");
    return api->addons->Cs2Socket(caller->addon_run_id);
}

JsonValue PipeRequest::OnApiNumbers() {
    if (!api || !api->addons || !caller || !caller->addon_run_id) return ApiError("not_allowed", "only an add-on has a run");
    return api->addons->Numbers(caller->addon_run_id, req);
}

JsonValue PipeRequest::OnApiPanel() {
    if (!api || !api->addons || !caller || !caller->addon_run_id) return ApiError("not_allowed", "only an add-on has a run");
    return api->addons->Panel(caller->addon_run_id, req);
}

JsonValue PipeRequest::OnApiPicture() {
    if (!api || !api->addons || !caller || !caller->addon_run_id) return ApiError("not_allowed", "only an add-on has a run");
    return api->addons->Picture(caller->addon_run_id, req);
}

// A developer's add-on (addon_dev.h), through `ombra addon dev|run`: only Ombra's command line,
// and only with the Developer switch on (the host checks it).
namespace {
const char* NotCommandLine(const PipeCaller* caller) {
    return caller && caller->command_line ? nullptr : "only Ombra's command line can link and run a developer's add-on";
}
}  // namespace

JsonValue PipeRequest::OnApiAddonDev() {
    if (const char* why = NotCommandLine(caller)) return ApiError("not_allowed", why);
    if (!api || !api->addons) return ApiError("unavailable", "this engine runs no add-ons");
    const JsonValue* folder = req.Find("folder");
    if (!folder || folder->type != JsonValue::Type::String || folder->str.empty())
        return ApiError("bad_request", "expected {\"folder\"}, an absolute path");
    AddonManifest m;
    std::string   error;
    if (!api->addons->LinkDev(WideFromUtf8(folder->str), m, error))
        return ApiError(ReadLiveConfig(cfg, [](const Config& c) { return c.developer_addons; }) ? "failed" : "not_allowed",
                        error);
    JsonValue resp = JsonValue::MakeObject();
    resp.Set("addon", JsonValue::MakeStr(m.id));
    resp.Set("name", JsonValue::MakeStr(m.name));
    resp.Set("version", JsonValue::MakeStr(AddonVersionText(m.version)));
    JsonValue scopes = JsonValue::MakeArray();
    for (uint32_t bit = 1; bit; bit <<= 1)
        if (m.scopes & bit) scopes.arr.push_back(JsonValue::MakeStr(AddonScopeName(static_cast<AddonScope>(bit))));
    resp.Set("scopes", std::move(scopes));
    resp.Set("access", JsonValue::MakeStr(m.access == AddonAccess::kFull ? "full" : "confined"));
    JsonValue actions = JsonValue::MakeArray();
    for (const AddonClipAction& a : m.clip_actions) actions.arr.push_back(JsonValue::MakeStr(a.id));
    resp.Set("actions", std::move(actions));
    return resp;
}

JsonValue PipeRequest::OnApiAddonDevRun() {
    if (const char* why = NotCommandLine(caller)) return ApiError("not_allowed", why);
    if (!api || !api->addons) return ApiError("unavailable", "this engine runs no add-ons");
    const JsonValue* addon  = req.Find("addon");
    const JsonValue* path   = req.Find("path");
    const JsonValue* action = req.Find("action");
    const JsonValue* game   = req.Find("game");  // instead of a clip: as that game would start it
    const auto       text   = [](const JsonValue* v) { return v && v->type == JsonValue::Type::String; };
    if (!text(addon) || text(path) == text(game) || (action && !text(action)))
        return ApiError("bad_request", "expected {\"addon\", \"path\", \"action\"?} or {\"addon\", \"game\"} strings");
    if (!api->addons->IsDevLinked(addon->str))
        return ApiError("not_found", "no add-on is linked with that id: link its folder with `addon dev` first");
    std::string error;
    const bool  started =
        game ? api->addons->RunForGame(addon->str, game->str, error)
             : api->addons->RunClipAction(addon->str, action ? action->str : std::string(), WideFromUtf8(path->str), error);
    if (!started)
        return ApiError(ReadLiveConfig(cfg, [](const Config& c) { return c.developer_addons; }) ? "failed" : "not_allowed",
                        error);
    return JsonValue::MakeObject();
}

JsonValue PipeRequest::OnApiAddonDevStatus() {
    if (const char* why = NotCommandLine(caller)) return ApiError("not_allowed", why);
    if (!api || !api->addons) return ApiError("unavailable", "this engine runs no add-ons");
    const JsonValue* addon = req.Find("addon");
    const JsonValue* from  = req.Find("from");
    if (!addon || addon->type != JsonValue::Type::String || (from && (from->type != JsonValue::Type::Number || from->num < 0)))
        return ApiError("bad_request", "expected {\"addon\", \"from\"?}");
    const std::optional<AddonDevRecord> rec =
        api->addons->DevRecord(addon->str, from ? static_cast<uint64_t>(from->num) : 0);
    if (!rec) return ApiError("not_found", "that add-on hasn't run since Ombra started");
    JsonValue resp = JsonValue::MakeObject();
    resp.Set("running", JsonValue::MakeBool(rec->running));
    resp.Set("ended", JsonValue::MakeBool(rec->ended));
    if (rec->ended) {
        resp.Set("exit_code", JsonValue::MakeNum(static_cast<double>(rec->exit_code)));
        resp.Set("crashed", JsonValue::MakeBool(rec->crashed));
        resp.Set("cancelled", JsonValue::MakeBool(rec->cancelled));
        if (!rec->reason.empty()) resp.Set("reason", JsonValue::MakeStr(rec->reason));
    }
    if (!rec->error.empty()) resp.Set("error", JsonValue::MakeStr(rec->error));
    if (!rec->written.empty()) resp.Set("written", JsonValue::MakeStr(NarrowUtf8(rec->written)));
    resp.Set("first_line", JsonValue::MakeNum(static_cast<double>(rec->first_line)));
    JsonValue lines = JsonValue::MakeArray();
    for (const std::string& l : rec->lines) lines.arr.push_back(JsonValue::MakeStr(l));
    resp.Set("lines", std::move(lines));
    if (rec->more) resp.Set("more", JsonValue::MakeBool(true));
    return resp;
}

JsonValue PipeRequest::OnApiAddonDevCancel() {
    if (const char* why = NotCommandLine(caller)) return ApiError("not_allowed", why);
    if (!api || !api->addons) return ApiError("unavailable", "this engine runs no add-ons");
    const JsonValue* addon = req.Find("addon");
    if (!addon || addon->type != JsonValue::Type::String) return ApiError("bad_request", "expected {\"addon\"}");
    if (!api->addons->IsDevLinked(addon->str) || !api->addons->Cancel(addon->str))
        return ApiError("not_found", "that add-on isn't running");
    return JsonValue::MakeObject();
}

JsonValue PipeRequest::OnPreviewConfig() {
    const JsonValue* patch_v = req.Find("config");
    if (!patch_v || patch_v->type != JsonValue::Type::Object) {
        JsonValue resp = JsonValue::MakeObject();
        resp.Set("ok", JsonValue::MakeBool(false));
        resp.Set("error", JsonValue::MakeStr("missing or malformed \"config\" object"));
        return resp;
    }
    PipelineSupervisor::PipelineParams params = supervisor.CurrentParams();
    int disp_w = params.source_width ? static_cast<int>(params.source_width) : 1920;
    int disp_h = params.source_height ? static_cast<int>(params.source_height) : 1080;
    ConfigPreview prev = PreviewConfig(cfg, *patch_v, disp_w, disp_h, DisplayRefreshHz(save_ctx.monitor_device),
                                       RecordingGpuCapsOf(gpu_summary));

    JsonValue resp = JsonValue::MakeObject();
    resp.Set("ok", JsonValue::MakeBool(true));
    resp.Set("apply_tier", JsonValue::MakeStr(ApplyTierStr(prev.apply_tier)));
    resp.Set("ring_bytes", JsonValue::MakeNum(static_cast<double>(prev.ring_bytes)));
    resp.Set("video_ring_total_bytes", JsonValue::MakeNum(static_cast<double>(prev.sizing.VideoBytes())));
    resp.Set("audio_ring_total_bytes", JsonValue::MakeNum(static_cast<double>(prev.sizing.AudioBytes())));
    resp.Set("mb_per_minute", JsonValue::MakeNum(prev.mb_per_min));
    resp.Set("bitrate_kbps", JsonValue::MakeNum(static_cast<double>(prev.bitrate_kbps)));
    resp.Set("fps", JsonValue::MakeNum(prev.fps));
    resp.Set("display_fps", JsonValue::MakeNum(prev.display_fps));
    // What capture.resolution scales from; the UI resolves the output size itself (ResolveOutputSize).
    if (params.source_width && params.source_height) {  // 0 until a generation has been built
        resp.Set("source_width", JsonValue::MakeNum(params.source_width));
        resp.Set("source_height", JsonValue::MakeNum(params.source_height));
    }

    JsonValue derived_obj = JsonValue::MakeObject();
    for (const auto& [k, v] : prev.derived) {
        derived_obj.Set(k, v);
    }
    resp.Set("derived", std::move(derived_obj));

    JsonValue warn_arr = JsonValue::MakeArray();
    for (const auto& w : prev.warnings) {
        warn_arr.arr.push_back(JsonValue::MakeStr(w));
    }
    resp.Set("warnings", std::move(warn_arr));
    return resp;
}

JsonValue PipeRequest::OnNotify() {
    const JsonValue* title_v   = req.Find("title");
    const JsonValue* message_v = req.Find("message");
    const std::string title    = (title_v && title_v->type == JsonValue::Type::String)
                                      ? title_v->str : OMBRA_PRODUCT_NAME;
    const std::string message  = (message_v && message_v->type == JsonValue::Type::String)
                                      ? message_v->str : "";
    if (tray) tray->ShowBalloon(WideFromUtf8(title), WideFromUtf8(message));
    JsonValue resp = JsonValue::MakeObject();
    resp.Set("ok", JsonValue::MakeBool(true));
    return resp;
}

// Settings pickers -- three pure OS
// queries, no engine state touched. Synchronous and local (named-pipe round trip), same as
// every other request this function serves.
JsonValue PipeRequest::OnListMonitors() {
    JsonValue resp = JsonValue::MakeObject();
    JsonValue arr = JsonValue::MakeArray();
    for (const MonitorInfo& m : EnumerateAllMonitors()) {
        JsonValue entry = JsonValue::MakeObject();
        entry.Set("device", JsonValue::MakeStr(m.device));
        entry.Set("label", JsonValue::MakeStr(m.label));
        entry.Set("left", JsonValue::MakeNum(static_cast<double>(m.left)));
        entry.Set("top", JsonValue::MakeNum(static_cast<double>(m.top)));
        entry.Set("width", JsonValue::MakeNum(static_cast<double>(m.width)));
        entry.Set("height", JsonValue::MakeNum(static_cast<double>(m.height)));
        entry.Set("primary", JsonValue::MakeBool(m.primary));
        arr.arr.push_back(std::move(entry));
    }
    resp.Set("ok", JsonValue::MakeBool(true));
    resp.Set("monitors", std::move(arr));
    return resp;
}

JsonValue PipeRequest::OnListWindows() {
    JsonValue resp = JsonValue::MakeObject();
    JsonValue arr = JsonValue::MakeArray();
    for (const WindowInfo& w : EnumerateCapturableWindows()) {
        JsonValue entry = JsonValue::MakeObject();
        entry.Set("title", JsonValue::MakeStr(w.title));
        entry.Set("process", JsonValue::MakeStr(w.process));
        // What ChooseTargetWindow reads, so the picker can say which window the engine would record.
        entry.Set("image_path", JsonValue::MakeStr(w.image_path));
        entry.Set("minimized", JsonValue::MakeBool(w.minimized));
        entry.Set("foreground", JsonValue::MakeBool(w.foreground));
        entry.Set("covers_monitor", JsonValue::MakeBool(w.covers_monitor));
        entry.Set("area", JsonValue::MakeNum(static_cast<double>(w.area)));
        // The picker's controller icon and "Mark as game": what the Games list says about it.
        if (const GameLibrary* games = g_games_for_engine.load(std::memory_order_acquire)) {
            const GameVerdict v = games->Classify(WideFromUtf8(w.image_path));
            entry.Set("is_game", JsonValue::MakeBool(v == GameVerdict::Game));
            entry.Set("not_game", JsonValue::MakeBool(v == GameVerdict::NotGame));
        }
        // A same-session key for the thumbnail-grid picker's capture_window_thumbnail request
        // below -- never persisted.
        entry.Set("hwnd", JsonValue::MakeNum(static_cast<double>(w.hwnd)));
        arr.arr.push_back(std::move(entry));
    }
    resp.Set("ok", JsonValue::MakeBool(true));
    resp.Set("windows", std::move(arr));
    return resp;
}

// One-shot preview grabs for Settings' window grid and display tiles. Each runs on this
// request's own ServeClient thread (pipe.cpp) with its own D3D11 device + WGC session
// (capture.cpp), concurrently with the recording pipeline, and never die()s: a window that closed
// since list_windows is routine. The reply carries a file path, not image bytes -- PipeClient is
// one connection, one request in flight, unfit for even one compressed image over the wire.
JsonValue PipeRequest::OnCaptureWindowThumbnail() {
    const JsonValue* hwnd_v = req.Find("hwnd");
    if (!hwnd_v || hwnd_v->type != JsonValue::Type::Number) {
        JsonValue resp = JsonValue::MakeObject();
        resp.Set("ok", JsonValue::MakeBool(false));
        resp.Set("error", JsonValue::MakeStr("missing hwnd"));
        return resp;
    }
    const uint64_t hwnd_u = static_cast<uint64_t>(hwnd_v->num);
    return WriteThumbnailReply(WindowThumbPath(hwnd_u), [hwnd_u](const std::wstring& path) {
        return CaptureWindowThumbnailToPng(reinterpret_cast<HWND>(hwnd_u), /*max_dim=*/320, path);
    }, "window");
}

JsonValue PipeRequest::OnCaptureMonitorThumbnail() {
    const JsonValue* device_v = req.Find("device");
    if (!device_v || device_v->type != JsonValue::Type::String) {
        JsonValue resp = JsonValue::MakeObject();
        resp.Set("ok", JsonValue::MakeBool(false));
        resp.Set("error", JsonValue::MakeStr("missing device"));
        return resp;
    }
    // 960, not the window grid's 320: the display tiles are much bigger, and 320 read as
    // visibly blurry there.
    const std::string device = device_v->str;
    return WriteThumbnailReply(MonitorThumbPath(device), [&device](const std::wstring& path) {
        return CaptureMonitorThumbnailToPng(device, /*max_dim=*/960, path);
    }, "monitor " + device);
}

// The Games page: the merged list (launcher-detected entries with the user's decisions applied,
// then the user's own) and the "looked like a game" apps Game mode armed for on its heuristic.
JsonValue PipeRequest::OnListGames() {
    JsonValue resp = JsonValue::MakeObject();
    GameLibrary* games = g_games_for_engine.load(std::memory_order_acquire);
    if (!games) {
        resp.Set("ok", JsonValue::MakeBool(false));
        resp.Set("error", JsonValue::MakeStr("no games list in this engine"));
        return resp;
    }
    if (const JsonValue* rescan = req.Find("rescan"); rescan && rescan->type == JsonValue::Type::Bool && rescan->b)
        games->Rescan();
    JsonValue arr = JsonValue::MakeArray();
    for (const GameEntry& g : games->Games()) {
        JsonValue entry = JsonValue::MakeObject();
        entry.Set("name", JsonValue::MakeStr(NarrowUtf8(g.name)));
        entry.Set("path", JsonValue::MakeStr(NarrowUtf8(g.path)));
        entry.Set("source", JsonValue::MakeStr(GameSourceName(g.source)));
        entry.Set("game", JsonValue::MakeBool(g.is_game));
        entry.Set("detected", JsonValue::MakeBool(g.detected));
        if (!g.icon.empty()) entry.Set("icon", JsonValue::MakeStr(NarrowUtf8(g.icon)));
        arr.arr.push_back(std::move(entry));
    }
    JsonValue seen = JsonValue::MakeArray();
    for (const SeenApp& a : games->Seen()) {
        JsonValue entry = JsonValue::MakeObject();
        entry.Set("name", JsonValue::MakeStr(NarrowUtf8(a.name)));
        entry.Set("path", JsonValue::MakeStr(NarrowUtf8(a.path)));
        entry.Set("last_seen", JsonValue::MakeNum(static_cast<double>(a.last_seen)));
        seen.arr.push_back(std::move(entry));
    }
    resp.Set("ok", JsonValue::MakeBool(true));
    resp.Set("games", std::move(arr));
    resp.Set("seen", std::move(seen));
    return resp;
}

JsonValue PipeRequest::OnListProcesses() {
    JsonValue resp = JsonValue::MakeObject();
    JsonValue arr = JsonValue::MakeArray();
    for (const auto& [name, path] : ListRunningProcessesUtf8()) {
        JsonValue entry = JsonValue::MakeObject();
        entry.Set("name", JsonValue::MakeStr(name));
        entry.Set("path", JsonValue::MakeStr(path));
        // Same FileDescription/ProductName lookup DoSave's per-game folder naming uses
        // (controller.h) -- lets the audio picker show "Discord"/"a game" the way
        // Windows' own Volume Mixer does, instead of the bare .exe name. Falls back to the exe
        // name for anything with no version resource.
        const std::wstring friendly = path.empty() ? L"" : ReadVersionResourceName(WideFromUtf8(path));
        entry.Set("display_name", JsonValue::MakeStr(friendly.empty() ? name : NarrowUtf8(friendly)));
        arr.arr.push_back(std::move(entry));
    }
    resp.Set("ok", JsonValue::MakeBool(true));
    resp.Set("processes", std::move(arr));
    return resp;
}

// "which processes are making sound right now", for the
// drag-to-group audio panel's auto-populated card list -- distinct from list_processes above,
// which lists windowed processes regardless of whether they're producing audio.
// ListActiveAudioSessions (audio.h) is a WASAPI query, not engine state, same "pure OS query"
// category as list_monitors/list_windows/list_processes.
JsonValue PipeRequest::OnListAudioDevices() {
    JsonValue resp = JsonValue::MakeObject();
    JsonValue arr = JsonValue::MakeArray();
    {
        ComInit com;  // this handler's own ServeClient thread never initializes COM
        // Outputs (Desktop's picker) and inputs (Mic's), told apart by "input".
        for (const bool input : {false, true}) {
            for (const AudioDeviceInfo& d : ListAudioDevices(input)) {
                JsonValue entry = JsonValue::MakeObject();
                entry.Set("id", JsonValue::MakeStr(d.id));
                entry.Set("name", JsonValue::MakeStr(d.name));
                entry.Set("is_default", JsonValue::MakeBool(d.is_default));
                entry.Set("input", JsonValue::MakeBool(input));
                arr.arr.push_back(std::move(entry));
            }
        }
    }
    resp.Set("ok", JsonValue::MakeBool(true));
    resp.Set("devices", std::move(arr));
    return resp;
}

// Polled about once a second while the Audio page is open, so it takes no config_lock: the
// board and the hub lock for themselves.
JsonValue PipeRequest::OnAudioStatus() {
    JsonValue resp = JsonValue::MakeObject();
    JsonValue arr  = JsonValue::MakeArray();
    if (audio_sources && save_ctx.audio) {
        const AudioTrackHub& hub = *save_ctx.audio;
        for (const auto& st : audio_sources->board.Snapshot([&hub](size_t i) { return hub.LastAudibleQpc(i); },
                                                     QpcNow(), QpcFrequency())) {
            JsonValue entry = JsonValue::MakeObject();
            entry.Set("id", JsonValue::MakeStr(st.id));
            entry.Set("state", JsonValue::MakeStr(AudioSourceStateName(st.state)));
            arr.arr.push_back(std::move(entry));
        }
    }
    resp.Set("ok", JsonValue::MakeBool(true));
    resp.Set("sources", std::move(arr));
    return resp;
}

JsonValue PipeRequest::OnListAudioSessions() {
    JsonValue resp = JsonValue::MakeObject();
    JsonValue arr = JsonValue::MakeArray();
    {
        ComInit com;  // this handler's own ServeClient thread never initializes COM
        for (const AudioSessionInfo& s : ListActiveAudioSessions()) {
            JsonValue entry = JsonValue::MakeObject();
            entry.Set("pid", JsonValue::MakeNum(static_cast<double>(s.pid)));
            entry.Set("name", JsonValue::MakeStr(s.exe_name));
            entry.Set("path", JsonValue::MakeStr(s.path));
            entry.Set("display_name", JsonValue::MakeStr(s.display_name));
            arr.arr.push_back(std::move(entry));
        }
    }
    resp.Set("ok", JsonValue::MakeBool(true));
    resp.Set("sessions", std::move(arr));
    return resp;
}

namespace {

// Every request type the engine answers. `config_lock`: taken before the handler runs (see
// HandlePipeRequest); audio_status, the pickers and the thumbnails don't need it.
// Updates (update.h). An engine without an Updater (isolated, timedtest) still answers
// update_status, with state "off", so Settings can draw the card.
JsonValue PipeRequest::OnUpdateStatus() {
    JsonValue resp = JsonValue::MakeObject();
    resp.Set("ok", JsonValue::MakeBool(true));
    Updater* u = g_updater_for_engine.load();
    const Updater::Status s = u ? u->GetStatus() : Updater::Status{};
    resp.Set("state", JsonValue::MakeStr(u ? s.state : "off"));
    resp.Set("current", JsonValue::MakeStr(AppVersion()));
    resp.Set("latest", JsonValue::MakeStr(s.latest));
    resp.Set("page_url", JsonValue::MakeStr(s.page_url));
    resp.Set("error", JsonValue::MakeStr(s.error));
    resp.Set("install_kind", JsonValue::MakeStr(u ? s.install_kind : ""));
    resp.Set("last_check_unix", JsonValue::MakeNum(static_cast<double>(s.last_check_unix)));
    // Every release newer than this one, newest first (Home's "What's new").
    JsonValue notes = JsonValue::MakeArray();
    for (const ReleaseNote& n : s.notes) {
        JsonValue o = JsonValue::MakeObject();
        o.Set("version", JsonValue::MakeStr(n.version));
        o.Set("body", JsonValue::MakeStr(n.body));
        notes.arr.push_back(std::move(o));
    }
    resp.Set("notes", std::move(notes));
    resp.Set("notes_more", JsonValue::MakeBool(s.notes_more));
    return resp;
}

JsonValue PipeRequest::OnUpdateCheck() {
    JsonValue resp = JsonValue::MakeObject();
    Updater* u = g_updater_for_engine.load();
    if (u) u->RequestCheck();
    resp.Set("ok", JsonValue::MakeBool(u != nullptr));
    if (!u) resp.Set("error", JsonValue::MakeStr("updates are off in this instance"));
    return resp;
}

JsonValue PipeRequest::OnUpdateInstall() {
    JsonValue resp = JsonValue::MakeObject();
    Updater* u = g_updater_for_engine.load();
    std::string error = "updates are off in this instance";
    const bool ok = u && u->RequestInstall(&error);
    resp.Set("ok", JsonValue::MakeBool(ok));
    if (!ok) resp.Set("error", JsonValue::MakeStr(error));
    return resp;
}

JsonValue PipeRequest::OnUntickFullscreenFlag() {
    const JsonValue* exe = req.Find("exe");
    JsonValue resp = JsonValue::MakeObject();
    const bool named = exe && exe->type == JsonValue::Type::String && !exe->str.empty();
    const bool ok = named && ClearUserFullscreenFlag(WideFromUtf8(exe->str));
    resp.Set("ok", JsonValue::MakeBool(ok));
    if (!ok) resp.Set("error", JsonValue::MakeStr(named ? "registry" : "missing \"exe\""));
    return resp;
}

namespace {

// Writes and deletes a file in `root` (a resolved path without a trailing slash), creating the
// folders it needs and removing the ones it made while they are empty.
FolderCheck ProbeFolder(const std::wstring& root) {
    std::vector<std::wstring> missing;  // deepest first
    for (std::wstring dir = root;;) {
        const size_t first = FirstCreatableDirOffset(dir);
        if (first == std::wstring::npos || dir.size() <= first + 1) break;
        if (GetFileAttributesW(dir.c_str()) != INVALID_FILE_ATTRIBUTES) break;
        missing.push_back(dir);
        const size_t slash = dir.find_last_of(L"\\/");
        if (slash == std::wstring::npos || slash <= first) break;
        dir.resize(slash);
    }
    // Each check its own probe name: two at once mustn't refuse each other's file.
    static std::atomic<uint32_t> checks{0};
    const bool         slash = !root.empty() && (root.back() == L'\\' || root.back() == L'/');
    const std::wstring probe = root + (slash ? L"" : L"\\") + OMBRA_PRODUCT_NAME L"-check-" + std::to_wstring(++checks);
    const FolderCheck  check = CheckFolder(probe, 0);
    for (const std::wstring& dir : missing) RemoveDirectoryW(dir.c_str());  // only an empty folder goes
    return check;
}

std::wstring TrimSlashes(std::wstring path) {
    while (path.size() > 3 && (path.back() == L'\\' || path.back() == L'/')) path.pop_back();
    return path;
}

}  // namespace

// Whether this process can write clips under `root`, written as output.root holds it, asked by
// the setup before it settles on a folder. Here and not in the UI: Controlled Folder Access and
// anti-ransomware tools allow or block per executable, and ombra.exe is the one that writes.
// The folders the check had to create are removed again while they are empty. A refused root
// also answers `instead`: where a save would go, in the order the save path tries (the default
// folder, then a drive's last-resort folder); absent when none of them takes a file either.
// Those are tried for a few seconds at most (a sleeping disk wakes slowly, and the setup waits
// for this answer); `instead_unchecked` says the time ran out before one took a file.
JsonValue PipeRequest::OnCheckFolder() {
    const ULONGLONG  until = GetTickCount64() + 3000;
    const JsonValue* raw  = req.Find("root");
    JsonValue        resp = JsonValue::MakeObject();
    if (!raw || raw->type != JsonValue::Type::String) {
        resp.Set("ok", JsonValue::MakeBool(false));
        resp.Set("error", JsonValue::MakeStr("expected {\"root\":string}"));
        return resp;
    }
    const std::wstring root  = TrimSlashes(ResolveOutputRoot(raw->str));
    const FolderCheck  check = ProbeFolder(root);
    resp.Set("ok", JsonValue::MakeBool(true));
    resp.Set("writable", JsonValue::MakeBool(check.refusal.empty()));
    if (check.refusal.empty()) return resp;
    resp.Set("reason", JsonValue::MakeStr(RefusalName(RefusalOf(check))));
    resp.Set("error_code", JsonValue::MakeNum(static_cast<double>(check.error)));
    resp.Set("controlled_folder_access", JsonValue::MakeStr(ControlledFolderAccessMode()));
    Log::Warn("check_folder: \"%ls\" refused (%s %lu, volume read-only %d)", root.c_str(), check.refusal.c_str(),
              check.error, check.volume_read_only);
    std::vector<std::wstring> tried = {root};
    bool                      late  = false;
    const auto take = [&](const std::wstring& dir) {
        for (const std::wstring& t : tried)
            if (_wcsicmp(t.c_str(), dir.c_str()) == 0) return false;  // it has just refused
        if (GetTickCount64() >= until) {
            late = true;
            return true;  // stop looking
        }
        tried.push_back(dir);
        if (!ProbeFolder(dir).refusal.empty()) return false;
        resp.Set("instead", JsonValue::MakeStr(NarrowUtf8(dir)));
        return true;
    };
    if (!take(TrimSlashes(FallbackClipsDir())))
        for (const std::wstring& dir : LastResortClipsDirs(0))
            if (take(TrimSlashes(dir))) break;
    if (late) resp.Set("instead_unchecked", JsonValue::MakeBool(true));
    return resp;
}

JsonValue PipeRequest::OnUploadSoon() {
    crash_upload::UploadSoon();
    JsonValue resp = JsonValue::MakeObject();
    resp.Set("ok", JsonValue::MakeBool(true));
    return resp;
}

struct PipeCommand {
    const char* type;
    bool        config_lock;
    JsonValue (PipeRequest::*handle)();
};

constexpr PipeCommand kPipeCommands[] = {
    {"shutdown",                  false, &PipeRequest::OnShutdown},
    {"hotkeys_suspend",           false, &PipeRequest::OnHotkeysSuspend},
    {"get_schema",                false, &PipeRequest::OnGetSchema},
    {"get_config",                true,  &PipeRequest::OnGetConfig},
    {"set_config",                true,  &PipeRequest::OnSetConfig},
    {"get_status",                true,  &PipeRequest::OnGetStatus},
    {"save_now",                  true,  &PipeRequest::OnSaveNow},
    {"screenshot",                false, &PipeRequest::OnScreenshot},
    {"set_armed",                 false, &PipeRequest::OnSetArmed},
    {"my_record_start",           false, &PipeRequest::OnMyRecordStart},
    {"my_record_stop",            false, &PipeRequest::OnMyRecordStop},
    {"stop_app_recording",        false, &PipeRequest::OnStopAppRecording},
    {"preview_config",            true,  &PipeRequest::OnPreviewConfig},
    {"notify",                    false, &PipeRequest::OnNotify},
    {"list_monitors",             false, &PipeRequest::OnListMonitors},
    {"list_windows",              false, &PipeRequest::OnListWindows},
    {"capture_window_thumbnail",  false, &PipeRequest::OnCaptureWindowThumbnail},
    {"capture_monitor_thumbnail", false, &PipeRequest::OnCaptureMonitorThumbnail},
    {"list_games",                false, &PipeRequest::OnListGames},
    {"list_processes",            false, &PipeRequest::OnListProcesses},
    {"list_audio_devices",        false, &PipeRequest::OnListAudioDevices},
    {"audio_status",              false, &PipeRequest::OnAudioStatus},
    {"list_audio_sessions",       false, &PipeRequest::OnListAudioSessions},
    {"update_status",             false, &PipeRequest::OnUpdateStatus},
    {"update_check",              false, &PipeRequest::OnUpdateCheck},
    {"update_install",            false, &PipeRequest::OnUpdateInstall},
    {"untick_fullscreen_flag",    false, &PipeRequest::OnUntickFullscreenFlag},
    {"upload_soon",               false, &PipeRequest::OnUploadSoon},
    {"check_folder",              false, &PipeRequest::OnCheckFolder},  // a dead share stalls only this caller
    {"addon_run",                 false, &PipeRequest::OnAddonRun},  // a launch: hashes the entry
    {"addon_runs",                false, &PipeRequest::OnAddonRuns},
    {"addon_clip_actions",        false, &PipeRequest::OnAddonClipActions},
    {"addon_list",                false, &PipeRequest::OnAddonList},
    {"addon_panels",              false, &PipeRequest::OnAddonPanels},
    {"panels_hold",               false, &PipeRequest::OnPanelsHold},
    {"panel_press",               false, &PipeRequest::OnPanelPress},
    {"addon_set_enabled",         false, &PipeRequest::OnAddonSetEnabled},
    {"addon_unlink",              false, &PipeRequest::OnAddonUnlink},
    {"addon_set_updates",         false, &PipeRequest::OnAddonSetUpdates},
    {"addon_check_updates",       false, &PipeRequest::OnAddonCheckUpdates},  // downloads: runs children
    {"addon_install_offer",       false, &PipeRequest::OnAddonInstallOffer},
    {"addon_install",             false, &PipeRequest::OnAddonInstall},
    {"addon_install_drop",        false, &PipeRequest::OnAddonInstallDrop},
    {"addon_catalog",             false, &PipeRequest::OnAddonCatalog},  // a refresh runs a child
    {"addon_fetch_cancel",        false, &PipeRequest::OnAddonFetchCancel},
    {"addon_link",                false, &PipeRequest::OnAddonLink},  // runs a child
    {"addon_list_remove",         false, &PipeRequest::OnAddonListRemove},
    {"addon_uninstall",          false, &PipeRequest::OnAddonUninstall},  // may wait for a run to end; locks to drop its settings
    {"addon_cancel",              false, &PipeRequest::OnAddonCancel},
};

// The public API (protocol.h): its own names and shapes, a compatibility promise once released.
constexpr PipeCommand kApiCommands[] = {
    {"status", true, &PipeRequest::OnApiStatus},
    {"clip",   false, &PipeRequest::OnApiClip},  // not the pipe's lock: a rebuild would delay the event
    {"clip_release", false, &PipeRequest::OnApiClipRelease},
    {"marker", false, &PipeRequest::OnApiMarker},  // likewise: it marks the moment asked
    {"record_start", false, &PipeRequest::OnApiRecordStart},  // waits for footage, up to kRecordStartSeconds
    {"record_stop",  false, &PipeRequest::OnApiRecordStop},   // waits for the files
    {"replay", false, &PipeRequest::OnApiReplay},  // as set_armed: the controller serializes it
    {"exit",   false, &PipeRequest::OnApiExit},    // as shutdown
    // An add-on's own (addon_host.h), each run's lock: a clip check reads the file.
    {"clip_read",         false, &PipeRequest::OnApiClipRead},
    {"clip_write",        false, &PipeRequest::OnApiClipWrite},
    {"clip_write_finish", false, &PipeRequest::OnApiClipWriteFinish},
    {"frame_pass",        false, &PipeRequest::OnApiFramePass},
    {"progress",          false, &PipeRequest::OnApiProgress},
    {"log",               false, &PipeRequest::OnApiLog},
    {"fail",              false, &PipeRequest::OnApiFail},
    {"cs2_data",          false, &PipeRequest::OnApiCs2Data},
    {"numbers",           false, &PipeRequest::OnApiNumbers},
    {"panel",             false, &PipeRequest::OnApiPanel},
    {"picture",           false, &PipeRequest::OnApiPicture},
    // A developer's add-on, Ombra's command line only: a link reads a manifest, a run copies a folder.
    {"addon_dev",         false, &PipeRequest::OnApiAddonDev},
    {"addon_dev_run",     false, &PipeRequest::OnApiAddonDevRun},
    {"addon_dev_status",  false, &PipeRequest::OnApiAddonDevStatus},
    {"addon_dev_cancel",  false, &PipeRequest::OnApiAddonDevCancel},
};

}  // namespace

JsonValue HandlePipeRequest(const JsonValue& req, Config& cfg, PipelineSupervisor& supervisor,
                             BufferController& controller, SaveContext& save_ctx,
                             const StartupGpuSummary& gpu_summary, Tray* tray,
                             ScreenshotContext* screenshot_ctx, AutotuneContext* autotune_ctx,
                             const std::vector<std::unique_ptr<MonitorPipeline>>* all_pipelines,
                             RawConfigMap* raw_store, MemoryLayout* memory,
                             AudioSourceControl* audio_sources, const StartSaveFeedback& save_feedback,
                             PipeSurface surface, const PipeApi* api, const PipeCaller* caller) {
    const JsonValue* type_v = req.Find("type");
    const std::string type  = (type_v && type_v->type == JsonValue::Type::String)
                                   ? type_v->str : "";

    // `cfg` is a single process-lifetime Config shared across every connected pipe client's own
    // worker thread (pipe.h: one thread per client). get_config/preview_config read it and
    // set_config's ApplyLiveConfig does an unsynchronized `Config working = cfg; ...; cfg =
    // working` read-modify-write -- two clients (or a client racing this function's own test call
    // sites) touching it at the same moment is a genuine data race, not just a logic bug. A single
    // client already serializes its own requests (PipeClient::Request blocks), so this only bites
    // multi-client or scripted-concurrent access, but it's real UB regardless of how fast Settings
    // is clicked. Coarser than strictly necessary (a Rebuild/Realloc set_config holds this for the
    // whole reconfigure, not just the Config read/write) -- PipelineSupervisor::reconfig_mutex_
    // already serializes the expensive part against itself, so the only added cost is a second,
    // concurrent client's get_config/preview_config/get_status occasionally waiting out a rebuild
    // it would have raced anyway.
    static std::mutex config_mutex;
    std::unique_lock<std::mutex> config_lock(config_mutex, std::defer_lock);
    PipeRequest request{req, cfg, supervisor, controller, save_ctx, gpu_summary, tray, screenshot_ctx,
                        autotune_ctx, all_pipelines, raw_store, memory, audio_sources, save_feedback,
                        api, caller, config_lock};
    const bool public_api = surface == PipeSurface::kApi;
    for (const PipeCommand& command : public_api ? std::span<const PipeCommand>(kApiCommands)
                                          : std::span<const PipeCommand>(kPipeCommands)) {
        if (type != command.type) continue;
        if (command.config_lock) config_lock.lock();
        return (request.*command.handle)();
    }

    JsonValue resp = JsonValue::MakeObject();
    resp.Set("ok", JsonValue::MakeBool(false));
    if (public_api) {
        resp.Set("error", JsonValue::MakeStr("unknown_type"));
        resp.Set("message", JsonValue::MakeStr("no command named \"" + type + "\""));
    } else {
        resp.Set("error", JsonValue::MakeStr("unknown type"));
    }
    return resp;
}

}  // namespace ombra
