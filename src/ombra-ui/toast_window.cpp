// See toast_window.h for the "why a new class, why no pipe" summary.
#include "ombra-ui/toast_window.h"
#include "ombra-ui/panel_window.h"
#include "ombra-ui/popup_window.h"
#include "ombra/brand.h"
#include "ombra-ui/toast_sounds.h"
#include "ombra-ui/ui/containers.h"
#include "ombra-ui/ui/theme.h"

#include "ombra/config.h"
#include "ombra/displays_down.h"
#include "ombra/i18n.h"
#include "ombra/log.h"
#include "ombra/notice_log.h"
#include "ombra/resource.h"
#include "ombra/save_toast.h"
#include "ombra/toast_events.h"

#include <mmsystem.h>
#include <d3d11.h>
#include <dxgi1_3.h>
#include <d2d1_1.h>
#include <d2d1_1helper.h>
#include <dwrite.h>
#include <dcomp.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <optional>
#include <vector>

namespace ombra_ui {

void PlayToastSound(const ombra::Config& cfg, std::wstring_view event, bool wait) {
    if (!ombra::ToastSoundOn(cfg, event)) return;
    int id = 0;
    switch (ombra::ToastSoundFor(event)) {
    case ombra::ToastSound::kSuccess: id = OMBRA_RC_SOUND_SUCCESS; break;
    case ombra::ToastSound::kProblem: id = OMBRA_RC_SOUND_PROBLEM; break;
    case ombra::ToastSound::kNeutral: id = OMBRA_RC_SOUND_NEUTRAL; break;
    case ombra::ToastSound::kNone:    return;
    }
    // PlaySound reads the WAV straight from the mapped image: nothing to load or free. NODEFAULT:
    // no Windows ding in its place if the resource is missing (ombra-tests links none).
    const DWORD flags = SND_RESOURCE | SND_NODEFAULT | (wait ? SND_SYNC : SND_ASYNC);
    if (!PlaySoundW(MAKEINTRESOURCEW(id), GetModuleHandleW(nullptr), flags))
        ombra::Log::Warn("toast: sound %d for %.*ls didn't play", id, static_cast<int>(event.size()), event.data());
}

using Microsoft::WRL::ComPtr;

namespace {

constexpr wchar_t kToastWindowClass[] = L"OmbraToastWindow";
constexpr wchar_t kTakesPlaceProp[]   = L"OmbraTakesPlace";  // on a toast's window while panels make way for it
constexpr ULONGLONG kPanelsLeadMs     = 150;  // the panels' head start: nearly gone as the toast comes in

// Window placement (DIPs, scaled by the toast monitor's own DPI at creation time) and fade timing.
// The card's own size is ToastCard::Width/Height.
constexpr float kMarginDip      = 24.0f;   // gap from the work-area's edge on the axis the card does NOT slide along
constexpr float kEdgeGapDip     = 4.0f;    // gap from the work-area's edge on the slide axis -- deliberately tiny
                                            // (not kMarginDip): the card should
                                            // read as docked/sticking to the screen edge, not floating inset from it.
                                            // The gap is inside the window, which sits flush with the edge, so the
                                            // slide clips at the screen edge rather than 4 dip short of it.

constexpr ULONGLONG kEnterMs = static_cast<ULONGLONG>(kPopupEnterSec * 1000);
constexpr ULONGLONG kLeaveMs = static_cast<ULONGLONG>(kPopupLeaveSec * 1000) + 20;  // + a frame of slack before Close
int64_t QpcNow() {
    LARGE_INTEGER t{};
    QueryPerformanceCounter(&t);
    return t.QuadPart;
}

constexpr float kTestMarginPx  = 28.0f;  // --toasttest backdrop around the card

using ToastTone = ToastCard::Tone;

struct ToastInfo {
    IconType icon = IconType::None;
    ombra::ToastText text;
    ToastTone tone = ToastTone::Neutral;
    bool brand = false;  // the brand mark instead of the icon: a save, pending and done
};

// event string (engine.cpp's SpawnToast argv) -> {icon, headline and detail, tone}. The headline
// says what happened; the detail line why, or what follows. Returns false for an unrecognized
// event: log and return 1, no window.
struct ToastEntry {
    const wchar_t* event;
    IconType       icon;
    const wchar_t* title;
    const wchar_t* detail;
    ToastTone      tone;
    bool           brand;
};
// Every event, each on one Settings row (ombra/toast_events.h kToastEventRows; a ui test checks both).
const ToastEntry* ToastEntries(size_t* count) {
    using I = IconType;
    using T = ToastTone;
    static const ToastEntry kEntries[] = {
        {L"save", I::None, N_(L"Saving clip…"), L"", T::Neutral, true},
        // A clip that starts being held; names its title (save_toast.h HeldClipText).
        {L"clip_held", I::None, N_(L"Clip saves by itself"), N_(L"No need to press anything"), T::Neutral, true},
        // Gains its length and game once the engine says (save_toast.h SavedToastText).
        {L"save_ok", I::None, N_(L"Clip saved"), L"", T::Success, true},
        // Clips a crash left fragmented, made plain at engine start (open_recording.h).
        {L"clip_recovered", I::None, N_(L"Clip recovered"), L"", T::Success, true},
        {L"save_failed", I::Alert, N_(L"Clip not saved"), N_(L"See the log"), T::Danger, false},
        // Some of its files were written; the title gains how many (save_toast.h PartlySavedText).
        {L"save_partly", I::Alert, N_(L"Clip not saved"), N_(L"See the log"), T::Warning, false},
        {L"save_nothing_new", I::Alert, N_(L"Nothing new to save"), N_(L"Already in the last clip"), T::Warning, false},
        // The output folder couldn't take the clip (a removed drive, a full disk); save.cpp's fallback.
        {L"save_elsewhere", I::Alert, N_(L"Clip saved to Videos\\" OMBRA_PRODUCT_NAME), N_(L"Output folder unavailable"),
         T::Warning, false},
        // A frame-exact trim that ended after the overlay closed (engine.cpp RunExport): nobody saw it.
        {L"trim_saved", I::None, N_(L"Trim saved"), L"", T::Success, true},
        {L"trim_replaced", I::None, N_(L"Trim saved"), N_(L"Replaced the original"), T::Success, true},
        {L"trim_kept", I::Alert, N_(L"Trim saved"), N_(L"Original kept"), T::Warning, false},
        {L"trim_failed", I::Alert, N_(L"Trim not saved"), N_(L"See the log"), T::Danger, false},
        // An add-on's clip action ended; the add-on's name leads the detail (SpawnAppToast).
        {L"addon_saved", I::Film, N_(L"New clip saved"), L"", T::Success, false},
        {L"addon_done", I::Check, N_(L"Add-on finished"), L"", T::Success, false},
        {L"addon_failed", I::Alert, N_(L"Add-on failed"), N_(L"See the log"), T::Danger, false},
        // A screenshot saved, failed, or written to the fallback folder (ScreenshotWorkerLoop).
        {L"shot_saved", I::Camera, N_(L"Screenshot saved"), L"", T::Success, false},
        {L"shot_failed", I::Alert, N_(L"Screenshot not saved"), N_(L"See the log"), T::Danger, false},
        {L"shot_elsewhere", I::Alert, N_(L"Screenshot saved to Videos\\" OMBRA_PRODUCT_NAME), N_(L"Output folder unavailable"),
         T::Warning, false},
        // The buffer's file became unusable (Ring::TakeStorageLost).
        {L"buffer_storage_lost", I::Alert, N_(L"Buffering to RAM"), N_(L"Buffer drive unavailable"), T::Warning, false},
        {L"buffer_on", I::Replay, N_(L"Buffer on"), L"", T::Success, false},
        {L"buffer_off", I::Replay, N_(L"Buffer off"), L"", T::Muted, false},
        // A recording's start and end (recording.h RecordEndToast). Saved gains its length (save_toast.h).
        {L"record_started", I::Record, N_(L"Recording started"), L"", T::Success, false},
        // Started while the picture is gone (RecordFeedback::waiting); "Recording started" follows it.
        {L"record_waiting", I::Record, N_(L"Not recording yet"), N_(L"Starts when the picture is back"), T::Warning, false},
        {L"record_saved", I::Record, N_(L"Recording saved"), L"", T::Success, false},
        {L"record_nothing", I::Alert, N_(L"Nothing to record"), L"", T::Warning, false},
        {L"record_disk_low", I::Alert, N_(L"Recording saved"), N_(L"Disk nearly full"), T::Warning, false},
        {L"record_write_failed", I::Alert, N_(L"Recording cut short"), N_(L"See the log"), T::Danger, false},
        // An engine restart ended it (recording.h RestartCut).
        {L"record_ended_driver", I::Alert, N_(L"Recording saved"), N_(L"Ended early: AMD driver changed"), T::Warning, false},
        {L"record_ended_gpu", I::Alert, N_(L"Recording saved"), N_(L"Ended early: GPU stopped responding"), T::Warning, false},
        {L"record_ended_displays", I::Record, N_(L"Recording saved"), N_(L"Ended early: displays changed"), T::Warning, false},
        // Recordings a crash left fragmented, made plain at engine start (open_recording.h).
        {L"record_recovered", I::Record, N_(L"Recording recovered"), L"", T::Success, false},
        {L"record_failed", I::Alert, N_(L"Recording not saved"), N_(L"See the log"), T::Danger, false},
        // The bookmark hotkey (save.h PlaceBookmark).
        {L"bookmark_added", I::Check, N_(L"Bookmark added"), N_(L"Shows as a chapter when you save"), T::Success, false},
        // kNoFootage: Instant Replay off, in standby, or not holding this moment yet.
        {L"bookmark_nothing", I::Alert, N_(L"Nothing to mark"), N_(L"Nothing is being recorded"), T::Warning, false},
        {L"bookmark_full", I::Alert, N_(L"Bookmark not added"), N_(L"Too many markers in the buffer"), T::Warning, false},
        // The engine fell back to x264 because no GPU encoder would open (supervisor.h).
        {L"cpu_encoder", I::Alert, N_(L"Recording on the CPU"), N_(L"The GPU encoder failed"), T::Warning, false},
        {L"cpu_encoder_old_driver", I::Alert, N_(L"Recording on the CPU"), N_(L"NVIDIA driver too old"), T::Warning, false},
        {L"cpu_encoder_no_encoder", I::Alert, N_(L"Recording on the CPU"), N_(L"This GPU has no video encoder"), T::Warning, false},
        // The engine restarted to free encoders a hung GPU left behind (supervisor.h): the buffer is gone.
        {L"engine_restart_gpu_hang", I::Alert, N_(L"Buffer restarted"), N_(L"The GPU stopped responding"), T::Warning, false},
        // Recording is down and keeps failing to start again (ombra/conditions.h OutageNotices).
        {L"recording_down_gpu", I::Alert, N_(L"Not recording"), N_(L"The GPU stopped responding"), T::Danger, false},
        {L"recording_down", I::Alert, N_(L"Not recording"), N_(L"Capture keeps failing"), T::Danger, false},
        // Only some of the displays; the title gains which (displays_down.h).
        {L"recording_down_some_gpu", I::Alert, N_(L"Some displays aren't recording"), N_(L"The GPU stopped responding"),
         T::Warning, false},
        {L"recording_down_some", I::Alert, N_(L"Some displays aren't recording"), N_(L"Capture keeps failing"),
         T::Warning, false},
        // A save that found nothing because of it; gains for how long (save_toast.h SaveRecordingDownText).
        {L"save_recording_down", I::Alert, N_(L"Nothing to save"), L"", T::Danger, false},
    };
    *count = std::size(kEntries);
    return kEntries;
}

bool LookupToastInfo(const std::wstring& event, ToastInfo* out) {
    size_t n = 0;
    const ToastEntry* entries = ToastEntries(&n);
    for (size_t i = 0; i < n; ++i) {
        const ToastEntry& e = entries[i];
        if (event != e.event) continue;
        *out = {e.icon, {ombra::Tr(e.title), ombra::Tr(e.detail), {}}, e.tone, e.brand};
        return true;
    }
    return false;
}

// A file that went to a last-resort folder: the card says where, as a warning whatever its event.
void ShowLastResort(ToastInfo* info, const std::wstring& event, const ombra::LastResort& last_resort) {
    if (!ombra::LastResortText(event, last_resort, &info->text)) return;
    info->icon  = IconType::Alert;
    info->tone  = ToastTone::Warning;
    info->brand = false;
}

// The event's words once what happened is filled in (a recording's length, where a file went, an
// add-on's own sentence as `note`): the popup and the Notifications panel word an event alike.
void ApplyEventParams(const std::wstring& event, const ombra::NoticeParams& params, ToastInfo* info,
                      std::wstring* note) {
    if (event == L"clip_held") info->text = ombra::HeldClipText(params.title);
    if (event == L"clip_recovered") info->text = ombra::ClipRecoveredText(params.title, params.seconds, params.count);
    if (event == L"record_saved") info->text = ombra::RecordingSavedText(params.seconds);
    if (event == L"record_recovered") info->text = ombra::RecordingRecoveredText(params.seconds, params.count);
    if (event == L"save_recording_down") info->text = ombra::SaveRecordingDownText(params.seconds);
    if (event == L"save_partly" && params.partly.Any()) info->text = ombra::PartlySavedText(params.partly);
    if (event.starts_with(L"recording_down_some") && params.displays_down.Partial())
        info->text.title = ombra::DisplaysNotRecordingText(params.displays_down);
    ShowLastResort(info, event, params.last_resort);
    // The add-on's own sentence, under its name (the card's app), never in place of it.
    if (event == L"addon_failed" && !params.reason.empty()) {
        info->text.detail.clear();
        *note = params.reason;
    }
}

// Copied from overlay_window.cpp's anonymous-namespace SaveBgraToPng --
// see toast_window.h's header comment on why this is a copy rather than a shared extraction.
bool SaveBgraToPng(IWICImagingFactory* wic, int width, int height, const uint8_t* bgra_data,
                   size_t row_pitch, const std::wstring& out_path) {
    if (!wic || !bgra_data) return false;

    ComPtr<IWICStream> stream;
    HRESULT hr = wic->CreateStream(&stream);
    if (FAILED(hr)) return false;

    hr = stream->InitializeFromFilename(out_path.c_str(), GENERIC_WRITE);
    if (FAILED(hr)) return false;

    ComPtr<IWICBitmapEncoder> encoder;
    hr = wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder);
    if (FAILED(hr)) return false;

