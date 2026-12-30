#pragma once

#include <windows.h>
#include <d3d11.h>
#include <dxgi1_3.h>
#include <d2d1_1.h>
#include <d2d1_1helper.h>
#include <dcomp.h>
#include <wrl/client.h>

#include "ombra-ui/ui/canvas.h"
#include "ombra-ui/clips_screen.h"
#include "ombra-ui/panel_buttons.h"
#include "ombra-ui/setup_screen.h"
#include "ombra-ui/ui/motion.h"
#include "ombra-ui/engine_events.h"
#include "ombra-ui/frame_clock.h"
#include "ombra-ui/hud_screen.h"
#include "ombra-ui/notifications_panel.h"
#include "ombra-ui/pipe_client.h"
#include "ombra-ui/screens.h"
#include "ombra-ui/ui/theme.h"
#include "ombra-ui/ui/attached_panel.h"
#include "ombra-ui/ui/controls.h"
#include "ombra-ui/ui/keys.h"
#include "ombra-ui/ui/widget.h"
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <functional>
#include <string>
#include <memory>
#include <optional>
#include <thread>
#include <vector>

namespace ombra_ui {

using Microsoft::WRL::ComPtr;

// What the window tells its owner and asks it, on the UI thread. Points are physical pixels in the
// window. Any On... may close it.
class WindowEvents {
public:
    virtual bool OnKey(const KeyEvent& e) = 0;  // false: not ours, the system may act on it
    virtual bool OnText(wchar_t ch) = 0;        // typed, apart from the keys; false as above
    virtual void OnPaste(const std::wstring& text) = 0;
    virtual void OnPointerMove(Point pt) = 0;
    virtual void OnPointerDown(Point pt) = 0;
    virtual void OnPointerUp(Point pt) = 0;
    virtual void OnPointerCancel() = 0;          // the press gets no release
    virtual void OnPointerLeave() = 0;           // only after a move that WantsPointerLeave
    virtual void OnSecondaryDown(Point pt) = 0;  // its menu comes on the release, as OnContextMenu
    virtual void OnContextMenu(std::optional<Point> pt) = 0;  // no point: from the keyboard
    virtual void OnWheel(float notches) = 0;     // up is positive
    virtual void OnFocusLost() = 0;
    virtual void OnSystemThemeChanged() = 0;
    virtual void OnStatusTimer() = 0;  // once a second
    virtual void OnMeterTimer() = 0;   // while SetMeterTicks
    virtual void OnFrameTick() = 0;    // while SetFrameTicks
    virtual void OnPaint() = 0;        // the system wants the window drawn
    virtual void OnPanelCards() = 0;   // the add-on panels' cards changed, while the window shows
    virtual void OnEngineEvent(EngineEvent e) = 0;
    virtual void OnUserLeft() = 0;  // the user switched to another app: close, without going back to the last one
    virtual void OnClose() = 0;     // the overlay hotkey, or the foreground is lost for good

    virtual bool RecordingShortcut() const = 0;  // every key is the shortcut's: none types or pastes
    virtual bool WantsPointerLeave() const = 0;  // asked after each move
    virtual bool StaysOpen() const = 0;  // asked when another app takes the foreground: true, and nothing is done about it

protected:
    ~WindowEvents() = default;
};

// Runs functions on the UI thread, from any thread. Holds the window by value, never the host, so a
// worker may outlive both: once the window is gone, or without one, what it posts is dropped. So a
// posted function may use the host (it only runs while the window lives), the worker itself may not.
class WindowPoster {
public:
    WindowPoster() = default;
    explicit WindowPoster(HWND hwnd) : hwnd_(hwnd) {}
    bool Open() const { return hwnd_ && IsWindow(hwnd_); }
    void operator()(std::function<void()> fn) const;

private:
    HWND hwnd_ = nullptr;
};

// The overlay's window on Windows: what it is drawn through, its input, timers and pointer, and its hold on
// the foreground.
// Lasts as long as its owner; the window in it only from Create to Close.
class OverlayWindow {
public:
    explicit OverlayWindow(WindowEvents& owner);
    ~OverlayWindow() { Close(); }
    OverlayWindow(const OverlayWindow&) = delete;
    OverlayWindow& operator=(const OverlayWindow&) = delete;

    // The display to open on. Remembers the window in front now, which HandBack returns to.
    HMONITOR PickMonitor();
    // The graphics device, on the GPU that drives `mon` when one is given. Before the rest.
    bool InitGraphics(HMONITOR mon);
    bool Create(const RECT& monitor_rect);  // not shown yet; false: Close it
    // Message-only: never shown, can't take focus or the foreground (--drive, the tests). Its frames go to a
    // width x height texture, which ReadFrame reads, also after Close. Again: only a new texture.
    bool CreateHeadless(int width, int height);
    bool MakeOffscreen(int width, int height);  // that texture alone, without a window
    enum class Foreground { NotTaken, Taken, TakenBack };  // TakenBack: from what a minimizing game left it to
    Foreground ShowAndTake();
    // Before Close, while this window still holds the foreground. Does nothing once the user has left.
    void HandBack();
    void Close();

