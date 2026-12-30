// PopupGraphics::Init is a near-duplicate of OverlayWindow::InitGraphics (overlay_window.cpp): the same
// device sequence and WARP fallback. A fix to one (a device-loss path, say) likely belongs in both.
#include "ombra-ui/popup_window.h"

#include "ombra-ui/monitor_adapter.h"
#include "ombra-ui/ui/containers.h"
#include "ombra-ui/ui/theme.h"
#include "ombra/config.h"
#include "ombra/log.h"
#include "ombra/resource.h"

#include <d2d1_1helper.h>

#include <cmath>

namespace ombra_ui {

using Microsoft::WRL::ComPtr;

bool PopupGraphics::Init(bool warp, HMONITOR mon) {
    if (d3d) return true;

    UINT d3d_flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
#if defined(_DEBUG)
    d3d_flags |= D3D11_CREATE_DEVICE_DEBUG;
#endif

    D3D_FEATURE_LEVEL feature_levels[] = {
        D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0,
        D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0
    };
    D3D_FEATURE_LEVEL created_level;

    ComPtr<IDXGIAdapter1> monitor_adapter = warp ? nullptr : AdapterForMonitor(mon);
    HRESULT hr = E_FAIL;
    if (monitor_adapter) {
        hr = D3D11CreateDevice(monitor_adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, d3d_flags,
                               feature_levels, ARRAYSIZE(feature_levels), D3D11_SDK_VERSION,
                               &d3d, &created_level, &d3d_context);
    }
    if (FAILED(hr)) {
        hr = D3D11CreateDevice(
            nullptr, warp ? D3D_DRIVER_TYPE_WARP : D3D_DRIVER_TYPE_HARDWARE, nullptr, d3d_flags,
            feature_levels, ARRAYSIZE(feature_levels), D3D11_SDK_VERSION,
            &d3d, &created_level, &d3d_context);
    }
    if (FAILED(hr)) {
        hr = D3D11CreateDevice(
            nullptr, D3D_DRIVER_TYPE_WARP, nullptr, d3d_flags,
            feature_levels, ARRAYSIZE(feature_levels), D3D11_SDK_VERSION,
            &d3d, &created_level, &d3d_context);
        if (FAILED(hr)) {
            ombra::Log::Warn("popup: D3D11CreateDevice failed (0x%08X)", hr);
            return false;
        }
    }

    hr = d3d.As(&dxgi);
    if (FAILED(hr)) return false;

    ComPtr<IDXGIAdapter> adapter;
    hr = dxgi->GetAdapter(&adapter);
    if (FAILED(hr)) return false;

    DXGI_ADAPTER_DESC adapter_desc{};
    if (SUCCEEDED(adapter->GetDesc(&adapter_desc))) adapter_name = adapter_desc.Description;

    hr = adapter->GetParent(IID_PPV_ARGS(&dxgi_factory));
    if (FAILED(hr)) return false;

    D2D1_FACTORY_OPTIONS d2d_opts{};
#if defined(_DEBUG)
    d2d_opts.debugLevel = D2D1_DEBUG_LEVEL_INFORMATION;
#endif
    hr = D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory1), &d2d_opts,
                           reinterpret_cast<void**>(d2d_factory.GetAddressOf()));
    if (FAILED(hr)) {
        ombra::Log::Warn("popup: D2D1CreateFactory failed (0x%08X)", hr);
        return false;
    }

    hr = d2d_factory->CreateDevice(dxgi.Get(), &d2d);
    if (FAILED(hr)) return false;

    hr = d2d->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &dc);
    if (FAILED(hr)) return false;

    hr = DCompositionCreateDevice(dxgi.Get(), __uuidof(IDCompositionDevice),
                                  reinterpret_cast<void**>(dcomp.GetAddressOf()));
    if (FAILED(hr)) return false;

    return true;
}