    hr = encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache);
    if (FAILED(hr)) return false;

    ComPtr<IWICBitmapFrameEncode> frame;
    hr = encoder->CreateNewFrame(&frame, nullptr);
    if (FAILED(hr)) return false;

    hr = frame->Initialize(nullptr);
    if (FAILED(hr)) return false;

    hr = frame->SetSize(width, height);
    if (FAILED(hr)) return false;

    WICPixelFormatGUID format = GUID_WICPixelFormat32bppBGRA;
    hr = frame->SetPixelFormat(&format);
    if (FAILED(hr)) return false;

    const UINT total_bytes = static_cast<UINT>(row_pitch * height);
    hr = frame->WritePixels(height, static_cast<UINT>(row_pitch), total_bytes, const_cast<BYTE*>(bgra_data));
    if (FAILED(hr)) return false;

    hr = frame->Commit();
    if (FAILED(hr)) return false;

    hr = encoder->Commit();
    return SUCCEEDED(hr);
}

class ToastWindow {
public:
    // Mirrors OverlayHost's ctor/dtor: this process never constructs an OverlayHost (the --toast
    // argv branch returns before RunUi() ever gets there), so nothing else in the process has
    // called CoInitializeEx yet -- ToastWindow owns that pairing itself.
    ToastWindow() {
        CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                        IID_PPV_ARGS(&wic_factory_));
    }
    ~ToastWindow() {
        Close();
        // Release every COM interface before uninitializing the apartment (Release() after
        // CoUninitialize() is undefined behavior) -- same ordering as OverlayHost's destructor.
        wic_factory_.Reset();
        gfx_ = {};
        CoUninitialize();
    }
    ToastWindow(const ToastWindow&) = delete;
    ToastWindow& operator=(const ToastWindow&) = delete;

    // warp: offscreen test renders stay off the GPU. `mon`: draw on the GPU that drives it.
    bool InitGraphics(bool warp = false, HMONITOR mon = nullptr);
    // width/height/x/y are already DPI-scaled physical pixels -- caller resolves the target
    // monitor's DPI before calling this (see RunToast).
    bool CreateHostWindow(int x, int y, int width, int height);
    bool CreateSwapchainAndDComp(int width, int height);
    void RenderCard();  // draws the card at rest and presents it; motion is DComp's (Animate)
    void Close();
    bool IsOpen() const { return hwnd_ != nullptr; }

    void RunLoop();  // pumps messages and waits on the save handles until the leave animation ends

    // Headless: renders the card at rest into an offscreen texture and saves it as a PNG.
    // Never creates a window or its surface -- matches RenderOffscreenTest's shape.
    bool RenderOffscreenTest(int width, int height, const std::wstring& out_png_path, bool alpha = false,
                             float scale = 1.0f);

    ToastInfo info{};
    float dpi_scale = 1.0f;
    Theme& GetTheme() { return theme_; }
    HWND Hwnd() const { return hwnd_; }

    // ui.toast_position and ui.toast_attach: the card's shape, and the edge its content slides from
    // (the window itself never moves, see RunToast).
    void SetSpot(ToastSpot spot, bool attached) { spot_ = spot; attached_ = attached; }
    // The card's place in the window (ToastPlacement::card).
    void SetCardRect(const D2D1_RECT_F& card) { card_ = card; }

    // A "save" toast: shown at the hotkey press, pending until one of the result handles is
    // signalled (ok, nothing_new, failed events, the engine process exiting, elsewhere), then it
    // holds the result. The sixth, an auto-reset event, says the clip's end or names moved.
    // `info` maps a SaveToastInfo the engine fills before it signals ok.
    void SetSaveWaits(std::vector<HANDLE> waits, HANDLE info_mapping) {
        waits_   = std::move(waits);
        info_    = info_mapping;
        pending_ = waits_.size() == kSaveWaits;
        // The engine wrote the asking app's name before spawning this process: shown in every state.
        if (info_) {
            if (const void* view = MapViewOfFile(info_, FILE_MAP_READ, 0, 0, sizeof(ombra::SaveToastInfo))) {
                const auto* saved = static_cast<const ombra::SaveToastInfo*>(view);
                if (const auto live = ombra::ReadToastLive(*saved)) {
                    app      = live->app;
                    end_qpc_ = live->end_qpc;
                }
                info_seconds = saved->seconds;
                info_count   = saved->clips;
                info_reason  = ombra::ToastReason(*saved);
                info_title   = ombra::ToastTitle(*saved);
                info_icon    = ombra::ToastIcon(*saved);
                last_resort  = ombra::ToastLastResort(*saved);
                displays_down = saved->displays_down;
                partly        = saved->partly;
                UnmapViewOfFile(view);
            }
        }
    }
    std::wstring app;     // the API app whose action this is; empty for the user's own
    float info_seconds = 0;  // the length a one-shot toast's mapping names (a recording's); 0: none
    uint32_t info_count = 0;  // and how many files it covers (recovered recordings)
    std::wstring info_reason;  // an add-on's failure in its own words; empty: none
    std::wstring info_title;   // a held clip's title; empty: none
    std::wstring info_icon;    // an add-on's picture file; empty: none
    // Reads `path` for the card, sharp up to 320%. One that is gone or can't be read leaves the
    // event's icon.
    void LoadPicture(const std::wstring& path) {
        if (!path.empty()) picture_ = std::make_shared<const FileIcon>(LoadFileIcon(path, 128));
    }
    ombra::LastResort last_resort;  // where a one-shot toast's file went if its usual folders refused it
    ombra::DisplaysDown displays_down;  // the displays a "recording is down" toast names
    ombra::PartlySaved partly;          // the files a failed save did write
    std::wstring note;         // what the card wraps under its lines (ToastCard::note)
    bool IsPending() const { return pending_; }
    void SetCompact(bool compact) { compact_ = compact; }
    void SetDetails(bool on) { details_ = on; }    // ui.toast_details
    void SetTimeBar(bool on) { time_bar_ = on; }   // ui.toast_time_bar
    void SetInCaptures(bool on) { in_captures_ = on; }  // ui.toast_in_captures; before InitGraphics
    void SetAnimate(bool on) { animate_ = on; }    // ui.toast_animate
    // ui.toast_with_panel "replace", with the window at its place: panels in its way make way until it
    // leaves. `any`: there are some now, which get a head start if they slide.
    void TakePlace(bool any) {
        SetPropW(hwnd_, kTakesPlaceProp, reinterpret_cast<HANDLE>(1));
        TellPanels();
        if (any && animate_) enter_at_ = GetTickCount64() + kPanelsLeadMs;
    }
    void SetHoldMs(ULONGLONG ms) { hold_ms_ = ms; }  // ui.toast_duration
    // The live toast's sound: `event`'s as the card shows (a pending save's comes with its result),
    // if its row's Sound is on in `cfg`. Never set by --toasttest or --drive: those stay silent.
    void SetSound(const ombra::Config* cfg, std::wstring event) { sound_cfg_ = cfg; sound_event_ = std::move(event); }
    // The card's height for this toast: two lines when it will ever show a detail line (a save
    // always may: its result's), and the time bar's foot. Theme and DPI set first.
    float CardHeight(bool save) const;
    // The bar in --toasttest's still frame: how much of it is left, 0..1.
    float test_bar_fill = 0.0f;
    bool test_pending = false;  // --toasttest's "save": drawn as the live pending card, no track