    // One frame, shown once drawn. `draw` returns true to be called again first, on an empty canvas; then `side`,
    // if any, draws each of the Sides. False without a window to draw on. A lost graphics device closes it (OnClose).
    bool Frame(const std::function<bool(Canvas&)>& draw, const std::function<void(Canvas&, size_t)>& side);
    // The last frame, premultiplied BGRA, tightly packed. `second`: the first side's.
    bool ReadFrame(std::vector<uint8_t>& bgra, int& width, int& height, bool second = false) const;
    bool Headless() const { return own_.offscreen != nullptr; }
    ID3D11Device* VideoDevice() const { return video_device_ ? d3d_device_.Get() : nullptr; }  // null: can't decode video

    const RECT& Bounds() const { return bounds_; }  // on the desktop, as it opened
    float Scale() const;                            // of the display it is on

    // While the panels are arranged each other display has a window of its own, drawn with this one, which also
    // gets its mouse input in its own pixels: a drag goes straight across.
    struct Side {
        std::string device;
        RECT        bounds{};
        float       scale = 1;
    };
    bool SyncSides(bool wanted);  // to the displays that are on, or none; whether anything changed
    size_t SideCount() const { return side_windows_.size(); }
    const Side& SideAt(size_t i) const { return *side_windows_[i]; }
    const std::vector<ombra::ActiveDisplay>& Displays() const { return displays_; }  // that are on; while SyncSides wants them
    // Headless: a second display to the right. Before SyncSides.
    void SetSecondDisplayForDriver(int width, int height, float scale) { driver_second_ = {width, height, scale}; }

    void ForceFrameResultForTest(HRESULT hr) { forced_frame_hr_ = hr; }
    HRESULT FrameResultForTest() const { return frame_hr_; }  // of the last frame drawn; a failed one never shows

    HWND Hwnd() const { return hwnd_; }  // null while there is none
    HWND PreviousWindow() const { return prev_foreground_; }  // in front when the overlay opened
    WindowPoster Poster() const { return WindowPoster(hwnd_); }
    static constexpr UINT kEngineEventMessage = WM_APP + 13;  // for EngineEvents: comes back as OnEngineEvent

    bool Pressed() const { return pressed_; }  // the left button went down here and hasn't come up
    std::optional<Point> PointerOver() const;  // where the pointer is, if over this window
    void SetPointer(CursorKind kind);
    CursorKind Pointer() const { return pointer_; }
    void SetMeterTicks(bool on);  // ends with the window
    void SetFrameTicks(bool on);  // each vsync (frame_clock.h); ends with the window
    // One message through the window's own handler: another window's of ours, or the driver's.
    LRESULT Dispatch(UINT msg, WPARAM wp, LPARAM lp);

    // Makes room for the window `open` brings up; `on_return` runs once, when the user is back.
    void OpenExternal(const std::function<bool()>& open, std::function<void()> on_return);
    void NoteForegroundElsewhere() {
        if (on_external_return_) external_left_ = true;
    }

private:
    // First, so that every COM object below is released before it ends.
    struct ComApartment {
        const HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        ~ComApartment() { if (SUCCEEDED(hr)) CoUninitialize(); }
    } com_;

    // What a window of ours is drawn through: a swapchain, or a texture when headless.
    struct Surface {
        ComPtr<IDXGISwapChain1>     swapchain;
        ComPtr<IDCompositionTarget> target;
        ComPtr<IDCompositionVisual> visual;
        ComPtr<ID3D11Texture2D>     offscreen;
        ComPtr<ID2D1Bitmap1>        bitmap;
        void Detach();  // from its window; `offscreen` stays
    };
    bool Compose(HWND hwnd, int width, int height, Surface& out);
    bool MakeTexture(int width, int height, Surface& out);
    HRESULT Draw(const Surface& on, const std::function<void(Canvas&)>& draw);

    struct SideWindow : Side {
        OverlayWindow* window = nullptr;
        HWND           hwnd = nullptr;  // null when headless
        Surface        surface;
        ~SideWindow();
    };
    static LRESULT CALLBACK SideWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);

    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    static void CALLBACK OnForegroundChanged(HWINEVENTHOOK hook, DWORD event, HWND hwnd, LONG id_object,
                                             LONG id_child, DWORD thread, DWORD time_ms);
    // Makes this the foreground window (attaching to the current one's input); true if it is.
    bool TakeForeground();
    void DecideForegroundChanges();
    void NoteInput(UINT msg, WPARAM wp, LPARAM lp);
    void ReturnFromExternal();
    void Created();
    LRESULT Translate(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);  // into the owner's events