bool PopupSurface::Create(const PopupGraphics& g, HWND hwnd, int width, int height) {
    if (!g.dxgi_factory || !g.dcomp || !hwnd) return false;

    DXGI_SWAP_CHAIN_DESC1 scd{};
    scd.Width = width;
    scd.Height = height;
    scd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    scd.SampleDesc.Count = 1;
    scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    scd.BufferCount = 2;
    scd.Scaling = DXGI_SCALING_STRETCH;
    scd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
    scd.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;

    HRESULT hr = g.dxgi_factory->CreateSwapChainForComposition(g.d3d.Get(), &scd, nullptr, &swapchain);
    if (FAILED(hr)) return false;

    hr = g.dcomp->CreateTargetForHwnd(hwnd, TRUE, &target);
    if (FAILED(hr)) return false;

    hr = g.dcomp->CreateVisual(&visual);
    if (FAILED(hr)) return false;

    hr = visual->SetContent(swapchain.Get());
    if (FAILED(hr)) return false;

    hr = g.dcomp->CreateEffectGroup(&effect);
    if (FAILED(hr)) return false;
    hr = visual->SetEffect(effect.Get());
    if (FAILED(hr)) return false;

    hr = target->SetRoot(visual.Get());
    if (FAILED(hr)) return false;

    return TakeBuffer(g);
}

bool PopupSurface::Resize(const PopupGraphics& g, int width, int height) {
    g.dc->SetTarget(nullptr);
    bitmap.Reset();
    return SUCCEEDED(swapchain->ResizeBuffers(0, width, height, DXGI_FORMAT_UNKNOWN, 0)) && TakeBuffer(g);
}

bool PopupSurface::TakeBuffer(const PopupGraphics& g) {
    ComPtr<IDXGISurface> surface;
    HRESULT hr = swapchain->GetBuffer(0, IID_PPV_ARGS(&surface));
    if (FAILED(hr)) return false;

    D2D1_BITMAP_PROPERTIES1 bp = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
        96.0f, 96.0f);

    hr = g.dc->CreateBitmapFromDxgiSurface(surface.Get(), &bp, &bitmap);
    if (FAILED(hr)) return false;

    g.dc->SetTarget(bitmap.Get());
    return true;
}

void PopupSurface::Reset() {
    bitmap.Reset();
    if (target) target->SetRoot(nullptr);
    effect.Reset();
    visual.Reset();
    target.Reset();
    swapchain.Reset();
}

namespace {

// Motion runs as DirectComposition animations: the card is rendered and presented once, and DWM
// evaluates offset/opacity curves at the panel's own refresh rate (144 Hz here) with no per-frame
// work in this process. The old WM_TIMER loop re-rendered at the 15.6 ms system-timer cadence off a
// GetTickCount64 clock, so frames landed every 2-3 vsyncs at uneven intervals -- visible judder.
// Short travel with cubic easing, the shape Captail's notification uses (WPF, 26/18 px, 230/180 ms).
constexpr double kEnterFadeSec   = 0.17;
constexpr float  kEnterTravelDip = 28.0f;
constexpr float  kLeaveTravelDip = 18.0f;

// One cubic segment from `from` to `to` over `sec`: ease-out 1-(1-s)^3 = 3s-3s^2+s^3, ease-in s^3.
ComPtr<IDCompositionAnimation> MakeCurve(IDCompositionDevice* dev, float from, float to,
                                         double sec, bool ease_out) {
    ComPtr<IDCompositionAnimation> anim;
    if (FAILED(dev->CreateAnimation(&anim))) return nullptr;
    const float d = to - from;
    const float t = static_cast<float>(sec);
    if (ease_out) anim->AddCubic(0.0, from, 3.0f * d / t, -3.0f * d / (t * t), d / (t * t * t));
    else          anim->AddCubic(0.0, from, 0.0f, 0.0f, d / (t * t * t));
    anim->End(sec, to);
    return anim;
}

}  // namespace