private:
    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    LRESULT HandleMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    ToastCard MakeCard() const;
    void DrawCard();
    bool PollSaveResult();  // true once a pending save's result has replaced the card's content
    // A pending card's countdown, and its end and names re-read when the engine `changed` them;
    // true if the card needs drawing again.
    bool RefreshPending(bool changed);
    bool Animate(bool enter) { return SlidePopup(gfx_, surface_, spot_, attached_, enter, dpi_scale); }
    ULONGLONG EnterMs() const { return animate_ ? kEnterMs : 0; }
    // The time bar's fill as a child visual whose clip DWM drains over the hold, after `delay_sec`
    // (what is left of the enter): no frame drawn in this process while it runs.
    bool StartBar(double delay_sec);
    bool StartBarOnce(double delay_sec);
    void PlayCardSound() const {
        if (sound_cfg_ && !sound_event_.empty()) PlayToastSound(*sound_cfg_, sound_event_, /*wait=*/false);
    }

    static constexpr size_t kSaveWaits = 6;  // five results, then the change event
    static constexpr DWORD  kSaveResults = 5;
    HWND hwnd_ = nullptr;
    std::vector<HANDLE> waits_;
    HANDLE info_ = nullptr;
    std::shared_ptr<const FileIcon> picture_;  // LoadPicture
    bool compact_ = false;
    bool details_ = true;
    bool time_bar_ = true;
    bool animate_ = true;
    bool in_captures_ = true;
    ULONGLONG hold_ms_ = 3000;
    bool pending_ = false;
    const ombra::Config* sound_cfg_ = nullptr;
    std::wstring sound_event_;
    ULONGLONG start_tick_ = 0;
    ULONGLONG enter_at_   = 0;  // it doesn't come in before
    int64_t start_qpc_ = 0, end_qpc_ = 0, qpc_freq_ = 1;
    ToastSpot spot_ = ToastSpot::TopRight;
    bool attached_ = false;
    D2D1_RECT_F card_{};

    PopupGraphics gfx_;
    PopupSurface  surface_;
    ComPtr<IDCompositionVisual> bar_visual_;
    ComPtr<IDCompositionSurface> bar_surface_;
    ComPtr<IDCompositionRectangleClip> bar_clip_;

    ComPtr<IWICImagingFactory>  wic_factory_;

    Theme theme_;
};

