// The real WGC Capture's readback paths: the screenshot path (stage texture -> ReadSlotRegionBGRA
// -> PNG), the Settings pickers' one-shot thumbnails and a window recording's client-area crop.
// Captures the primary monitor, a window that is already open and a small framed window of its own,
// shown without activation in a corner of the primary work area; never changes focus.
//
// "gpu" suite: runs only with `ombra-tests --gpu`.

#include <doctest/doctest.h>

#include "support/test_env.h"

#include "ombra/capture.h"
#include "ombra/encode_target.h"
#include "ombra/screenshot.h"
#include "ombra/util.h"

#include <shellscalingapi.h>
#include <winrt/base.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <windows.graphics.capture.interop.h>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <string>
#include <thread>
#include <vector>

namespace ombra::test {

namespace {

void CheckPngSize(const std::wstring& path, uint32_t width, uint32_t height) {
    uint32_t             decoded_w = 0, decoded_h = 0;
    std::vector<uint8_t> decoded;
    REQUIRE(ReadPngAsBgra(path, decoded_w, decoded_h, decoded));
    CHECK(decoded_w == width);
    CHECK(decoded_h == height);
}

// A framed (title bar, borders) top-level window on its own thread, its client area filled with
// kFill except a small square that moves every 16 ms (WGC delivers nothing for a still window).
// Shown without activation in the bottom-right corner of the primary work area.
class FramedTestWindow {
public:
    static constexpr COLORREF kFill = RGB(0x30, 0x90, 0x60);
    static constexpr int      kClientW = 321, kClientH = 241;  // odd: the crop rounds down

