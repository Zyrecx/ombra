#pragma once

#include "ombra-ui/engine_events.h"
#include "ombra-ui/frame_clock.h"
#include "ombra-ui/ui/canvas.h"
#include "ombra-ui/ui/keys.h"
#include "ombra-ui/ui/widget.h"
#include "ombra/display_id.h"

#include <windows.h>
#include <d3d11.h>
#include <dxgi1_3.h>
#include <d2d1_1.h>
#include <d2d1_1helper.h>
#include <dcomp.h>
#include <wrl/client.h>

#include <functional>
#include <memory>
#include <optional>
#include <string>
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

    // Picks the display to open on. Remembers the window in front now, which HandBack returns to.
    void PickMonitor();
    // The graphics device, on the GPU that drives the picked display, if any. Before the rest.
    bool InitGraphics();
    bool Create();  // over the picked display, not shown yet; false: Close it
    // Message-only: never shown, can't take focus or the foreground (--drive, the tests). Its frames go to a
    // width x height texture, which ReadFrame reads, also after Close. Again: only a new texture.
    bool CreateHeadless(int width, int height);
    bool MakeOffscreen(int width, int height);  // that texture alone, without a window
    enum class Foreground { NotTaken, Taken, TakenBack };  // TakenBack: from what a minimizing game left it to
    Foreground ShowAndTake();
    // Before Close, while this window still holds the foreground. Does nothing once the user has left.
    void HandBack();
    void Close();
    bool Visible() const { return hwnd_ && IsWindowVisible(hwnd_); }
    void Run();  // handles messages until the window is closed, also from inside one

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
    std::optional<Point> PointerAnywhere() const;  // also over another window or display; as it opened, not for headless
    void SetPointer(CursorKind kind);
    CursorKind Pointer() const { return pointer_; }
    void SetMeterTicks(bool on);  // ends with the window
    void SetFrameTicks(bool on);  // each vsync (frame_clock.h); ends with the window
    static double FrameLeadMs();  // from drawing a frame to it being seen, past what the compositor moves by itself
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

    HMONITOR monitor_ = nullptr;  // PickMonitor's; null when headless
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

}  // namespace ombra_ui