bool ToastWindow::InitGraphics(bool warp, HMONITOR mon) {
    if (gfx_.d3d) return true;
    if (!gfx_.Init(warp, mon)) return false;
    theme_.InitFonts(gfx_.dwrite.Get());
    return true;
}

bool ToastWindow::CreateHostWindow(int x, int y, int width, int height) {
    // ui.toast_in_captures off: screen capture (Ombra's own, OBS, Discord) never sees the popup.
    hwnd_ = CreatePopupWindow(kToastWindowClass, L"" OMBRA_PRODUCT_NAME " Toast", WndProc,
                              RECT{x, y, x + width, y + height}, in_captures_, this);
    if (!hwnd_) return false;
    dpi_scale = static_cast<float>(GetDpiForWindow(hwnd_)) / 96.0f;
    theme_.SetFontScale(dpi_scale);
    return true;
}

// The visual tree isn't committed here: RunLoop does, with the first animation if there is one, so
// the window never composes a frame of the card at rest before the enter animation starts.
bool ToastWindow::CreateSwapchainAndDComp(int width, int height) {
    return hwnd_ && surface_.Create(gfx_, hwnd_, width, height);
}

float ToastWindow::CardHeight(bool save) const {
    return MakeCard().FitHeight(theme_, dpi_scale, save);
}

// The card is ToastCard (ui/containers.h), at `card_`. A pending save shows no track: its bar
// starts with the result.
ToastCard ToastWindow::MakeCard() const {
    ToastCard card;
    card.title = info.text.title;
    card.detail = info.text.detail;
    card.stat = info.text.stat;
    card.icon = info.icon;
    card.tone = info.tone;
    card.brand = info.brand;
    card.picture.picture = picture_;
    card.app = app;
    card.details = details_;
    card.note = note;
    card.compact = compact_;
    card.spot = spot_;
    card.attached = attached_;
    card.time_bar = time_bar_;
    card.bar_track = !pending_ && !test_pending;
    card.bar_fill = test_bar_fill;
    card.bounds = card_;
    return card;
}

void ToastWindow::DrawCard() {
    Canvas canvas(gfx_.dc.Get(), theme_.TextRendering());
    MakeCard().Draw(canvas, theme_, dpi_scale);
}

void ToastWindow::RenderCard() {
    if (!gfx_.dc || !surface_.bitmap) return;
    gfx_.dc->BeginDraw();
    gfx_.dc->Clear(D2D1::ColorF(0, 0, 0, 0));
    DrawCard();
    HRESULT hr = gfx_.dc->EndDraw();
    // Present(0): nothing is paced by this present any more, so don't block on a vsync.
    if (SUCCEEDED(hr) && surface_.swapchain) surface_.swapchain->Present(0, 0);
}

bool ToastWindow::StartBar(double delay_sec) {
    if (bar_visual_) return false;  // already running
    if (StartBarOnce(delay_sec)) return true;
    // A part-built bar: dropped, so the result's call can try again.
    if (bar_visual_ && surface_.visual) surface_.visual->RemoveVisual(bar_visual_.Get());
    bar_visual_.Reset();
    bar_clip_.Reset();
    bar_surface_.Reset();
    return false;
}

bool ToastWindow::StartBarOnce(double delay_sec) {
    if (!time_bar_ || compact_ || !gfx_.dcomp || !surface_.visual || !surface_.bitmap) return false;
    const ToastCard card = MakeCard();
    const D2D1_RECT_F track = card.BarTrack(theme_, dpi_scale);
    const UINT w = static_cast<UINT>(std::ceil(track.right - track.left));
    const UINT h = static_cast<UINT>(std::ceil(track.bottom - track.top));
    if (!w || !h) return false;

    // The fill: one solid surface of the tone, drawn once.
    HRESULT hr = gfx_.dcomp->CreateSurface(w, h, DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_ALPHA_MODE_PREMULTIPLIED, &bar_surface_);
    if (FAILED(hr)) return false;
    ComPtr<IDXGISurface> dxgi;
    POINT at{};
    if (FAILED(bar_surface_->BeginDraw(nullptr, IID_PPV_ARGS(&dxgi), &at))) return false;
    const D2D1_BITMAP_PROPERTIES1 bp = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96.0f, 96.0f);
    ComPtr<ID2D1Bitmap1> target;
    hr = gfx_.dc->CreateBitmapFromDxgiSurface(dxgi.Get(), &bp, &target);
    if (SUCCEEDED(hr)) {
        gfx_.dc->SetTarget(target.Get());
        gfx_.dc->BeginDraw();
        gfx_.dc->SetTransform(D2D1::Matrix3x2F::Identity());
        ComPtr<ID2D1SolidColorBrush> brush;
        gfx_.dc->CreateSolidColorBrush(card.Hue(theme_), &brush);
        if (brush)
            gfx_.dc->FillRectangle(D2D1::RectF(static_cast<float>(at.x), static_cast<float>(at.y),
                                                    static_cast<float>(at.x + w), static_cast<float>(at.y + h)),
                                        brush.Get());
        hr = gfx_.dc->EndDraw();
        gfx_.dc->SetTarget(surface_.bitmap.Get());
    }
    bar_surface_->EndDraw();
    if (FAILED(hr)) return false;

    // Its clip, rounded as the track is, drains from the right: full until the enter ends, then
    // linear to nothing over the hold.
    if (FAILED(gfx_.dcomp->CreateVisual(&bar_visual_)) || FAILED(gfx_.dcomp->CreateRectangleClip(&bar_clip_)))
        return false;
    const float fw = static_cast<float>(w), r = static_cast<float>(h) / 2;
    bar_clip_->SetLeft(0.0f);
    bar_clip_->SetTop(0.0f);
    bar_clip_->SetBottom(static_cast<float>(h));
    bar_clip_->SetTopLeftRadiusX(r);
    bar_clip_->SetTopLeftRadiusY(r);
    bar_clip_->SetTopRightRadiusX(r);
    bar_clip_->SetTopRightRadiusY(r);
    bar_clip_->SetBottomLeftRadiusX(r);
    bar_clip_->SetBottomLeftRadiusY(r);
    bar_clip_->SetBottomRightRadiusX(r);
    bar_clip_->SetBottomRightRadiusY(r);
    ComPtr<IDCompositionAnimation> right;
    if (FAILED(gfx_.dcomp->CreateAnimation(&right))) return false;
    const double hold = static_cast<double>(hold_ms_) / 1000.0, delay = (std::max)(0.0, delay_sec);
    if (delay > 0) right->AddCubic(0.0, fw, 0.0f, 0.0f, 0.0f);
    right->AddCubic(delay, fw, -fw / static_cast<float>(hold), 0.0f, 0.0f);
    right->End(delay + hold, 0.0f);
    bar_clip_->SetRight(right.Get());
    bar_visual_->SetContent(bar_surface_.Get());
    bar_visual_->SetOffsetX(track.left);
    bar_visual_->SetOffsetY(track.top);
    bar_visual_->SetClip(bar_clip_.Get());
    // A child: it rides the card's slide and fade.
    if (FAILED(surface_.visual->AddVisual(bar_visual_.Get(), TRUE, nullptr))) return false;
    return SUCCEEDED(gfx_.dcomp->Commit());
}