    WindowEvents& owner_;
    HWND hwnd_ = nullptr;
    FrameClock frame_clock_;
    bool pressed_ = false;
    CursorKind pointer_ = CursorKind::Arrow;  // WM_SETCURSOR re-applies it, else Windows resets it to the class arrow
    HWND prev_foreground_ = nullptr;
    HWINEVENTHOOK foreground_hook_ = nullptr;  // EVENT_SYSTEM_FOREGROUND, ShowAndTake to Close
    // A game in exclusive fullscreen minimizes itself when the overlay takes the foreground, and
    // Windows activates the next window: the first change after the show, with prev_foreground_ now
    // minimized, is taken back once instead of closing (DecideForegroundChanges).
    bool first_foreground_change_ = false;
    ULONGLONG shown_at_ms_ = 0;  // GetTickCount64 at the show, for that take-back's time limit
    // Foreground changes waiting for kForegroundTimerId, which runs after queued input so the
    // input times below are current when UserMovedForeground reads them.
    struct PendingForeground {
        DWORD pid;
        DWORD event_ms;
        std::wstring what;  // class and exe, for the log
    };
    std::vector<PendingForeground> pending_foreground_;
    bool switch_key_down_ = false;  // an Alt/Win press reached this window, its release hasn't
    bool has_switch_key_ = false;
    DWORD switch_key_ms_ = 0;
    bool has_own_input_ = false;
    DWORD own_input_ms_ = 0;
    int foreground_retakes_ = 0;  // apps' steals taken back since the show (capped: kMaxForegroundRetakes)
    std::function<void()> on_external_return_;
    bool external_left_ = false;  // another app took the foreground since the overlay was lowered

    RECT bounds_{};
    ComPtr<ID3D11Device>        d3d_device_;
    ComPtr<ID3D11DeviceContext> d3d_context_;
    ComPtr<IDXGIDevice>         dxgi_device_;
    ComPtr<IDXGIFactory2>       dxgi_factory_;
    ComPtr<ID2D1Factory1>       d2d_factory_;
    ComPtr<ID2D1Device>         d2d_device_;
    ComPtr<ID2D1DeviceContext>  d2d_context_;
    ComPtr<IDCompositionDevice> dcomp_device_;
    Surface                     own_;
    bool                        video_device_ = false;  // d3d_device_ has D3D11_CREATE_DEVICE_VIDEO_SUPPORT
    bool                        device_lost_ = false;
    HRESULT                     frame_hr_ = S_OK;
    HRESULT                     forced_frame_hr_ = S_OK;  // ForceFrameResultForTest
    std::vector<std::unique_ptr<SideWindow>> side_windows_;
    std::vector<ombra::ActiveDisplay>        displays_;
    struct DriverSecond {
        int   width = 0, height = 0;  // 0: none
        float scale = 1;
    } driver_second_;
};

class OverlayHost : public ScreenHost, private WindowEvents {
public:
    OverlayHost();
    ~OverlayHost() override;

    // The window's graphics device, on the GPU that drives `mon` when one is given, and the fonts
    bool InitGraphics(HMONITOR mon = nullptr);

    // Shows the overlay window over the active monitor
    bool Show(PipeClient* client = nullptr, ActiveScreen first_screen = ActiveScreen::Home);
    // The open clip kept as the user switches away, and opened again by the next Show on Home. Public for the driver.
    void KeepOpenClip();
    void ReopenLeftClip();
    std::vector<Control*> HeaderStopsForTest() { return HeaderStops(); }
    ActiveScreen ActiveScreenForTest() const { return active_screen_; }

    // Hides and destroys the overlay window, restoring previous foreground window
    void Hide();

    bool IsVisible() const { return window_.Hwnd() && IsWindowVisible(window_.Hwnd()); }

    // Headless test render: renders 1 frame to an offscreen D2D target and optionally writes PNG
    bool RenderOffscreenTest(int width, int height, const std::wstring& out_png_path,
                             bool* out_card_drawn = nullptr);

    // Selects which screen (and, for Settings, which rail icon -- 0..5, see SettingsScreen::
    // SetActiveRail) the next RenderOffscreenTest call renders. Test-only -- the real overlay
    // always starts on Home via Show().
    void SetTestScreen(ActiveScreen screen, int settings_rail_index = 0, int settings_sub_tab_index = 0);
    // Test-only: the DPI scale RenderOffscreenTest renders at (default 1.0 = 100%).
    void SetTestDpiScale(float scale) { test_dpi_scale_ = scale; }

    // Message loop pump when shown modally
    void RunModalLoop();

