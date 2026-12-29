// What the popups outside the overlay share (the toast, the add-ons' panels): the graphics devices,
// a click-through window that never takes the focus, and the composition surface drawn into it.
#pragma once

#include <windows.h>
#include <d2d1_1.h>
#include <d3d11.h>
#include <dcomp.h>
#include <dxgi1_3.h>
#include <wrl/client.h>

#include <string>

namespace ombra {
struct ConfigLoadResult;
}

namespace ombra_ui {

struct Theme;
enum class ToastSpot;

struct PopupGraphics {
    Microsoft::WRL::ComPtr<ID3D11Device>        d3d;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> d3d_context;
    Microsoft::WRL::ComPtr<IDXGIDevice>         dxgi;
    Microsoft::WRL::ComPtr<IDXGIFactory2>       dxgi_factory;
    Microsoft::WRL::ComPtr<ID2D1Factory1>       d2d_factory;
    Microsoft::WRL::ComPtr<ID2D1Device>         d2d;
    Microsoft::WRL::ComPtr<ID2D1DeviceContext>  dc;
    Microsoft::WRL::ComPtr<IDCompositionDevice> dcomp;
    std::wstring                                adapter_name;

    // On the GPU that drives `mon` (null: the default one), else on WARP; `warp` asks for WARP.
    bool Init(bool warp, HMONITOR mon);
};

// One window's content: a premultiplied swapchain on a composition visual.
struct PopupSurface {
    Microsoft::WRL::ComPtr<IDXGISwapChain1>          swapchain;
    Microsoft::WRL::ComPtr<ID2D1Bitmap1>             bitmap;  // the swapchain's buffer, a Direct2D target
    Microsoft::WRL::ComPtr<IDCompositionTarget>      target;
    Microsoft::WRL::ComPtr<IDCompositionVisual>      visual;
    Microsoft::WRL::ComPtr<IDCompositionEffectGroup> effect;

    // Leaves `bitmap` as `g.dc`'s target. The visual tree is not committed: the caller does that,
    // with its first animation if it has one, so no frame shows before.
    bool Create(const PopupGraphics& g, HWND hwnd, int width, int height);
    // Another size, its content gone. `g.dc` must not be drawing. Leaves `bitmap` as its target.
    bool Resize(const PopupGraphics& g, int width, int height);
    void Reset();

private:
    bool TakeBuffer(const PopupGraphics& g);
};

// The slide in from the spot's edge, or back out, committed with whatever else is pending on
// `g.dcomp`. An attached popup comes out of the edge whole, solid; a floating one travels a little
// and fades. DWM runs it: no frame is drawn here meanwhile.
bool SlidePopup(const PopupGraphics& g, const PopupSurface& surface, ToastSpot spot, bool attached, bool enter, float scale);
inline constexpr double kPopupEnterSec = 0.24;
inline constexpr double kPopupLeaveSec = 0.18;

// `from` to `to` over `sec`, `t` seconds in: the cubic these slides run on.
float CurveAt(float from, float to, double sec, bool ease_out, double t);

// A popup that makes way for another and comes back: an attached one out through its edge, a floating
// one by fading. Its window stays where it is.
class PopupAway {
public:
    bool Gone() const { return to_ > 0; }  // or on its way out
    // Turned round midway, it goes on from where it is. `now`: seconds on any steady clock.
    bool Go(const PopupGraphics& g, const PopupSurface& surface, ToastSpot spot, bool attached, bool away, double now);
    // At once: for a surface that is new or has another size, or without ui.toast_animate.
    bool Put(const PopupGraphics& g, const PopupSurface& surface, ToastSpot spot, bool attached, bool away);
    float At(double now) const;  // 0: in its place, 1: gone

private:
    float  from_ = 0, to_ = 0;
    double start_ = 0;
};

// A popup's content on its way to another place, inside a window that holds both. Points are the desktop's.
class PopupSlide {
public:
    // `origin`: the window's. Turned round midway, it goes on from where it is. `now` as PopupAway's.
    bool  Go(const PopupGraphics& g, const PopupSurface& surface, POINT origin, POINT from, POINT to, double now);
    bool  Put(const PopupGraphics& g, const PopupSurface& surface, POINT origin, POINT at);
    // For content that something else puts in its window: only what the others here say.
    void  Set(POINT at) { from_ = to_ = at; }
    POINT At(double now) const;
    POINT From() const { return from_; }
    POINT To() const { return to_; }
    double Start() const { return start_; }
    bool  Moving(double now) const { return (from_.x != to_.x || from_.y != to_.y) && now < start_ + kPopupEnterSec; }

private:
    POINT  from_{}, to_{};
    double start_ = 0;
};

// A hidden topmost popup of the class `cls` (registered on first use), in physical pixels. Clicks go
// through it to the game. `param` reaches `proc` with WM_NCCREATE. Without `in_captures`, screen
// capture never sees it. Null on failure, logged.
HWND CreatePopupWindow(const wchar_t* cls, const wchar_t* title, WNDPROC proc, const RECT& at, bool in_captures, void* param);

// The user's theme, accent and corners, as the overlay has them.
void ApplyPopupTheme(Theme& theme, const ombra::ConfigLoadResult& loaded);

// Does `w` cover all of `monitor`, taskbar included: a fullscreen or borderless game, not the desktop.
bool CoversMonitor(HWND w, const RECT& monitor);

}  // namespace ombra_ui