bool ToastWindow::RenderOffscreenTest(int width, int height, const std::wstring& out_png_path, bool alpha, float scale) {
    if (!InitGraphics(/*warp=*/true)) return false;

    D3D11_TEXTURE2D_DESC td{};
    td.Width = width;
    td.Height = height;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;

    ComPtr<ID3D11Texture2D> tex;
    HRESULT hr = gfx_.d3d->CreateTexture2D(&td, nullptr, &tex);
    if (FAILED(hr)) return false;

    ComPtr<IDXGISurface> surface;
    hr = tex.As(&surface);
    if (FAILED(hr)) return false;

    D2D1_BITMAP_PROPERTIES1 bp = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
        96.0f, 96.0f);

    ComPtr<ID2D1Bitmap1> target_bm;
    hr = gfx_.dc->CreateBitmapFromDxgiSurface(surface.Get(), &bp, &target_bm);
    if (FAILED(hr)) return false;

    gfx_.dc->SetTarget(target_bm.Get());
    surface_.bitmap = target_bm;
    dpi_scale = scale;
    theme_.SetFontScale(dpi_scale);

    // The card over a busy, game-like backdrop, so translucency and contrast can be judged.
    {
        const float m = kTestMarginPx * scale;
        gfx_.dc->BeginDraw();
        // alpha: the card alone on transparency, for compositing over real footage (the demo video).
        if (alpha) gfx_.dc->Clear(D2D1::ColorF(0, 0, 0, 0));
        else {
        ComPtr<ID2D1GradientStopCollection> stops;
        const D2D1_GRADIENT_STOP gs[] = {{0.0f, D2D1::ColorF(0.95f, 0.55f, 0.20f)}, {0.45f, D2D1::ColorF(0.15f, 0.35f, 0.45f)},
                                         {1.0f, D2D1::ColorF(0.05f, 0.08f, 0.12f)}};
        gfx_.dc->CreateGradientStopCollection(gs, 3, &stops);
        ComPtr<ID2D1LinearGradientBrush> grad;
        gfx_.dc->CreateLinearGradientBrush(
            D2D1::LinearGradientBrushProperties(D2D1::Point2F(0, 0), D2D1::Point2F(static_cast<float>(width), static_cast<float>(height))),
            stops.Get(), &grad);
        gfx_.dc->FillRectangle(D2D1::RectF(0, 0, static_cast<float>(width), static_cast<float>(height)), grad.Get());
        ComPtr<ID2D1SolidColorBrush> spot;
        gfx_.dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 0.9f, 0.9f), &spot);
        gfx_.dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(m + 60.0f, m + 10.0f), 40.0f, 26.0f), spot.Get());
        spot->SetColor(D2D1::ColorF(0.9f, 0.2f, 0.2f, 1.0f));
        gfx_.dc->FillRectangle(D2D1::RectF(width - m - 90.0f, m + 30.0f, width - m - 30.0f, height - 6.0f), spot.Get());
        }
        // In the middle, moved onto the edges an attached one grows out of.
        card_ = D2D1::RectF(m, m, width - m, height - m);
        if (attached_) {
            const float dx = ToastSpotCenter(spot_) ? 0.0f : ToastSpotRight(spot_) ? m : -m, dy = ToastSpotTop(spot_) ? -m : m;
            card_ = D2D1::RectF(card_.left + dx, card_.top + dy, card_.right + dx, card_.bottom + dy);
        }
        DrawCard();
        gfx_.dc->EndDraw();
    }

    gfx_.dc->SetTarget(nullptr);
    surface_.bitmap.Reset();

    D3D11_TEXTURE2D_DESC staging_desc = td;
    staging_desc.Usage = D3D11_USAGE_STAGING;
    staging_desc.BindFlags = 0;
    staging_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;

    ComPtr<ID3D11Texture2D> staging;
    hr = gfx_.d3d->CreateTexture2D(&staging_desc, nullptr, &staging);
    if (FAILED(hr)) return false;

    gfx_.d3d_context->CopyResource(staging.Get(), tex.Get());

    D3D11_MAPPED_SUBRESOURCE mapped{};
    hr = gfx_.d3d_context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped);
    if (FAILED(hr)) return false;

    const uint8_t* pixels = static_cast<const uint8_t*>(mapped.pData);
    bool saved = true;
    if (!out_png_path.empty() && wic_factory_) {
        size_t slash = out_png_path.find_last_of(L"\\/");
        if (slash != std::wstring::npos) CreateDirectoryW(out_png_path.substr(0, slash).c_str(), nullptr);
        if (alpha) {
            // The PNG is straight alpha; the texture is premultiplied.
            std::vector<uint8_t> straight(static_cast<size_t>(width) * height * 4);
            for (int y = 0; y < height; ++y)
                for (int x = 0; x < width; ++x) {
                    const uint8_t* s = pixels + static_cast<size_t>(y) * mapped.RowPitch + x * 4;
                    uint8_t* d = straight.data() + (static_cast<size_t>(y) * width + x) * 4;
                    const int a = s[3];
                    for (int c = 0; c < 3; ++c) d[c] = a ? static_cast<uint8_t>((std::min)(255, (s[c] * 255 + a / 2) / a)) : 0;
                    d[3] = static_cast<uint8_t>(a);
                }
            saved = SaveBgraToPng(wic_factory_.Get(), width, height, straight.data(), width * 4, out_png_path);
        } else {
            saved = SaveBgraToPng(wic_factory_.Get(), width, height, pixels, mapped.RowPitch, out_png_path);
        }
    }

    gfx_.d3d_context->Unmap(staging.Get(), 0);
    return saved;
}

void ToastWindow::Close() {
    if (gfx_.dc) gfx_.dc->SetTarget(nullptr);
    bar_visual_.Reset();
    bar_clip_.Reset();
    bar_surface_.Reset();
    surface_.Reset();
    if (hwnd_) {
        HWND h = hwnd_;
        hwnd_ = nullptr;
        DestroyWindow(h);
    }
}

bool ToastWindow::RefreshPending(bool changed) {
    if (!pending_) return false;
    std::wstring name = app;
    if (changed && info_) {  // the engine moved the end or the names: read them again
        if (const void* view = MapViewOfFile(info_, FILE_MAP_READ, 0, 0, sizeof(ombra::SaveToastInfo))) {
            if (const auto live = ombra::ReadToastLive(*static_cast<const ombra::SaveToastInfo*>(view))) {
                end_qpc_ = live->end_qpc;
                name     = live->app;
            }
            UnmapViewOfFile(view);
        }
    }
    if (end_qpc_ == ombra::kToastWithdrawn) return false;  // it leaves as it is
    ombra::ToastText text = ombra::PendingSaveText(end_qpc_, QpcNow(), qpc_freq_);
    if (text.title == info.text.title && text.detail == info.text.detail && name == app) return false;
    info.text = std::move(text);
    app       = name;
    return true;
}