    // `ombra-ui.exe --drive` (driver.cpp): this host with no visible window. Frames render into an
    // offscreen width x height texture; a message-only window receives the async replies and the
    // status timer. `client` connected: state comes from that engine as in Show(); otherwise the
    // schema's defaults, as the snapshots use.
    bool StartHeadless(int width, int height, float dpi_scale, PipeClient* client);
    // One input message through the live window's own handler.
    void DispatchForDriver(UINT msg, WPARAM wp, LPARAM lp);
    // The last rendered frame, premultiplied BGRA, tightly packed.
    bool ReadFrame(std::vector<uint8_t>& bgra, int& width, int& height, bool second = false) {
        return window_.ReadFrame(bgra, width, height, second);
    }
    // A second display to the right of it, for arranging the panels. Before StartHeadless.
    void SetSecondDisplayForDriver(int width, int height, float scale) { window_.SetSecondDisplayForDriver(width, height, scale); }
    void RenderForDriver() { RenderFrame(); }
    void ForceRenderResultForTest(HRESULT hr) { window_.ForceFrameResultForTest(hr); }
    HRESULT FrameResultForTest() const { return window_.FrameResultForTest(); }
    bool MousePressedForTest() const { return window_.Pressed(); }
    void ForegroundElsewhereForTest() { window_.NoteForegroundElsewhere(); }  // what the foreground hook sees
    // Driver fixtures: applies a get_status reply as the poll would, and stops the poll so the
    // fixture stays.
    void ApplyStatusForTest(const ombra::JsonValue& status);
    const RecordingPillsControl& RecordingPillsForTest() const { return rec_pills_; }
    bool HeadlessOpen() const { return window_.Hwnd() != nullptr; }  // false once Esc/close hid it
    ActiveScreen ActiveScreenForDriver() const { return active_screen_; }
    SetupScreen* GetSetupScreen() { return setup_screen_.get(); }
    Rect HeaderButtonBounds(bool close) const;  // gear (Home) / back (Settings), or close
    Rect BellBounds() const { return bell_btn_.bounds; }  // empty off Home
    Rect HudBounds() const { return hud_btn_.bounds; }    // empty while it doesn't show
    Rect HudEditBounds() const { return hud_edit_btn_.bounds; }
    HudScreen*  GetHudScreen() { return hud_screen_.get(); }
    // Shows the screen that arranges the panels, from the engine's answers. False: they weren't usable.
    bool OpenHud(const ombra::JsonValue& panels, const ombra::JsonValue& config, const ombra::JsonValue* addons = nullptr,
                 const std::optional<std::pair<std::string, std::wstring>>& pick = std::nullopt);
    std::optional<bool> HudOnForTest() const { return hud_on_; }
    bool ModalOpen() const { return active_modal_ && active_modal_->visible; }
    void OnPaste(const std::wstring& text) override;  // into the field in use, if any
    bool PopupOpen() const { return active_popup_ && active_popup_->visible; }
    bool Covered() const override { return PopupOpen() || (active_modal_ && active_modal_->visible); }
    // A clip fills the view: no header is drawn, and none of it can be reached.
    bool ClipFullScreen() const;
    CursorKind CursorForTest() const { return window_.Pointer(); }
    float DpiScale() const { return dpi_scale_; }

    // ScreenHost implementation
    void RequestRepaint() override;
    HWND OwnerWindow() const override { return window_.Hwnd(); }
    void OpenExternalWindow(const std::function<bool()>& open, std::function<void()> on_return) override;
    void SwitchScreen(ActiveScreen screen) override;
    void OpenNotificationSettings() override;
    void OpenAddonSetting(const std::string& addon, const std::wstring& clip) override;
    void ArrangeAddon(const std::string& addon, const std::wstring& name) override;
    void LeaveHud() override;
    void RefreshStatusNow() override;
    void ShowModal(const std::wstring& title, const std::wstring& msg,
                   bool is_danger, std::function<void()> on_confirm,
                   std::function<void()> on_cancel = nullptr,
                   ModalButtons buttons = {}, const std::wstring& note = {}) override;
    void ShowSheet(std::unique_ptr<ModalDialog> sheet) override;
    void ShowDropdown(const Rect& anchor, const std::vector<std::wstring>& options,
                      int selected, std::function<void(int)> on_select,
                      std::function<void()> on_close = nullptr) override;
    void ShowMenu(const Rect& anchor, std::vector<MenuItem> items,
                  std::function<void(int row, int child)> on_select,
                  std::function<void()> on_close = nullptr, bool end_aligned = false) override;
    void ShowPopup(std::unique_ptr<Popup> popup, const Rect& anchor) override;
    void RequestWindowListAsync(std::function<void(std::vector<WindowEntry>)> on_result) override;
    void RequestMonitorListAsync(std::function<void(std::vector<MonitorEntry>)> on_result) override;
    void RequestMonitorThumbnailsAsync(
        std::vector<std::string> devices,
        std::function<void(std::string device, bool ok, UINT w, UINT h, std::vector<uint8_t> bgra)>
            on_result) override;
    void RequestWindowThumbnailsAsync(
        std::vector<uint64_t> hwnds,
        std::function<void(uint64_t hwnd, bool ok, UINT w, UINT h, std::vector<uint8_t> bgra)>
            on_result) override;
    void RequestProcessListAsync(std::function<void(std::vector<ProcessEntry>)> on_result) override;
    void RequestAudioSessionListAsync(
        std::function<void(std::vector<AudioSessionEntry>)> on_result) override;
    void RequestAudioDeviceListAsync(
        std::function<void(std::vector<AudioDeviceEntry>)> on_result) override;
    void RequestAsync(ombra::JsonValue req, DWORD timeout_ms,
                      std::function<void(std::optional<ombra::JsonValue>)> on_result) override;
    // What to send after a request on its way, once its answer can't reach this window any more.
    struct RequestTail {
        std::mutex                      mutex;
        std::condition_variable         changed;
        bool                            answered = false;
        bool                            finished = false;  // `then` answered too, if there was one
        std::optional<ombra::JsonValue> then;
    };
    void RequestAsync(ombra::JsonValue req, DWORD timeout_ms,
                      std::function<void(std::optional<ombra::JsonValue>)> on_result, std::shared_ptr<RequestTail> tail);
    void RequestPreviewAsync(
        const ombra::JsonValue& config,
        std::function<void(std::optional<ombra::JsonValue> preview_resp,
                            std::optional<ombra::JsonValue> status_resp)> on_result) override;
    void RequestFileIconsAsync(std::vector<std::wstring> paths, UINT px,
                               std::function<void(std::vector<FileIcon>)> on_result) override;
    void CloseOverlay() override;
    void RunAsync(std::function<void()> work) override;
    UiPost UiPoster() override;
    ID3D11Device* VideoDevice() override;
    void RefreshHiddenCursor();  // the pointer goes and comes back with the player's bar, without a mouse move
    void SetFrameTimer(bool on) override;
    void SetMeterTimer(bool on) override;
    void SetHotkeysSuspended(bool suspended) override;
    PipeClient& GetPipeClient() override;
    Theme& GetTheme() override { return theme_; }