bool SlidePopup(const PopupGraphics& g, const PopupSurface& surface, ToastSpot spot, bool attached, bool enter, float scale) {
    if (!g.dcomp || !surface.visual || !surface.effect || !surface.bitmap) return false;
    const bool   vertical = attached || ToastSpotCenter(spot);
    const float  sign = vertical ? (ToastSpotTop(spot) ? -1.0f : 1.0f) : (ToastSpotRight(spot) ? 1.0f : -1.0f);
    const float  away = sign * (attached ? surface.bitmap->GetSize().height : (enter ? kEnterTravelDip : kLeaveTravelDip) * scale);
    const double sec  = enter ? kPopupEnterSec : kPopupLeaveSec;
    const ComPtr<IDCompositionAnimation> slide =
        MakeCurve(g.dcomp.Get(), enter ? away : 0.0f, enter ? 0.0f : away, sec, /*ease_out=*/enter);
    if (!slide || FAILED(vertical ? surface.visual->SetOffsetY(slide.Get()) : surface.visual->SetOffsetX(slide.Get())))
        return false;
    if (!attached) {
        const ComPtr<IDCompositionAnimation> fade = MakeCurve(g.dcomp.Get(), enter ? 0.0f : 1.0f, enter ? 1.0f : 0.0f,
                                                              enter ? kEnterFadeSec : kPopupLeaveSec, /*ease_out=*/enter);
        if (!fade || FAILED(surface.effect->SetOpacity(fade.Get()))) return false;
    }
    return SUCCEEDED(g.dcomp->Commit());
}

float CurveAt(float from, float to, double sec, bool ease_out, double t) {
    if (t >= sec) return to;
    const double s = t <= 0 ? 0 : t / sec, left = 1 - s;
    return from + (to - from) * static_cast<float>(ease_out ? 1 - left * left * left : s * s * s);
}

namespace {
double AwaySec(float to) { return to > 0 ? kPopupLeaveSec : kPopupEnterSec; }
// From its place to where nothing of an attached popup is left in its window.
float AwayOffset(const PopupSurface& s, ToastSpot spot) {
    return (ToastSpotTop(spot) ? -1.0f : 1.0f) * static_cast<float>(s.bitmap->GetPixelSize().height);
}
}  // namespace

float PopupAway::At(double now) const { return CurveAt(from_, to_, AwaySec(to_), /*ease_out=*/to_ <= 0, now - start_); }

bool PopupAway::Go(const PopupGraphics& g, const PopupSurface& surface, ToastSpot spot, bool attached, bool away, double now) {
    if (!g.dcomp || !surface.visual || !surface.effect || !surface.bitmap) return false;
    from_  = At(now);
    to_    = away ? 1.0f : 0.0f;
    start_ = now;
    const float offset = AwayOffset(surface, spot);
    const ComPtr<IDCompositionAnimation> move =
        attached ? MakeCurve(g.dcomp.Get(), from_ * offset, to_ * offset, AwaySec(to_), /*ease_out=*/!away)
                 : MakeCurve(g.dcomp.Get(), 1 - from_, 1 - to_, AwaySec(to_), /*ease_out=*/!away);
    return move && SUCCEEDED(attached ? surface.visual->SetOffsetY(move.Get()) : surface.effect->SetOpacity(move.Get())) &&
           SUCCEEDED(g.dcomp->Commit());
}

bool PopupAway::Put(const PopupGraphics& g, const PopupSurface& surface, ToastSpot spot, bool attached, bool away) {
    if (!g.dcomp || !surface.visual || !surface.effect || !surface.bitmap) return false;
    from_ = to_ = away ? 1.0f : 0.0f;
    return SUCCEEDED(attached ? surface.visual->SetOffsetY(to_ * AwayOffset(surface, spot)) : surface.effect->SetOpacity(1 - to_)) &&
           SUCCEEDED(g.dcomp->Commit());
}

bool PopupSlide::Go(const PopupGraphics& g, const PopupSurface& surface, POINT origin, POINT from, POINT to, double now) {
    if (!g.dcomp || !surface.visual) return false;
    from_  = from;
    to_    = to;
    start_ = now;
    const auto curve = [&](LONG a, LONG b, LONG zero) {
        return MakeCurve(g.dcomp.Get(), static_cast<float>(a - zero), static_cast<float>(b - zero), kPopupEnterSec, /*ease_out=*/true);
    };
    const ComPtr<IDCompositionAnimation> x = curve(from.x, to.x, origin.x), y = curve(from.y, to.y, origin.y);
    return x && y && SUCCEEDED(surface.visual->SetOffsetX(x.Get())) && SUCCEEDED(surface.visual->SetOffsetY(y.Get())) &&
           SUCCEEDED(g.dcomp->Commit());
}