bool ToastWindow::PollSaveResult() {
    if (!pending_) return false;
    // The results only: the change event after them is RefreshPending's.
    const DWORD r = WaitForMultipleObjects(kSaveResults, waits_.data(), FALSE, 0);
    const wchar_t* event = nullptr;
    if (r == WAIT_OBJECT_0)          event = L"save_ok";
    else if (r == WAIT_OBJECT_0 + 1) event = L"save_nothing_new";
    else if (r == WAIT_OBJECT_0 + 2 || r == WAIT_OBJECT_0 + 3 || r == WAIT_FAILED) event = L"save_failed";
    else if (r == WAIT_OBJECT_0 + 4) event = L"save_elsewhere";
    else if (QpcNow() >= ombra::PendingGiveUpQpc(start_qpc_, end_qpc_, qpc_freq_)) event = L"save_failed";
    if (!event) return false;
    float down_seconds = 0;
    if (r == WAIT_OBJECT_0 + 1 && info_) {
        if (const void* view = MapViewOfFile(info_, FILE_MAP_READ, 0, 0, sizeof(ombra::SaveToastInfo))) {
            down_seconds = static_cast<const ombra::SaveToastInfo*>(view)->down_seconds;
            UnmapViewOfFile(view);
        }
        if (down_seconds > 0) event = L"save_recording_down";
    }
    ombra::PartlySaved saved_some;
    if (r == WAIT_OBJECT_0 + 2 && info_) {  // the engine's own answer, not its exit
        if (const void* view = MapViewOfFile(info_, FILE_MAP_READ, 0, 0, sizeof(ombra::SaveToastInfo))) {
            saved_some = static_cast<const ombra::SaveToastInfo*>(view)->partly;
            UnmapViewOfFile(view);
        }
        if (saved_some.Any()) event = L"save_partly";
    }
    LookupToastInfo(event, &info);
    if (down_seconds > 0) info.text = ombra::SaveRecordingDownText(down_seconds);
    if (saved_some.Any()) info.text = ombra::PartlySavedText(saved_some);
    if (sound_cfg_) sound_event_ = event;
    if ((r == WAIT_OBJECT_0 || r == WAIT_OBJECT_0 + 4) && info_) {
        if (const void* view = MapViewOfFile(info_, FILE_MAP_READ, 0, 0, sizeof(ombra::SaveToastInfo))) {
            const auto& saved = *static_cast<const ombra::SaveToastInfo*>(view);
            if (r == WAIT_OBJECT_0) info.text = ombra::SavedToastText(saved);
            else ShowLastResort(&info, event, ombra::ToastLastResort(saved));
            UnmapViewOfFile(view);
        }
    }
    pending_ = false;
    return true;
}

void ToastWindow::RunLoop() {
    LARGE_INTEGER freq{};
    QueryPerformanceFrequency(&freq);
    qpc_freq_  = freq.QuadPart > 0 ? freq.QuadPart : 1;
    start_qpc_ = QpcNow();
    RefreshPending(/*changed=*/false);  // the countdown from the first frame (SetSaveWaits read the end)
    PollSaveResult();  // a save that finished before this process got here shows its result directly
    if (pending_ && end_qpc_ == ombra::kToastWithdrawn) { Close(); return; }

    // Content first, then the enter animation and the visual tree in one Commit: the first composed
    // frame is already the animation's t=0 (transparent, offset), so nothing flashes and no glyph
    // rasterization lands mid-motion.
    RenderCard();
    const ULONGLONG ready = GetTickCount64();
    if (ready < enter_at_) Sleep(static_cast<DWORD>(enter_at_ - ready));
    start_tick_ = GetTickCount64();
    if (animate_) Animate(/*enter=*/true);
    else gfx_.dcomp->Commit();  // the visual is at rest from the start
    if (!pending_) {
        StartBar(static_cast<double>(EnterMs()) / 1000.0);
        PlayCardSound();  // with the card's first frame; a pending save's waits for its result
    }

    // Spawn-to-first-frame, so a normal save shows how long process startup costs.
    FILETIME created{}, unused{}, now{};
    if (GetProcessTimes(GetCurrentProcess(), &created, &unused, &unused, &unused)) {
        GetSystemTimePreciseAsFileTime(&now);
        const auto ticks = [](const FILETIME& f) {
            return (static_cast<ULONGLONG>(f.dwHighDateTime) << 32) | f.dwLowDateTime;
        };
        const double waited = ready < enter_at_ ? static_cast<double>(start_tick_ - ready) : 0.0;  // for the panels, not startup
        ombra::Log::Info("toast first frame %.0f ms after spawn on %ls%s%s",
                         static_cast<double>(ticks(now) - ticks(created)) / 10000.0 - waited, gfx_.adapter_name.c_str(),
                         pending_ ? " (save still running)" : "", waited > 0 ? ", then waited for a panel to make way" : "");
    }

    // No timers: block on the save handles (while pending) and the message queue, with the next
    // phase deadline as the timeout. Deadlines only need ~16 ms precision; DWM owns the motion.
    ULONGLONG leave_at = pending_ ? 0 : start_tick_ + EnterMs() + hold_ms_;
    ULONGLONG close_at = 0;
    while (IsOpen()) {
        const ULONGLONG t = GetTickCount64();
        if (close_at) {
            if (t >= close_at) { Close(); break; }
        } else if (!pending_ && t >= leave_at) {
            if (!animate_) {
                const bool took = RemovePropW(hwnd_, kTakesPlaceProp) != nullptr;
                Close();
                if (took) TellPanels();  // its place is free now
                break;
            }
            Animate(/*enter=*/false);
            if (RemovePropW(hwnd_, kTakesPlaceProp)) TellPanels();
            close_at = t + kLeaveMs;
            continue;
        }
        DWORD timeout = 0;
        if (pending_ && !close_at) {
            // The countdown's next second, else the give-up: in QPC, as the engine's end is.
            const int64_t qpc  = QpcNow();
            int64_t       next = ombra::PendingGiveUpQpc(start_qpc_, end_qpc_, qpc_freq_);
            if (const int64_t change = ombra::PendingTitleChangeQpc(end_qpc_, qpc, qpc_freq_))
                next = (std::min)(next, change);
            const int64_t ms = next > qpc ? (next - qpc) * 1000 / qpc_freq_ + 1 : 0;
            timeout = static_cast<DWORD>((std::min<int64_t>)(ms, 0x7FFFFFFF));
        } else {
            const ULONGLONG deadline = close_at ? close_at : leave_at;
            timeout = static_cast<DWORD>(deadline > t ? deadline - t : 0);
        }
        const DWORD n = pending_ ? static_cast<DWORD>(waits_.size()) : 0;
        // The change event is auto-reset: this wait consumes it, so its return is the only notice.
        const DWORD woke = MsgWaitForMultipleObjects(n, n ? waits_.data() : nullptr, FALSE, timeout, QS_ALLINPUT);
        const bool changed = pending_ && woke == WAIT_OBJECT_0 + kSaveResults;

        if (PollSaveResult()) {
            RenderCard();  // swap "Saving clip…" for the result in place; the card is already in view
            const ULONGLONG tick = GetTickCount64(), hold_from = (std::max)(tick, start_tick_ + EnterMs());
            leave_at = hold_from + hold_ms_;
            StartBar(static_cast<double>(hold_from - tick) / 1000.0);
            PlayCardSound();
        } else if (RefreshPending(changed)) {
            RenderCard();  // a second off the countdown, or another app joined the clip
        } else if (pending_ && end_qpc_ == ombra::kToastWithdrawn) {
            pending_ = false;  // nothing more to wait for: it leaves on the next pass
            leave_at = 0;
        }
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) { Close(); break; }
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }
}

LRESULT CALLBACK ToastWindow::WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    ToastWindow* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
        self = reinterpret_cast<ToastWindow*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<ToastWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    if (self) return self->HandleMessage(hwnd, msg, wp, lp);
    return DefWindowProcW(hwnd, msg, wp, lp);
}

LRESULT ToastWindow::HandleMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_PAINT: {
            PAINTSTRUCT ps;
            BeginPaint(hwnd, &ps);
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_DESTROY:
            hwnd_ = nullptr;
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

}  // namespace

std::vector<std::wstring> ToastEventNames() {
    size_t n = 0;
    const ToastEntry* entries = ToastEntries(&n);
    std::vector<std::wstring> names;
    for (size_t i = 0; i < n; ++i) names.emplace_back(entries[i].event);
    return names;
}