    HomeScreen* GetHomeScreen() { return home_screen_.get(); }
    SettingsScreen* GetSettingsScreen() { return settings_screen_.get(); }
    ClipsScreen* GetClipsScreen() { return clips_screen_.get(); }

private:
    bool OnKey(const KeyEvent& e) override;
    bool OnText(wchar_t ch) override;
    void OnPointerMove(Point pt) override;
    void OnPointerDown(Point pt) override;
    void OnPointerUp(Point pt) override;
    void OnPointerCancel() override;
    void OnPointerLeave() override;
    void OnSecondaryDown(Point pt) override;
    void OnContextMenu(std::optional<Point> pt) override;
    void OnWheel(float notches) override;
    void OnFocusLost() override;
    void OnSystemThemeChanged() override;
    void OnStatusTimer() override;
    void OnMeterTimer() override;
    void OnFrameTick() override;
    void OnPaint() override { RenderFrame(); }
    void OnPanelCards() override;
    void OnEngineEvent(EngineEvent e) override;
    void OnUserLeft() override;
    void OnClose() override { CloseOverlay(); }
    bool RecordingShortcut() const override;
    bool WantsPointerLeave() const override;
    bool StaysOpen() const override;

    bool CreateHostWindow(const RECT& monitor_rect);
    void RenderFrame();
    void DrawFrame(Canvas& canvas);            // RenderFrame's, on the overlay's own window
    void DrawSide(Canvas& canvas, size_t i);   // and on another display's
    void CleanupWindowResources();
    void LoadFromEngine();
    void ApplyEngineState(const std::optional<ombra::JsonValue>& schema_resp,
                          const std::optional<ombra::JsonValue>& config_resp,
                          const std::optional<ombra::JsonValue>& status_resp);
    void ShowPendingAutotuneModal();
    bool         crash_ask_shown_ = false;
    ActiveScreen first_screen_ = ActiveScreen::Home;
    bool         config_known_ = false;  // the engine answered get_config

public:
    // A crash from before setup was finished waits for the user's answer (crash.h UnansweredCrash):
    // asked once per open, over Home, unless another modal is up. --drive calls it after a fixture.
    void ShowCrashAsk();

private:
    void ActivateScreen(ActiveScreen screen);  // what any switch does, without the setup's fetch

public:
    struct EngineFetch;

private:
    using EngineReplies = std::vector<std::optional<ombra::JsonValue>>;
    // Asks the engine for `types` in order on a worker thread, one reply slot each. Answered within
    // the grace: `on_done` has run when this returns true. Otherwise false, and `on_done` runs on the
    // UI thread when the answers come, unless the window has closed.
    bool FetchWithGrace(std::vector<const char*> types, std::function<void(EngineReplies)> on_done);
    void AttachUnattachedFetch();
    std::shared_ptr<EngineFetch> unattached_fetch_;
    uint64_t                     switch_generation_ = 0;

    // Checks active_modal_->last_result after an OnMouseDown/OnKeyDown call that may have set it
    // and, if so, destroys the modal and invokes the corresponding callback -- never from inside
    // the modal's own OnMouseDown/OnKeyDown (see ModalDialog::Result's comment in widget.h for why).
    void ProcessModalResult();

