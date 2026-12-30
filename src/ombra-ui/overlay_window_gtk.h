// The overlay's window on Linux: a layer-shell surface over one display, which the compositor picks.
// Everything here is for the UI thread, but for what a WindowPoster runs.
#pragma once

#include "ombra-ui/ui/canvas_gsk.h"
#include "ombra-ui/ui/widget.h"
#include "ombra-ui/window_events.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace ombra_ui {

// Runs functions on the UI thread, from any thread. Holds only a count, never the window or its owner, so a
// worker may outlive both: once the window is gone, or without one, what it posts is dropped. So a posted
// function may use the owner (it only runs while the window lives), the worker itself may not.
class WindowPoster {
public:
    WindowPoster() = default;
    bool Open() const { return life_ && *life_ == born_; }
    void operator()(std::function<void()> fn) const;

private:
    friend class OverlayWindow;
    using Life = std::shared_ptr<const std::atomic<int>>;
    WindowPoster(Life life, int born) : life_(std::move(life)), born_(born) {}
    Life life_;
    int  born_ = 0;
};

// Lasts as long as its owner; the window in it only from Create to Close.
class OverlayWindow {
public:
    // Exclusive: every key comes here, whatever is clicked. OnDemand: the user can go to another program and back.
    enum class Keyboard { Exclusive, OnDemand };

    explicit OverlayWindow(WindowEvents& owner) : owner_(owner) {}
    ~OverlayWindow();
    OverlayWindow(const OverlayWindow&) = delete;
    OverlayWindow& operator=(const OverlayWindow&) = delete;

    bool Create();  // not shown yet; false: no desktop, or one without layer-shell
    // Never shown, needs no desktop (--drive, the tests). ReadFrame also works after Close. Again: only a new size.
    bool CreateHeadless(int width, int height, float scale = 1);
    void Show(Keyboard keyboard = Keyboard::Exclusive);  // once per Create; its size comes later, as OnResized
    void Close();
    bool Open() const { return window_ || headless_; }
    bool Visible() const { return window_ && gtk_widget_get_visible(GTK_WIDGET(window_)); }
    bool Headless() const { return headless_; }
    GtkWindow* Window() const { return window_; }  // for PickFolder (desktop.h)
    void Run();  // handles events until the window is closed, also from inside one

    int   Width() const { return width_; }  // physical pixels; 0 until the first OnResized
    int   Height() const { return height_; }
    float Scale() const { return scale_; }  // of the display it is on

    // One frame, built inside the call and shown at the display's next one. `draw` returns true to be called again
    // first, on an empty canvas. False without a window, or before it has a size.
    bool Frame(const std::function<bool(Canvas&)>& draw);
    // The last frame, premultiplied BGRA, tightly packed; drawn by the CPU, whatever draws the window.
    bool ReadFrame(std::vector<uint8_t>& bgra, int& width, int& height) const;

    WindowPoster Poster() const { return Open() ? WindowPoster(life_, *life_) : WindowPoster(); }
    std::function<void(EngineEvent)> EventPoster();  // for EngineEvents: comes back as OnEngineEvent

    bool Pressed() const { return pressed_; }  // the left button went down here and hasn't come up
    std::optional<Point> PointerOver() const { return pointer_at_; }  // where the pointer is, if over this window
    void SetPointer(CursorKind kind);
    CursorKind Pointer() const { return pointer_; }
    void SetMeterTicks(bool on);  // ends with the window
    void SetFrameTicks(bool on);  // each frame of the display; ends with the window; never when headless

    GskRenderNode* NodeForTest() const { return node_; }
    GskRenderer*   RendererForTest() const { return gtk_native_get_renderer(GTK_NATIVE(window_)); }

private:
    struct Glue;  // GTK's callbacks
    void Created();
    void Measure();
    void SyncText();
    bool InputMethodTakes(GdkEvent* key);
    void AskClipboard();
    void KeyboardLeft();

    WindowEvents&  owner_;
    GtkWindow*     window_ = nullptr;
    GtkWidget*     view_ = nullptr;
    GtkIMContext*  im_ = nullptr;
    GskRenderNode* node_ = nullptr;  // the last frame; a headless one stays after Close
    int            width_ = 0, height_ = 0;
    float          scale_ = 1;
    guint          status_timer_ = 0, meter_timer_ = 0, frame_tick_ = 0;
    bool           headless_ = false;
    bool           shown_ = false;           // Show was called; stays while a folder dialog hides the window
    bool           text_ = false;            // the input method is on
    bool           pressed_ = false;
    bool           secondary_down_ = false;  // its release opens the menu
    bool           tell_leave_ = false;
    GdkEventSequence* finger_ = nullptr;     // the one that presses, to tell it from others
    std::optional<Point> pointer_at_;
    CursorKind     pointer_ = CursorKind::Arrow;
    std::map<guint, unsigned> held_;  // keys that are down, by keycode, with the kMod* each is
    // Counts up at each Close, so what was posted or asked before it is dropped.
    const std::shared_ptr<std::atomic<int>> life_ = std::make_shared<std::atomic<int>>(0);
};

}  // namespace ombra_ui