bool ToastCardFor(const std::wstring& event, const ombra::NoticeParams& params, ToastCard* out) {
    ToastInfo info{};
    if (!LookupToastInfo(event, &info)) return false;
    out->note.clear();  // every field the card words is set, so a reused card keeps nothing stale
    ApplyEventParams(event, params, &info, &out->note);
    out->app = params.app;
    out->title = info.text.title;
    out->detail = info.text.detail;
    out->stat = info.text.stat;
    out->icon = info.icon;
    out->tone = info.tone;
    out->brand = info.brand;
    out->picture = {};
    return true;
}

ToastCard SampleToastCard(const std::function<const ombra::JsonValue*(const char* key)>& value) {
    using Type = ombra::JsonValue::Type;
    const auto text = [&](const char* key, const char* fallback) {
        const auto* v = value(key);
        return v && v->type == Type::String ? v->str : std::string(fallback);
    };
    const auto on = [&](const char* key) {
        const auto* v = value(key);
        return v && v->type == Type::Bool ? v->b : true;
    };
    ToastCard card;
    ToastCardFor(L"save_ok", {}, &card);
    ombra::SaveToastInfo saved;
    saved.clips = 1;
    if (const auto* v = value("buffer.seconds"); v && v->type == Type::Number) saved.seconds = static_cast<float>(v->num);
    const ombra::ToastText words = ombra::SavedToastText(saved);
    card.title     = words.title;
    card.detail    = words.detail;
    card.stat      = words.stat;
    card.compact   = text("ui.toast_style", "card") == "compact";
    card.attached  = text("ui.toast_attach", "attached") == "attached";
    card.details   = on("ui.toast_details");
    card.time_bar  = on("ui.toast_time_bar");
    card.bar_fill  = 0.6f;  // a still from mid-hold, as --toasttest draws it
    return card;
}

ToastPlacement PlaceToast(ToastSpot spot, bool attached, const RECT& area, int card_w, int card_h, float radius, float s) {
    const bool centre = ToastSpotCenter(spot), right = ToastSpotRight(spot), top = ToastSpotTop(spot);
    const int fillet = attached ? static_cast<int>(std::ceil(radius)) : 0;
    // The window reaches the edge its card slides from, so the card isn't cut short of it: a centre
    // one's covers the margin a corner's leaves outside.
    const int gap = attached ? 0 : static_cast<int>((centre ? kMarginDip : kEdgeGapDip) * s);
    const int margin = attached || centre ? 0 : static_cast<int>(kMarginDip * s);
    ToastPlacement p;
    int left = 0, up = 0;  // the card in the window
    if (centre) {
        p.w = card_w + 2 * fillet;
        p.h = card_h + gap;
        p.x = area.left + (area.right - area.left - p.w) / 2;
        left = fillet;
        up = top ? gap : 0;
    } else {
        p.w = card_w + gap + fillet;
        p.h = card_h + fillet;
        p.x = right ? area.right - p.w : area.left;
        left = right ? fillet : gap;
        up = top ? 0 : fillet;
    }
    p.y = top ? area.top + margin : area.bottom - p.h - margin;
    p.card = D2D1::RectF(static_cast<float>(left), static_cast<float>(up), static_cast<float>(left + card_w),
                         static_cast<float>(up + card_h));
    return p;
}

bool PanelInWay(const RECT& toast, const RECT& panel, float s) {
    const int gap = static_cast<int>(std::lround(kPanelGapDip * s));
    return toast.left < panel.right + gap && panel.left < toast.right + gap && toast.top < panel.bottom + gap &&
           panel.top < toast.bottom + gap;
}

DWORD ToastInPlaceOf(const RECT& panel) {
    HWND toast = nullptr;
    while ((toast = FindWindowExW(nullptr, toast, kToastWindowClass, nullptr)) != nullptr) {
        RECT  r{};
        DWORD pid = 0;
        if (GetPropW(toast, kTakesPlaceProp) && GetWindowRect(toast, &r) &&
            MonitorFromRect(&r, MONITOR_DEFAULTTONEAREST) == MonitorFromRect(&panel, MONITOR_DEFAULTTONEAREST) &&
            PanelInWay(r, panel, static_cast<float>(GetDpiForWindow(toast)) / 96.0f) && GetWindowThreadProcessId(toast, &pid))
            return pid;
    }
    return 0;
}

std::optional<ToastPlacement> PlaceToastPast(const std::vector<RECT>& panels, ToastSpot spot, bool attached, const RECT& area,
                                             int card_w, int card_h, float radius, float s) {
    ToastPlacement p   = PlaceToast(spot, attached, area, card_w, card_h, radius, s);
    const bool     top = ToastSpotTop(spot);
    const int      gap = static_cast<int>(std::lround(kPanelGapDip * s));
    // What is seen: an attached one's window, for its fillets; a floating one's card, without the
    // empty gap its window has.
    const auto seen = [&]() -> RECT {
        if (attached) return {p.x, p.y, p.x + p.w, p.y + p.h};
        return {p.x + std::lround(p.card.left), p.y + std::lround(p.card.top), p.x + std::lround(p.card.right),
                p.y + std::lround(p.card.bottom)};
    };
    // Each step clears one panel for good, since it only ever moves away from the edge.
    for (size_t i = 0; i <= panels.size(); ++i) {
        const RECT c   = seen();
        const auto hit = std::find_if(panels.begin(), panels.end(), [&](const RECT& o) { return PanelInWay(c, o, s); });
        if (hit == panels.end()) {
            const int  margin = static_cast<int>(kMarginDip * s);  // to the other edge, once moved
            const bool moved  = i > 0;
            if (moved && (c.top < area.top + margin || c.bottom > area.bottom - margin)) return std::nullopt;
            // A centre one slides up or down: its window ends at the panel, so it never crosses it.
            const int spare = ToastSpotCenter(spot) ? p.h - card_h - gap : 0;
            if (moved && spare > 0) {
                p.h -= spare;
                if (top) {
                    p.y += spare;
                    p.card.top -= static_cast<float>(spare);
                    p.card.bottom -= static_cast<float>(spare);
                }
            }
            return p;
        }
        if (attached) return std::nullopt;
        p.y += top ? hit->bottom + gap - c.top : hit->top - gap - c.bottom;
    }
    return std::nullopt;
}

ToastStand StandToast(const std::vector<RECT>& panels, ToastSpot spot, bool attached, const RECT& edge_area, const RECT& work_area,
                      const std::function<SIZE(bool attached)>& card, float radius, float s) {
    const auto place = [&](bool at_edge, const std::vector<RECT>& past) {
        const SIZE size = card(at_edge);
        return PlaceToastPast(past, spot, at_edge, at_edge ? edge_area : work_area, size.cx, size.cy, radius, s);
    };
    if (const auto clear = place(attached, panels)) return {*clear, attached};
    if (attached)
        if (const auto clear = place(false, panels)) return {*clear, false};
    return {place(attached, {}).value_or(ToastPlacement{}), attached};
}