    // Panel geometry. Both screens are floating-element layouts (a shared floating header plus
    // screen-specific boxes: Home's 3 tiles; Settings' rail + content card). With ui.panel_attach
    // on and an edge position, a backing panel is drawn around the content and fused into the screen
    // edge (ui/attached_panel.h); ui.screen_frame optionally rounds the screen's corners.
    struct Placement {
        Rect content{};              // what the active screen lays itself out in
        bool attached = false;
        AttachedPanelGeometry panel{};      // valid only when `attached`
    };
    float ContentWidth(float view_w) const;
    bool IsPanelAttached() const;           // attach requested AND position is an edge (Center floats)
    // Places a w x h content row per ui.panel_position / ui.panel_attach / the frame border. When
    // attached, the caller passes the width/height already reduced by the panel padding.
    Placement ComputePlacement(float w, float h, float view_w, float view_h) const;
    Color SurfaceFill() const;
    float PanelPadding() const;             // an attached panel's padding around the content, 0 floating
    float MaxContentHeight(float view_h) const;  // the tallest content ComputePlacement fits
    void DrawScreenFrame(Canvas& canvas, float view_w, float view_h);
    void DrawBrandLogo(Canvas& canvas, float cx, float cy, float size);
    // The mark, rendered once per ring colour (Theme::PickedRgb).
    std::shared_ptr<Image> logo_;
    uint32_t logo_rgb_ = 0;
    void DrawFloatingHeader(Canvas& canvas, float view_w, float view_h);

    // engine.autotune result surfacing (Show()'s get_status poll) -- built as data first, shown as
    // a real ShowModal() only once the overlay's own D3D11/D2D1 resources exist (ShowModal's
    // RequestRepaint needs them), hence the two-step build-then-show instead of calling ShowModal
    // directly from inside the status-fetch block.
    struct PendingModal {
        std::wstring title;
        std::wstring message;
        std::function<void()> on_confirm;
        std::function<void()> on_cancel;
        ModalButtons buttons;
    };
    std::optional<PendingModal> BuildAutotuneModal(const std::string& state,
                                                    const ombra::JsonValue* result);
    std::optional<PendingModal> pending_autotune_modal_;

    // RequestWindowListAsync's worker thread posts its result to the UI thread (WindowPoster), never
    // touching this object or drawing from its own. `window_list_generation_` is
    // bumped on every RequestWindowListAsync call; a result whose generation doesn't match the
    // latest is a superseded request (popup closed and reopened before the first reply landed) and
    // is dropped silently rather than invoking a stale `on_result`. The worker thread is detached,
    // not joined -- it touches no OverlayHost state, only what it posts does -- and redone from
    // scratch per call rather than kept alive with an idle timeout: not a hot path worth
    // designing around yet.
    std::thread            window_list_worker_;
    std::atomic<uint64_t>  window_list_generation_{0};

    // RequestMonitorListAsync: same worker shape as window_list_worker_ above, but no generation.
    // Home and Settings both ask, and each guards its own reply; dropping the older one left
    // Settings' Displays card "Loading displays…" for good.
    std::thread            monitor_list_worker_;

    // RequestMonitorThumbnailsAsync: one worker per call, processing every requested device in
    // sequence over a single PipeClient connection (screens.h's comment on why: no concurrent WGC
    // sessions). No shared generation counter -- a result is keyed by its own `device` string, and
    // WindowPoster drops what is posted after the overlay closes.
    std::thread            monitor_thumb_worker_;
    // The shared body of both thumbnail requests: `keys` in sequence, `make_request` turns one key
    // into its pipe request, results post back keyed by that same string.
    void StartThumbnailWorker(std::vector<std::string> keys,
                              std::function<ombra::JsonValue(const std::string&)> make_request,
                              std::function<void(std::string, bool, UINT, UINT, std::vector<uint8_t>)> on_result);

    // Settings' Audio tab: RequestProcessListAsync/RequestAudioSessionListAsync, same detached-worker/
    // generation-check shape as monitor_list_worker_/monitor_list_generation_ above. Separate
    // workers/generations since a process-list fetch (BuildAudioSourceRows' prefetch, or either
    // on-click picker) and an audio-session fetch can be in flight independently.
    std::thread            process_list_worker_;
    std::atomic<uint64_t>  process_list_generation_{0};
    std::thread            audio_session_list_worker_;
    std::atomic<uint64_t>  audio_session_list_generation_{0};
    // Desktop track's device picker (RequestAudioDeviceListAsync) -- same shape, own worker/
    // generation since it can be in flight independently of the process/session-list fetches.
    std::thread            audio_device_list_worker_;
    std::atomic<uint64_t>  audio_device_list_generation_{0};

    // SetHotkeysSuspended: one long-lived worker, so suspend/resume reach the engine in the order
    // they were asked for (a thread per request could deliver a quick Esc's resume before the
    // suspend), and it renews the engine's lease every few seconds while recording.
    void HotkeySuspendLoop();
    // Vsync ticks (frame_clock.h). Two callers want them: Clips playback (SetFrameTimer) and a timer
    // still waiting at the end of RenderFrame (motion::TakeRunning). The clock runs while either
    // does; neither turns off the other's.
    FrameDemand             frame_demand_;
    void                    UpdateFrameClock();
    std::thread             hotkey_suspend_worker_;
    std::mutex              hotkey_suspend_mutex_;
    std::condition_variable hotkey_suspend_cv_;
    bool                    hotkey_suspend_wanted_ = false;
    bool                    hotkey_suspend_stop_   = false;

