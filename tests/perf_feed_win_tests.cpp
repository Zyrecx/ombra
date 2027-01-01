// perf_feed_win.cpp: the game's process, and its numbers as Windows counts them.

#include <doctest/doctest.h>

#include "ombra/perf_feed.h"

#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

#include <memory>
#include <utility>

namespace ombra::test {

TEST_CASE("numbers: a process opens before it has used a GPU, and not under another name") {
    const std::unique_ptr<PerfSource> source = MakePerfSource();
    CHECK_FALSE(source->Open(GetCurrentProcessId(), L"C:\\somewhere\\else.exe"));
    CHECK_FALSE(source->Open(0, L""));
    wchar_t self[MAX_PATH]{};
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    CHECK(source->Open(GetCurrentProcessId(), self));
}

TEST_SUITE_BEGIN("gpu");

// Presents of our own, at a known pace, into a swap chain no window shows.
TEST_CASE("numbers gpu: fps read from Windows matches the frames presented") {
    using Microsoft::WRL::ComPtr;
    ComPtr<ID3D11Device>        device;
    ComPtr<ID3D11DeviceContext> context;
    REQUIRE(SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0,
                                        D3D11_SDK_VERSION, &device, nullptr, &context)));
    ComPtr<IDXGIDevice>   dxgi;
    ComPtr<IDXGIAdapter>  adapter;
    ComPtr<IDXGIFactory2> factory;
    REQUIRE(SUCCEEDED(device.As(&dxgi)));
    REQUIRE(SUCCEEDED(dxgi->GetAdapter(&adapter)));
    REQUIRE(SUCCEEDED(adapter->GetParent(IID_PPV_ARGS(&factory))));
    DXGI_SWAP_CHAIN_DESC1 desc{};
    desc.Width = desc.Height = 256;
    desc.Format              = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count    = 1;
    desc.BufferUsage         = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.BufferCount         = 2;
    desc.SwapEffect          = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
    // A window that is never shown takes no focus.
    const HWND window = CreateWindowExW(WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, L"STATIC", L"", WS_POPUP, 0, 0, 256, 256, nullptr,
                                        nullptr, nullptr, nullptr);
    REQUIRE(window);
    ComPtr<IDXGISwapChain1> chain;
    REQUIRE(SUCCEEDED(factory->CreateSwapChainForHwnd(device.Get(), window, &desc, nullptr, nullptr, &chain)));
    ComPtr<ID3D11Texture2D>        back;
    ComPtr<ID3D11RenderTargetView> view;
    REQUIRE(SUCCEEDED(chain->GetBuffer(0, IID_PPV_ARGS(&back))));
    REQUIRE(SUCCEEDED(device->CreateRenderTargetView(back.Get(), nullptr, &view)));

    wchar_t self[MAX_PATH]{};
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    const std::unique_ptr<PerfSource>       source = MakePerfSource();
    std::unique_ptr<PerfSource::Game>       game   = source->Open(GetCurrentProcessId(), self);
    REQUIRE(game);
    GamePerfReader reader(std::move(game));
    const auto     present = [&](int n) {
        for (int i = 0; i < n; ++i) {
            const float colour[4] = {static_cast<float>(i % 2), 0, 0, 1};
            context->ClearRenderTargetView(view.Get(), colour);
            chain->Present(0, 0);
            Sleep(5);
        }
        context->Flush();
    };
    present(20);
    PerfReading first, reading;
    reader.Read(*source, kGamePerfNumbers, first);
    const int64_t from = source->Now();
    present(100);
    reader.Read(*source, kGamePerfNumbers, reading);
    const double real = 100 * 1e7 / static_cast<double>(source->Now() - from);
    REQUIRE(reading.fps);
    CHECK(*reading.fps == doctest::Approx(real).epsilon(0.05));
    MESSAGE("fps " << *reading.fps << " real " << real << " temp " << reading.gpu_temp.value_or(-1) << " power "
                   << reading.gpu_power.value_or(-1) << " memory " << reading.gpu_memory_clock.value_or(-1));
    present(100);
    PerfReading third;
    reader.Read(*source, kGamePerfNumbers, third);
    MESSAGE("load " << third.gpu_load.value_or(-1));
    if (third.gpu_load) CHECK(*third.gpu_load <= 100);
    DestroyWindow(window);
}

TEST_SUITE_END();

}  // namespace ombra::test