    explicit FramedTestWindow(const wchar_t* title) : title_(title) {
        thread_ = std::thread([this] { Run(); });
        while (!ready_.load()) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    ~FramedTestWindow() {
        if (hwnd_) PostMessageW(hwnd_, WM_CLOSE, 0, 0);
        thread_.join();
    }
    HWND Hwnd() const { return hwnd_; }

private:
    static LRESULT CALLBACK Proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        auto* self = reinterpret_cast<FramedTestWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        switch (msg) {
            case WM_TIMER:
                if (self) ++self->tick_;
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            case WM_PAINT: {
                PAINTSTRUCT ps;
                HDC         dc = BeginPaint(hwnd, &ps);
                RECT        rc;
                GetClientRect(hwnd, &rc);
                HBRUSH fill = CreateSolidBrush(kFill);
                FillRect(dc, &rc, fill);
                DeleteObject(fill);
                const int x = 40 + (self ? self->tick_ % 60 : 0);
                RECT      square{x, 100, x + 20, 120};
                FillRect(dc, &square, static_cast<HBRUSH>(GetStockObject(WHITE_BRUSH)));
                EndPaint(hwnd, &ps);
                return 0;
            }
            case WM_DESTROY:
                PostQuitMessage(0);
                return 0;
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    }

    void Run() {
        WNDCLASSW wc{};
        wc.lpfnWndProc   = Proc;
        wc.hInstance     = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"OmbraTestFramedWindow";
        wc.hCursor       = LoadCursorW(nullptr, IDC_ARROW);
        RegisterClassW(&wc);
        RECT outer{0, 0, kClientW, kClientH};
        AdjustWindowRectEx(&outer, WS_OVERLAPPEDWINDOW, FALSE, 0);
        RECT work{};
        SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
        const int w = outer.right - outer.left, h = outer.bottom - outer.top;
        hwnd_ = CreateWindowExW(0, wc.lpszClassName, title_, WS_OVERLAPPEDWINDOW, work.right - w - 16,
                                work.bottom - h - 16, w, h, nullptr, nullptr, wc.hInstance, nullptr);
        if (hwnd_) {
            SetWindowLongPtrW(hwnd_, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
            ShowWindow(hwnd_, SW_SHOWNOACTIVATE);
            SetTimer(hwnd_, 1, 16, nullptr);
        }
        ready_ = true;
        MSG msg;
        while (hwnd_ && GetMessageW(&msg, nullptr, 0, 0) > 0) DispatchMessageW(&msg);
        UnregisterClassW(wc.lpszClassName, wc.hInstance);
    }

    const wchar_t*    title_;
    std::thread       thread_;
    std::atomic<bool> ready_{false};
    HWND              hwnd_ = nullptr;
    int               tick_ = 0;
};

}  // namespace

TEST_CASE("capture: a window's crop is its client area inside the frame, rounded down to even") {
    CropBox box;
    // A framed window: frame bounds at (100,50), 31 px title bar, 1 px side/bottom borders.
    REQUIRE(ClientCropBox(RECT{100, 50, 424, 323}, RECT{101, 81, 423, 322}, box));
    CHECK(box.left == 1);
    CHECK(box.top == 31);
    CHECK(box.width == 322);
    CHECK(box.height == 240);  // 241 rounded down
    // Borderless or fullscreen: the client area is the frame, so nothing is cropped.
    REQUIRE(ClientCropBox(RECT{0, 0, 1920, 1080}, RECT{0, 0, 1920, 1080}, box));
    CHECK((box.left == 0 && box.top == 0 && box.width == 1920 && box.height == 1080));
    // A client rect reaching past the frame is cut to it.
    REQUIRE(ClientCropBox(RECT{0, 0, 800, 600}, RECT{-8, 20, 808, 608}, box));
    CHECK((box.left == 0 && box.top == 20 && box.width == 800 && box.height == 580));
    // No usable overlap.
    CHECK_FALSE(ClientCropBox(RECT{0, 0, 800, 600}, RECT{0, 600, 800, 700}, box));
    CHECK_FALSE(ClientCropBox(RECT{0, 0, 800, 600}, RECT{10, 10, 11, 300}, box));
}

TEST_CASE("gpu: a window recording holds its client area, not its title bar or borders" *
          doctest::test_suite("gpu")) {
    winrt::init_apartment(winrt::apartment_type::multi_threaded);
    const auto adapter = ResolveEncodeAdapter("auto");
    REQUIRE(adapter.has_value());

    const wchar_t*   title = L"ombra-tests framed window crop";
    FramedTestWindow window(title);
    REQUIRE(window.Hwnd());
    // The edge checks below can't see a crop that is too small, so its size is checked against the
    // client size in physical pixels: the window is as DPI-aware as this process, and a scaled
    // display stretches an unaware one by the monitor's scale.
    // Asked per-monitor aware: a DPI-unaware caller is told 96 on a scaled display.
    UINT       dpi_x = 96, dpi_y = 96;
    const auto prev_dpi = SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    GetDpiForMonitor(MonitorFromWindow(window.Hwnd(), MONITOR_DEFAULTTONEAREST), MDT_EFFECTIVE_DPI, &dpi_x, &dpi_y);
    SetThreadDpiAwarenessContext(prev_dpi);
    const UINT window_dpi = GetDpiForWindow(window.Hwnd());
    MESSAGE("monitor DPI " << dpi_x << ", window DPI " << window_dpi
                           << std::string(dpi_x == 96 ? " (100%: the scaled case is not exercised)" : ""));
    const int scale_dpi = static_cast<int>(window_dpi == 96 ? dpi_x : 96);  // aware windows are sized in physical px already

    CropBox expected;
    REQUIRE(WindowClientCropBox(window.Hwnd(), expected));
    MESSAGE("crop at " << expected.left << "," << expected.top << "  " << expected.width << "x" << expected.height);
    CHECK(expected.top > 0);  // a title bar was there to crop
    const int want_w = MulDiv(FramedTestWindow::kClientW, scale_dpi, 96);
    const int want_h = MulDiv(FramedTestWindow::kClientH, scale_dpi, 96);
    CHECK(std::abs(static_cast<int>(expected.width) - want_w) <= 2);
    CHECK(std::abs(static_cast<int>(expected.height) - want_h) <= 2);

    // The per-frame cost of measuring the crop.
    {
        const auto start = std::chrono::steady_clock::now();
        CropBox    box;
        for (int i = 0; i < 1000; ++i) WindowClientCropBox(window.Hwnd(), box);
        const auto us = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count();
        MESSAGE("WindowClientCropBox: " << us / 1000.0 << " us per call");
    }

    CaptureTarget target;
    target.mode         = CaptureTarget::Mode::Window;
    target.window.match = title;
    Capture capture;
    REQUIRE(capture.Open(/*capture_cursor=*/false, target, adapter->luid));
    CHECK(capture.Width() == expected.width);
    CHECK(capture.Height() == expected.height);
    capture.StartCapture();

    // A few frames in, so the copy ran with the crop measured on the frame thread.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    uint64_t   frame    = 0;
    while (std::chrono::steady_clock::now() < deadline) {
        if (capture.HasFrame()) {
            frame = capture.ClaimSlotForEncoding().frame;
            capture.ReleaseEncodingSlot();
            if (frame >= 5) break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(16));
    }
    REQUIRE(frame >= 5);
    CHECK_FALSE(capture.SizeChanged());

    // Every edge of the recorded picture is the client fill: a title bar or border left in would
    // show at the top row or a side column. Win11 rounds the window's corners, so the sampled edges
    // stop short of them. Read while the slot is claimed, so no frame lands in it.
    const auto     claim = capture.ClaimSlotForEncoding();
    const uint32_t w = capture.Width(), h = capture.Height(), inset = 12;
    auto           check_region = [&](uint32_t x, uint32_t y, uint32_t rw, uint32_t rh, const char* where) {
        std::vector<uint8_t> bgra;
        uint32_t             pitch = 0;
        capture.ReadSlotRegionBGRA(claim.slot, x, y, rw, rh, bgra, pitch);
        REQUIRE_FALSE(bgra.empty());
        int wrong = 0;
        for (uint32_t row = 0; row < rh; ++row)
            for (uint32_t col = 0; col < rw; ++col) {
                const uint8_t* p = bgra.data() + row * pitch + col * 4;
                if (p[0] != GetBValue(FramedTestWindow::kFill) || p[1] != GetGValue(FramedTestWindow::kFill) ||
                    p[2] != GetRValue(FramedTestWindow::kFill))
                    ++wrong;
            }
        CHECK_MESSAGE(wrong == 0, where << ": " << wrong << " pixels are not the client fill");
    };
    check_region(inset, 0, w - 2 * inset, 1, "top row");
    check_region(inset, h - 1, w - 2 * inset, 1, "bottom row");
    check_region(0, inset, 1, h - 2 * inset, "left column");
    check_region(w - 1, inset, 1, h - 2 * inset, "right column");
    capture.ReleaseEncodingSlot();
    capture.ReleaseReadbackStaging();
    capture.Close();
}

// Pure lookup, no display needed (not in the gpu suite). capture.monitors' default is "primary",
// which is no MonitorInfo::device: matching it by name once sized the startup preset bitrate for
// 1080p on any primary monitor.
TEST_CASE("capture: FindMonitor resolves \"primary\" to the primary monitor, not by name") {
    std::vector<MonitorInfo> monitors(2);
    monitors[0].device = "\\\\.\\DISPLAY2";
    monitors[0].width  = 2560;
    monitors[0].height = 1440;
    monitors[0].primary = true;
    monitors[1].device = "\\\\.\\DISPLAY1";
    monitors[1].width  = 1920;
    monitors[1].height = 1080;

    for (const char* primary : {"primary", ""}) {
        const MonitorInfo* m = FindMonitor(monitors, primary);
        REQUIRE(m != nullptr);
        CHECK(m->width == 2560);
    }
    REQUIRE(FindMonitor(monitors, "\\\\.\\DISPLAY1") != nullptr);
    CHECK(FindMonitor(monitors, "\\\\.\\DISPLAY1")->width == 1920);
    // A device that's gone is the primary, as capture records it.
    REQUIRE(FindMonitor(monitors, "\\\\.\\DISPLAY9") != nullptr);
    CHECK(FindMonitor(monitors, "\\\\.\\DISPLAY9")->width == 2560);
    // No display active yet: nothing is primary, so nothing is guessed.
    monitors[0].primary = false;
    CHECK(FindMonitor(monitors, "primary") == nullptr);
    CHECK(FindMonitor(monitors, "\\\\.\\DISPLAY9") == nullptr);
    CHECK(FindMonitor({}, "primary") == nullptr);
}

// Capture::Open tells "no display shows this monitor yet" (a wait) from a real failure by DXGI's
// outputs. The lit primary must count as shown, or the engine would wait forever; a monitor handle
// no output shows must not, and WGC must refuse it the way it did at sign-in (E_INVALIDARG).
TEST_CASE("gpu: a monitor no display output shows is told apart from the lit primary" * doctest::test_suite("gpu")) {
    winrt::init_apartment(winrt::apartment_type::multi_threaded);
    CHECK(DisplayShowsMonitor("primary"));
    CHECK(ActiveDisplayPaths() > 0);
    const HMONITOR unshown = reinterpret_cast<HMONITOR>(static_cast<uintptr_t>(0x0BADF00D));
    CHECK_FALSE(MonitorHasDxgiOutput(unshown));
    CHECK_FALSE(MonitorHasDxgiOutput(nullptr));

    auto interop = winrt::get_activation_factory<winrt::Windows::Graphics::Capture::GraphicsCaptureItem>()
                       .as<IGraphicsCaptureItemInterop>();
    winrt::Windows::Graphics::Capture::GraphicsCaptureItem item{nullptr};
    const HRESULT hr = interop->CreateForMonitor(
        unshown, winrt::guid_of<winrt::Windows::Graphics::Capture::GraphicsCaptureItem>(), winrt::put_abi(item));
    CHECK(hr == E_INVALIDARG);

    // The wait polls this once a second.
    constexpr int kRuns = 50;
    const auto    t0    = std::chrono::steady_clock::now();
    for (int i = 0; i < kRuns; ++i) (void)DisplayShowsMonitor("primary");
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count() / kRuns;
    MESSAGE("DisplayShowsMonitor(primary): " << ms << " ms per call");
}

// This runs on the pacer: a refused readback must come back empty, not die() and take the engine.
// A zero-size staging texture is a refusal any device gives; a real device reset takes the same path.
TEST_CASE("gpu: a readback the GPU refuses comes back empty" * doctest::test_suite("gpu")) {
    winrt::init_apartment(winrt::apartment_type::multi_threaded);
    const auto adapter = ResolveEncodeAdapter("auto");
    REQUIRE(adapter.has_value());
    Capture capture;
    REQUIRE(capture.Open(/*capture_cursor=*/true, CaptureTarget{}, adapter->luid));

    std::vector<uint8_t> bgra(16, 0xAB);
    uint32_t             row_pitch = 123;
    capture.ReadSlotRegionBGRA(0, 0, 0, 0, 0, bgra, row_pitch);
    CHECK(bgra.empty());
    CHECK(row_pitch == 0);

    // And the next request still works.
    capture.ReadSlotRegionBGRA(0, 0, 0, 16, 16, bgra, row_pitch);
    CHECK_FALSE(bgra.empty());
    capture.ReleaseReadbackStaging();
    capture.Close();
}

TEST_CASE("gpu: a frame-pool recreate exception returns false and the injection is one-shot" *
          doctest::test_suite("gpu")) {
    winrt::init_apartment(winrt::apartment_type::multi_threaded);
    const auto adapter = ResolveEncodeAdapter("auto");
    REQUIRE(adapter.has_value());
    Capture capture;
    REQUIRE(capture.Open(true, CaptureTarget{}, adapter->luid));
    capture.TestFailNextFramePoolRecreate();
    CHECK_FALSE(capture.Recreate(640, 360));  // an escaped exception fails the test
    CHECK_FALSE(capture.HasFrame());
    CHECK(capture.Recreate(640, 360));
    CHECK(capture.Width() == 640);
    CHECK(capture.Height() == 360);
    capture.Close();
}

// A colour whose channels are all distinct and none 0 or 255, so an R/B swap or a clamp shows up
// as a wrong value rather than a plausible one.
TEST_CASE("gpu: a screenshot of the stage texture writes a PNG that decodes to the same colour" *
          doctest::test_suite("gpu")) {
    winrt::init_apartment(winrt::apartment_type::multi_threaded);
    const auto adapter = ResolveEncodeAdapter("auto");
    REQUIRE(adapter.has_value());
    Capture capture;
    REQUIRE(capture.Open(/*capture_cursor=*/true, CaptureTarget{}, adapter->luid));

    const float rgba[4] = {0.20f, 0.55f, 0.85f, 1.0f};
    capture.FillStageColor(rgba);
    std::vector<uint8_t> bgra;
    uint32_t             row_pitch = 0;
    capture.ReadSlotRegionBGRA(0, 0, 0, capture.Width(), capture.Height(), bgra, row_pitch);
    capture.ReleaseReadbackStaging();
    const uint32_t width = capture.Width(), height = capture.Height();
    capture.Close();
    REQUIRE(width > 0);
    REQUIRE(height > 0);
    REQUIRE_FALSE(bgra.empty());

    const std::wstring path = TestOutputPath(L"capture\\shot.png");
    REQUIRE(EnsureParentDir(path));
    REQUIRE(WriteBgraPng(path, width, height, row_pitch, bgra));

    uint32_t             decoded_w = 0, decoded_h = 0;
    std::vector<uint8_t> decoded;
    REQUIRE(ReadPngAsBgra(path, decoded_w, decoded_h, decoded));
    REQUIRE(decoded_w == width);
    REQUIRE(decoded_h == height);
    const size_t px = (size_t(height / 2) * width + width / 2) * 4;
    // 8-bit quantisation of the float fill, not a colour error.
    CHECK(std::abs(int(decoded[px + 2]) - int(rgba[0] * 255.0f + 0.5f)) <= 2);
    CHECK(std::abs(int(decoded[px + 1]) - int(rgba[1] * 255.0f + 0.5f)) <= 2);
    CHECK(std::abs(int(decoded[px + 0]) - int(rgba[2] * 255.0f + 0.5f)) <= 2);
    CHECK(decoded[px + 3] == 255);  // forced opaque
}

TEST_CASE("gpu: a monitor thumbnail is a PNG no larger than the requested size" *
          doctest::test_suite("gpu")) {
    winrt::init_apartment(winrt::apartment_type::multi_threaded);
    const std::wstring    path = TestOutputPath(L"capture\\monitor-thumb.png");
    REQUIRE(EnsureParentDir(path));
    const ThumbnailResult r = CaptureMonitorThumbnailToPng("primary", 320, path);
    REQUIRE_MESSAGE(r.ok, r.error);
    CHECK(r.width <= 320);
    CHECK(r.height <= 320);
    CHECK((r.width == 320 || r.height == 320));
    CheckPngSize(path, r.width, r.height);
}

// Whatever capturable window is open and not minimized: the test opens none of its own.
TEST_CASE("gpu: a window thumbnail of an open window is a PNG no larger than the requested size" *
          doctest::test_suite("gpu")) {
    winrt::init_apartment(winrt::apartment_type::multi_threaded);
    const WindowInfo* target = nullptr;
    const auto        windows = EnumerateCapturableWindows();
    for (const WindowInfo& w : windows)
        if (!w.minimized && w.hwnd) {
            target = &w;
            break;
        }
    if (!target) {
        MESSAGE("no open, unminimized window to capture: skipped");
        return;
    }
    MESSAGE("window: " << target->process);

    const std::wstring    path = TestOutputPath(L"capture\\window-thumb.png");
    REQUIRE(EnsureParentDir(path));
    const ThumbnailResult r =
        CaptureWindowThumbnailToPng(target->hwnd, 320, path);
    REQUIRE_MESSAGE(r.ok, r.error);
    CHECK(r.width <= 320);
    CHECK(r.height <= 320);
    CheckPngSize(path, r.width, r.height);
}

}  // namespace ombra::test