    // RequestSetConfigAsync/RequestPreviewAsync deliberately
    // have no member thread/generation counter, unlike every worker above: those are "give me
    // current state" queries where dropping a superseded reply is correct (a fresher one is already
    // in flight), but every set_config/preview_config reply here corresponds to a distinct request
    // SettingsScreen must apply, not just the most recent one -- so nothing here needs cancelling,
    // and the worker thread is detached inline with no member to hold or race against. The one real
    // ordering hazard this leaves (two writes to the same config key resolving out of order) is
    // guarded on the caller's side, screens.h's set_config_seq_by_key_.

    OverlayWindow window_;
    bool space_used_ = false;  // the Space that is down pressed a control: its characters type nothing
    bool graphics_ready_ = false;
    float dpi_scale_ = 1.0f;
    float test_dpi_scale_ = 1.0f;

    PipeClient* client_ = nullptr;
    PipeClient  fallback_client_;

    Theme theme_;
    ActiveScreen active_screen_ = ActiveScreen::Home;
    std::unique_ptr<HomeScreen>     home_screen_;
    std::unique_ptr<SettingsScreen> settings_screen_;
    std::unique_ptr<ClipsScreen>    clips_screen_;
    std::unique_ptr<SetupScreen>    setup_screen_;
    std::unique_ptr<HudScreen>      hud_screen_;
    std::unique_ptr<ModalDialog>    active_modal_;
    std::unique_ptr<Popup> active_popup_;  // a menu or the colour editor, above everything but a modal
    void ReapClosedPopup();
    // ShowDropdown and ShowMenu: places `menu` at `anchor` and makes it active_popup_; a pick
    // (row, child or -1) or a dismissal (-1, -1) destroys it, then runs `on_pick` and `on_close`.
    void OpenMenu(std::unique_ptr<MenuPopup> menu, const Rect& anchor,
                  std::function<void(int row, int child)> on_pick, std::function<void()> on_close);
    // `pt` in window pixels, or keyboard (Shift+F10, the menu key) for no point.
    // True when a menu opened.
    bool OpenContextMenu(std::optional<Point> pt);

    void UpdateCursor(Point pt);  // the pointer's shape for that spot, after each mouse move

    IconButtonControl& NavButton();  // gear on Home, back everywhere else

    // Tab goes round the screen's stops, then the header's buttons. The setup has neither: its only
    // stop would be the X, and Enter there throws away what was picked.
    std::vector<Control*> HeaderStops();
    bool MoveKeyFocus(bool back);
    void FocusHeader(Control* to);
    void ClearHeaderFocus();
    void ClearScreenFocus();
    void FocusAfterSwitch(ActiveScreen from);  // a key opened this screen: where its ring starts
    bool HeaderMouseDown(Point pt);
    // The focused button's place in HeaderStops: Tab goes on from it when that button is gone (a
    // pill whose recording ended).
    std::optional<size_t> header_place_;
    bool in_key_down_ = false;
    IconButtonControl gear_btn_;
    IconButtonControl back_btn_;
    IconButtonControl close_btn_;
    // The Notifications panel (notifications_panel.h): the bell, on Home, before the gear. Its badge
    // counts Now's items in the worst one's tone. Earlier is read from the notices file off the UI
    // thread when the panel opens, and again while it stays open when the file changes.
    IconButtonControl bell_btn_;
    // All add-on panels on or off (`ui.panels`): the eye in its own box left of the header pill, on
    // Home, while an add-on has panels. A click shows at once and is sent; statuses asked for before
    // the engine answered it don't count.
    IconButtonControl hud_btn_;
    std::optional<bool> hud_on_;      // none: no add-on has panels, or no engine
    bool     hud_sending_ = false;
    bool     hud_sent_ = false;       // what the request on its way says
    bool     hud_wanted_ = false;     // the last click's, also while a failed status hides the eye
    std::shared_ptr<RequestTail> hud_tail_;  // of the request on its way
    uint64_t hud_settled_ms_ = 0;     // the engine's last answer to a click
    // Right of the eye, or alone without add-on panels: arranges them and the notifications.
    IconButtonControl hud_edit_btn_;
    bool              hud_editable_ = false;  // the engine answers
    // Left for the notification settings: what Back opens the HUD editor with.
    std::optional<HudScreen::Edits> hud_left_;
    std::wstring clip_left_;  // left for an add-on's setting: the clip Back opens again
    std::optional<ombra::LeftClip> clip_resume_;  // for the next SwitchScreen(Clips): where clip_left_ goes on
    // The add-on whose page the HUD editor was opened from, to go back to; and one it is being opened for.
    std::string hud_from_;
    std::optional<std::pair<std::string, std::wstring>> hud_pick_;  // id, name
    // While it lives the engine keeps the live panels hidden: this process draws them itself.
    class PanelsHold;
    void HoldPanels();
    std::unique_ptr<PanelsHold> panels_hold_;
    HudDisplays ArrangedDisplays() const;
    bool HudShown() const { return active_screen_ == ActiveScreen::Home && hud_on_.has_value(); }
    bool HudEditShown() const { return active_screen_ == ActiveScreen::Home && hud_editable_; }
    void HideHud();       // no engine to ask
    void BackFromSettings();
    void CloseFromHeader();
    void UpdateHud(const ombra::JsonValue& status, uint64_t sent_ms);
    void SetHudOn(std::optional<bool> on);
    void SendHudOn();
    void DrawBellBadge(Canvas& canvas);
    const std::vector<NowItem>& NowItems() const { return now_items_; }
    std::vector<NowItem> now_items_;  // the last status's conditions; none while the engine is away
    void OpenNotifications();
    NotificationsPanel* OpenNotificationsPanel() const;  // the active popup, when it is the panel
    void LoadNotices();         // reads the file on a worker, then fills the open panel
    void RefreshNoticesIfChanged();
    uint64_t NoticesStamp() const;  // the file's write time and size, 0 when there is none
    uint64_t notices_stamp_ = 0;
    uint64_t notices_load_generation_ = 0;