bool PopupSlide::Put(const PopupGraphics& g, const PopupSurface& surface, POINT origin, POINT at) {
    if (!g.dcomp || !surface.visual) return false;
    Set(at);
    return SUCCEEDED(surface.visual->SetOffsetX(static_cast<float>(at.x - origin.x))) &&
           SUCCEEDED(surface.visual->SetOffsetY(static_cast<float>(at.y - origin.y))) && SUCCEEDED(g.dcomp->Commit());
}

POINT PopupSlide::At(double now) const {
    const auto at = [&](LONG a, LONG b) {
        return std::lround(CurveAt(static_cast<float>(a), static_cast<float>(b), kPopupEnterSec, /*ease_out=*/true, now - start_));
    };
    return {at(from_.x, to_.x), at(from_.y, to_.y)};
}

HWND CreatePopupWindow(const wchar_t* cls, const wchar_t* title, WNDPROC proc, const RECT& at, bool in_captures, void* param) {
    HINSTANCE inst = GetModuleHandleW(nullptr);

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = proc;
    wc.hInstance = inst;
    wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(IDI_APP_ICON));
    wc.lpszClassName = cls;
    RegisterClassExW(&wc);

    // LAYERED + TRANSPARENT: click-through for real -- hit-testing skips the window, so the game
    // under it keeps its clicks and its cursor (TRANSPARENT alone still takes them). NOACTIVATE:
    // never steals focus/foreground. TOOLWINDOW: no taskbar or alt-tab entry, as OverlayHost's popup.
    const DWORD ex_style = WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOPMOST | WS_EX_TOOLWINDOW |
                           WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE;
    HWND hwnd = CreateWindowExW(ex_style, cls, title, WS_POPUP, at.left, at.top, at.right - at.left, at.bottom - at.top,
                                nullptr, nullptr, inst, param);
    if (!hwnd) {
        ombra::Log::Warn("popup: CreateWindowExW failed (0x%08X)", GetLastError());
        return nullptr;
    }
    // A layered window shows nothing until its attributes are set; fully opaque here, since the
    // content's alpha is DirectComposition's.
    SetLayeredWindowAttributes(hwnd, 0, 255, LWA_ALPHA);
    // With `in_captures` nothing is set: the default affinity lets capture see it.
    if (!in_captures) SetWindowDisplayAffinity(hwnd, WDA_EXCLUDEFROMCAPTURE);
    return hwnd;
}

void ApplyPopupTheme(Theme& theme, const ombra::ConfigLoadResult& loaded) {
    if (const auto it = loaded.raw.find("ui.themes"); it != loaded.raw.end())
        theme.user_themes = ombra::ParseUserThemes(it->second);
    theme.ApplyThemeKey(loaded.config.ui_theme);  // re-applies the accent below
    theme.ApplyAccentKey(loaded.config.ui_accent);  // a preset or "#rrggbb"
    theme.ApplyUiConfig([&](const char* key) -> const ombra::JsonValue* {  // ui.corners
        const auto it = loaded.raw.find(key);
        return it == loaded.raw.end() ? nullptr : &it->second;
    });
}

// Does `w` cover all of `monitor`, taskbar included: a fullscreen or borderless game, not the desktop.
bool CoversMonitor(HWND w, const RECT& monitor) {
    if (!w || w == GetShellWindow()) return false;
    wchar_t cls[16]{};
    GetClassNameW(w, cls, ARRAYSIZE(cls));
    if (wcscmp(cls, L"WorkerW") == 0) return false;  // the desktop too, once a wallpaper slideshow ran
    RECT r{};
    return GetWindowRect(w, &r) && r.left <= monitor.left && r.top <= monitor.top && r.right >= monitor.right &&
           r.bottom >= monitor.bottom;
}

}  // namespace ombra_ui