int RunToast(const std::wstring& event, std::vector<HANDLE> save_waits, HANDLE save_info, bool sound_only) {
    ToastInfo info{};
    if (!LookupToastInfo(event, &info)) {
        ombra::Log::Error("RunToast: unrecognized event \"%ls\"", event.c_str());
        return 1;
    }

    // Local, self-contained config read -- no pipe/engine connection. The popup rows
    // (ui.toast_on_*) aren't re-checked here: ombra.exe already decided to show this one, and an
    // app's toast pops up whatever they say. The sound is decided here, from the event's row.
    const ombra::ConfigLoadResult loaded = ombra::LoadConfig();
    const ombra::Config& cfg = loaded.config;
    if (sound_only) {  // the popup's row is off, its sound's isn't: no window, no device
        PlayToastSound(cfg, event, /*wait=*/true);
        return 0;
    }
    const ToastSpot spot = ParseToastSpot(cfg.ui_toast_position);
    const bool attached = cfg.ui_toast_attach == "attached";

    // Anchor to whatever monitor the foreground app (the game, most of the time) is on -- a toast
    // that pops up on a monitor the user isn't looking at is worse than not showing one at all.
    HWND fg = GetForegroundWindow();
    HMONITOR mon = fg ? MonitorFromWindow(fg, MONITOR_DEFAULTTOPRIMARY)
                      : MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    GetMonitorInfoW(mon, &mi);

    ToastWindow toast;
    toast.info = info;
    toast.SetSaveWaits(std::move(save_waits), save_info);
    ombra::NoticeParams params;
    params.seconds     = toast.info_seconds;
    params.count       = toast.info_count;
    params.reason      = toast.info_reason;
    params.title       = toast.info_title;
    params.last_resort = toast.last_resort;
    params.displays_down = toast.displays_down;
    params.partly        = toast.partly;
    ApplyEventParams(event, params, &toast.info, &toast.note);
    toast.LoadPicture(toast.info_icon);
    toast.SetCompact(cfg.ui_toast_style == "compact");
    toast.SetDetails(cfg.ui_toast_details);
    toast.SetTimeBar(cfg.ui_toast_time_bar);
    toast.SetInCaptures(cfg.ui_toast_in_captures);
    toast.SetAnimate(cfg.ui_toast_animate);
    toast.SetHoldMs(static_cast<ULONGLONG>((std::clamp)(static_cast<int>(cfg.ui_toast_duration), 1, 15)) * 1000);
    toast.SetSound(&cfg, event);  // a pending save's becomes its result's
    if (!toast.InitGraphics(/*warp=*/false, mon)) return 1;
    ApplyPopupTheme(toast.GetTheme(), loaded);

    // The window is created once, at its final resting spot, and never moved again: repositioning
    // a topmost/NOREDIRECTIONBITMAP/DComp popup with SetWindowPos on every ~15-33ms timer tick was visibly
    // stuttery (DWM has real per-move sync cost for a window with these attributes), and letting the
    // window travel out past the monitor's own edge could clip onto an adjacent monitor. The slide
    // is a DirectComposition offset animation on the visual (see Animate) --
    // free of both problems, since the window's screen footprint never changes.
    // An attached toast grows out of an edge that is there to see: the screen's own under a
    // fullscreen game, else the taskbar's.
    const RECT edge_area = CoversMonitor(fg, mi.rcMonitor) ? mi.rcMonitor : mi.rcWork;

    // First pass: create at a 96-dpi guess so we have an HWND to query the real per-monitor DPI
    // from. Second pass corrects size/position and creates the swapchain at the real scale.
    // The card's size comes from the theme's density (ToastCard::Height), set above.
    const bool save = toast.IsPending() || event == L"save_ok";
    const auto stand = [&](float scale, const std::vector<RECT>& panels) {
        const auto card = [&](bool at_edge) -> SIZE {
            toast.SetSpot(spot, at_edge);  // the card measures and draws itself by it
            return {static_cast<LONG>(std::ceil(ToastCard::Width(toast.GetTheme(), scale))), static_cast<LONG>(std::ceil(toast.CardHeight(save)))};
        };
        const ToastStand s = StandToast(panels, spot, attached, edge_area, mi.rcWork, card, ToastCard::EdgeRadius(toast.GetTheme(), scale), scale);
        toast.SetSpot(spot, s.attached);
        return s.at;
    };
    const ToastPlacement guess = stand(1.0f, {});
    if (!toast.CreateHostWindow(guess.x, guess.y, guess.w, guess.h)) return 1;

    // Past the add-ons' panels, which stay put; with no room past them, over them: what it says
    // matters more for these few seconds. Placed once: a panel that grows later goes under it.
    // Or in the place of those in its way, which leave it meanwhile.
    const std::vector<RECT> panels = PanelsOnScreen(mi.rcMonitor);
    const bool              takes  = cfg.ui_toast_with_panel == "replace";
    const ToastPlacement    at     = stand(toast.dpi_scale, takes ? std::vector<RECT>{} : panels);
    toast.SetCardRect(at.card);
    SetWindowPos(toast.Hwnd(), nullptr, at.x, at.y, at.w, at.h, SWP_NOACTIVATE | SWP_NOZORDER);

    if (takes) {
        const RECT window{at.x, at.y, at.x + at.w, at.y + at.h};
        toast.TakePlace(std::any_of(panels.begin(), panels.end(), [&](const RECT& p) { return PanelInWay(window, p, toast.dpi_scale); }));
    }

    if (!toast.CreateSwapchainAndDComp(at.w, at.h)) return 1;

    // SW_SHOWNOACTIVATE (not SW_SHOW): shows the window without activating it -- WS_EX_NOACTIVATE
    // already keeps it out of the foreground on click, but ShowWindow itself can still transfer
    // activation on some paths, so this belt-and-suspenders the "never steals focus" requirement.
    ShowWindow(toast.Hwnd(), SW_SHOWNOACTIVATE);
    toast.RunLoop();
    return 0;
}

int RunToastTest(const std::wstring& out_png_path, const std::wstring& event, bool compact, double seconds, bool alpha,
                 float scale, const std::wstring& app, uint32_t clips, const std::wstring& title,
                 const std::wstring& game, float bar_fill, const std::wstring& reason, const std::wstring& detail,
                 const std::wstring& picture, ToastSpot spot, bool attached) {
    ToastInfo info{};
    if (!LookupToastInfo(event, &info)) {
        ombra::Log::Error("RunToastTest: unrecognized event \"%ls\"", event.c_str());
        return 1;
    }
    // A pending save's seconds are the clip's footage still to come: its countdown.
    if (event == L"save" && seconds > 0) info.text = ombra::PendingSaveText(static_cast<int64_t>(seconds * 1000), 0, 1000);
    if (event == L"save_ok") {
        ombra::SaveToastInfo saved;
        saved.clips = clips;
        saved.seconds = static_cast<float>(seconds);
        ombra::SetToastGame(saved, game);
        info.text = ombra::SavedToastText(saved);
    }
    ombra::NoticeParams params;
    params.seconds = seconds;
    params.count   = clips;
    params.reason  = reason;
    if (event == L"save_partly") params.partly = {1, (std::max)(2u, clips), game == L"displays", true};
    ToastWindow toast;
    ApplyEventParams(event, params, &info, &toast.note);
    toast.note = reason;  // any event's, for wording trials
    if (event == L"clip_held") info.text = ombra::HeldClipText(title);  // the clip's own title
    else if (event == L"clip_recovered") info.text = ombra::ClipRecoveredText(title, seconds, clips);
    else if (!title.empty()) info.text.title = title;
    if (!detail.empty()) info.text.detail = detail;
    toast.info = info;
    toast.app = app;
    toast.LoadPicture(picture);
    toast.SetCompact(compact);
    toast.SetSpot(spot, attached);
    toast.test_bar_fill = std::clamp(bar_fill, 0.0f, 1.0f);
    toast.test_pending = event == L"save";
    // The card's size at `scale` (RenderOffscreenTest sets the font scale to it, as here).
    toast.GetTheme().SetFontScale(scale);
    toast.dpi_scale = scale;
    // Fonts before measuring: a note's wrapped height needs them (RunToast has them from InitGraphics).
    ComPtr<IDWriteFactory> dwrite;
    if (SUCCEEDED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                      reinterpret_cast<IUnknown**>(dwrite.GetAddressOf()))))
        toast.GetTheme().InitFonts(dwrite.Get());
    const float card_h = toast.CardHeight(event == L"save" || event == L"save_ok");
    const int w = static_cast<int>(std::ceil(ToastCard::Width(toast.GetTheme(), scale) + 2.0f * kTestMarginPx * scale));
    const int h = static_cast<int>(std::ceil(card_h + 2.0f * kTestMarginPx * scale));
    const bool ok = toast.RenderOffscreenTest(w, h, out_png_path, alpha, scale);
    return ok ? 0 : 1;
}

}  // namespace ombra_ui