    // The engine's state while the overlay is open: get_status when an event says something
    // changed (events_), Home and the header pills from its reply. Apps' recordings show as pills
    // on every screen; recording times count on locally between replies.
    void OnStatusTick();
    void ApplyStatus(const ombra::JsonValue& status, uint64_t sent_ms);
    void RefreshPillTimes();
    void ConfirmStopAppRecording(const RecordingPillsControl::Entry& e);
    EngineEvents events_;
    RecordingPillsControl rec_pills_;
    std::vector<std::pair<uint64_t, LiveElapsed>> pill_elapsed_;  // by recording id
    bool status_in_flight_ = false;
    bool status_again_ = false;      // asked while one was in flight: ask once more after it
    bool status_frozen_ = false;     // ApplyStatusForTest
    uint64_t status_generation_ = 0; // Hide bumps it: a reply from before belongs to no one
    uint64_t status_asked_ms_ = 0;   // the last get_status sent, for the slow resync while recording

    bool     in_frame_ = false, draw_again_ = false;  // RenderFrame's, asked for again while it draws
    // What the overlay's own boxes cover, as last drawn; elsewhere a click may be a panel's under it.
    std::vector<Rect> boxes_;
    bool                     OverPanels(Point pt) const;
    POINT                    OnDesktop(Point pt) const;
    PanelButtonPointer       panel_pointer_;
    std::vector<PanelCard>   bright_;  // panels to press, as last drawn: the scrim leaves them out
    std::vector<PanelCard>   CardsToPress() const;
    std::vector<RECT>        header_told_;  // to the panels (SetHeaderParts)
    void                     TellHeader();
    void                     DrawScrim(Canvas& canvas, float view_w, float view_h);
    uint64_t home_refresh_generation_ = 0;
};

// `width`/`height` and the chrome overrides exist for the sizing/position/edge-style snapshots
// (main.cpp's --selftest). `position` defaults to Center, matching ui.panel_position's real config
// default (config.h); callers that don't pass `position` see the same placement a real,
// freshly-installed overlay would.
// `before_render`, if set, runs after SetTestScreen but before the offscreen render -- lets a
// caller reach into the freshly-constructed host (e.g. GetSettingsScreen()) to set up state a
// snapshot needs (a staged Save/Discard bar edit) that no combination of the parameters above can
// express.
// `--snapshots` creates its D3D11 devices on WARP instead of the hardware adapter, so it never
// touches the GPU while a game may be running. Set once, before any InitGraphics.
void SetSoftwareRendering(bool on);
bool SoftwareRendering();

// What the overlay knew when another app took the foreground. Times are GetTickCount values.
struct ForegroundChange {
    DWORD event_ms = 0;          // when the change happened
    DWORD shown_ms = 0;          // when the overlay was shown
    bool switch_key_held = false;  // Alt or Win is down, and the overlay got that key's press
    bool has_switch_key = false;
    DWORD switch_key_ms = 0;     // the overlay's last Alt/Win press or release (if has_switch_key)
    bool has_own_input = false;
    DWORD own_input_ms = 0;      // the newest key or mouse message the overlay handled
    DWORD system_input_ms = 0;   // GetLastInputInfo: the newest input anywhere
};
// True when the user moved the foreground (Alt+Tab, Win, Ctrl+Shift+Esc, a click on another monitor
// or the taskbar), false when an app took it on its own (a launcher starting, a client raising itself).
bool UserMovedForeground(const ForegroundChange& c);

int RunOverlayTest(const std::wstring& out_png_path, ActiveScreen screen = ActiveScreen::Home,
                   int settings_rail_index = 0, int width = 1920, int height = 1080,
                   PanelPosition position = PanelPosition::Center,
                   PanelAttach attach = PanelAttach::Floating,
                   int settings_sub_tab_index = 0,
                   std::function<void(OverlayHost&)> before_render = nullptr);

}  // namespace ombra_ui
