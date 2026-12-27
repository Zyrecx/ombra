// perf_feed.h: the numbers from made-up counters, who gets which, and when reading starts and stops.
// The reader against real presents is in the gpu suite.

#include <doctest/doctest.h>

#include "ombra/perf_feed.h"

#include <d3d11.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <mutex>
#include <string>
#include <vector>

namespace ombra::test {

namespace {

constexpr LUID kDisplayGpu{1, 0}, kRenderGpu{2, 0};

// What the fake Windows answers, and what it was asked.
struct World {
    std::mutex                mutex;
    std::vector<NodeCounters> counters;
    bool                      readable = true;
    std::atomic<bool>         refuses{false};
    uint64_t                  busy = 0;  // NodeBusy
    GpuSensors                sensors{61.0, 45.0, 2000.0};
    int64_t                   now = 0;
    std::atomic<int>          opens{0}, closes{0}, reads{0}, node_reads{0}, sensor_reads{0};
    LUID                      sensors_of{};
};

class FakeSource final : public PerfSource {
public:
    explicit FakeSource(World& w) : w_(w) {}
    struct FakeGame final : Game {
        explicit FakeGame(World& w) : w(w) {}
        ~FakeGame() override { ++w.closes; }
        bool Read(std::vector<NodeCounters>& out) override {
            ++w.reads;
            std::lock_guard<std::mutex> lock(w.mutex);
            out = w.counters;
            return w.readable;
        }
        World& w;
    };
    std::unique_ptr<Game> Open(DWORD pid, const std::wstring&) override {
        ++w_.opens;
        return pid && !w_.refuses ? std::make_unique<FakeGame>(w_) : nullptr;
    }
    std::optional<uint64_t> NodeBusy(const GpuNode&) override {
        ++w_.node_reads;
        return w_.busy;
    }
    GpuSensors Sensors(const LUID& adapter) override {
        ++w_.sensor_reads;
        w_.sensors_of = adapter;
        return w_.sensors;
    }
    int64_t Now() override { return w_.now; }

private:
    World& w_;
};

constexpr PerfNumbers Bit(PerfNumber n) { return static_cast<uint32_t>(n); }

struct Reads {
    World          world;
    FakeSource     source{world};
    GamePerfReader reader{source.Open(1, L"game.exe")};
    PerfReading    Next(PerfNumbers want = kGamePerfNumbers) {
        PerfReading out;
        reader.Read(source, want, out);
        return out;
    }
};

// A feed over the fake Windows that keeps what it published.
struct FeedRig {
    World                                                         world;
    std::mutex                                                    mutex;
    std::vector<std::pair<std::string, PerfReading>>              sent;
    PerfFeed feed{std::make_unique<FakeSource>(world),
                  [this](const std::string& addon, PerfNumbers, const PerfReading& r) {
                      std::lock_guard<std::mutex> lock(mutex);
                      sent.emplace_back(addon, r);
                  },
                  [] { return std::optional<double>(3); }, 10};
    size_t Sent(const std::string& addon) {
        std::lock_guard<std::mutex> lock(mutex);
        return static_cast<size_t>(std::count_if(sent.begin(), sent.end(), [&](const auto& s) { return s.first == addon; }));
    }
    bool SentSoon(const std::string& addon, size_t n) {
        for (int i = 0; i < 1000 && Sent(addon) < n; ++i) Sleep(5);
        return Sent(addon) >= n;
    }
};

}  // namespace

TEST_CASE("numbers: fps is the presents over the time between two reads") {
    Reads r;
    r.world.counters = {{{kRenderGpu, 0}, 1000, 0}, {{kRenderGpu, 3}, 5, 0}};
    CHECK_FALSE(r.Next().fps);  // the first read only starts counting
    r.world.now += 10'000'000;
    r.world.counters[0].presents += 144;
    REQUIRE(r.Next().fps);
    r.world.now += 5'000'000;  // half a second
    r.world.counters[0].presents += 60;
    CHECK(*r.Next().fps == doctest::Approx(120));
    r.world.now += 10'000'000;
    CHECK(*r.Next().fps == 0);  // it stands still: a real 0
}

TEST_CASE("numbers: a present counter that wraps keeps counting") {
    Reads r;
    r.world.counters = {{{kRenderGpu, 0}, 0xffffffd8u, 0}};
    r.Next();
    r.world.now += 10'000'000;
    r.world.counters[0].presents = 20;
    CHECK(*r.Next().fps == doctest::Approx(60));
}

TEST_CASE("numbers: a game never seen to present has no fps, and one that can't be read has nothing") {
    Reads r;
    r.world.counters = {{{kRenderGpu, 0}, 0, 0}};
    r.Next();
    r.world.now += 10'000'000;
    CHECK_FALSE(r.Next().fps);
    r.world.counters[0] = {{kRenderGpu, 0}, 500, 5'000'000};
    r.world.readable    = false;
    r.world.now += 10'000'000;
    const PerfReading none = r.Next();
    CHECK_FALSE(none.fps);
    CHECK_FALSE(none.gpu_temp);
    // Readable again: counted from here, not from before the gap.
    r.world.readable = true;
    r.world.now += 10'000'000;
    CHECK_FALSE(r.Next().fps);
}

TEST_CASE("numbers: the GPU asked is the one the game works on, also when another shows its frames") {
    Reads r;
    r.world.counters = {{{kDisplayGpu, 0}, 0, 100'000}, {{kRenderGpu, 0}, 0, 0}};
    r.Next();
    CHECK(r.world.sensor_reads == 0);  // not known yet
    const auto second = [&] {
        r.world.now += 10'000'000;
        r.world.counters[0].presents += 100;
        r.world.counters[0].busy += 300'000;
        r.world.counters[1].busy += 6'000'000;
        r.world.busy += 7'000'000;
        return r.Next();
    };
    const PerfReading a = second();
    CHECK(*a.fps == doctest::Approx(100));
    CHECK(*a.gpu_temp == 61);
    CHECK(*a.gpu_power == 45);
    CHECK(*a.gpu_memory_clock == 2000);
    CHECK_FALSE(a.gpu_load);  // needs two reads of that node
    CHECK(r.world.sensors_of.LowPart == kRenderGpu.LowPart);
    CHECK(*second().gpu_load == doctest::Approx(70));
    // Minimized: it draws nothing, and its GPU, which may sleep now, isn't asked.
    const int asked = r.world.sensor_reads;
    r.world.now += 10'000'000;
    const PerfReading idle = r.Next();
    CHECK_FALSE(idle.gpu_temp);
    CHECK_FALSE(idle.gpu_load);
    CHECK(r.world.sensor_reads == asked);
}

TEST_CASE("numbers: only what is wanted is read, and what a driver doesn't report is absent") {
    Reads r;
    r.world.counters = {{{kRenderGpu, 0}, 1, 0}};
    r.world.sensors  = {55.0, std::nullopt, std::nullopt};
    const auto next  = [&](PerfNumbers want) {
        r.world.now += 10'000'000;
        r.world.counters[0].presents += 60;
        r.world.counters[0].busy += 1'000'000;
        return r.Next(want);
    };
    next(Bit(PerfNumber::kDropped));
    CHECK(r.world.reads == 0);
    next(Bit(PerfNumber::kFps));
    const PerfReading fps = next(Bit(PerfNumber::kFps));
    CHECK(fps.fps);
    CHECK_FALSE(fps.gpu_temp);
    CHECK(r.world.sensor_reads == 0);
    CHECK(r.world.node_reads == 0);
    const PerfReading power = next(Bit(PerfNumber::kGpuPower) | Bit(PerfNumber::kGpuTemp));
    CHECK_FALSE(power.fps);
    CHECK_FALSE(power.gpu_power);
    CHECK(*power.gpu_temp == 55);
}

TEST_CASE("numbers: add-ons share one reader, each gets its own, and it all stops with the last") {
    FeedRig rig;
    rig.world.counters = {{{kRenderGpu, 0}, 1, 0}};
    rig.world.now      = 1;
    CHECK(rig.world.opens == 0);
    const auto a = rig.feed.OpenGame(7, 100, L"game.exe");
    const auto b = rig.feed.OpenGame(7, 100, L"game.exe");
    CHECK((a == b));
    CHECK(rig.world.opens == 1);
    CHECK(rig.world.reads == 0);  // opened, but nobody asked
    rig.feed.Set(1, "one", a, Bit(PerfNumber::kDropped));
    rig.feed.Set(2, "two", b, Bit(PerfNumber::kGpuTemp));
    REQUIRE(rig.SentSoon("one", 2));
    REQUIRE(rig.SentSoon("two", 2));
    {
        std::lock_guard<std::mutex> lock(rig.mutex);
        for (const auto& [addon, reading] : rig.sent) {
            CHECK(reading.dropped.has_value() == (addon == "one"));
            CHECK_FALSE(reading.fps);
        }
    }
    rig.feed.Drop(1);
    const size_t had = rig.Sent("one");
    REQUIRE(rig.SentSoon("two", rig.Sent("two") + 3));
    CHECK(rig.Sent("one") == had);
    rig.feed.Set(2, "two", nullptr, 0);  // an empty list
    CHECK(rig.feed.Clients() == 0);
    Sleep(50);  // a read under way ends
    const int reads = rig.world.reads;
    Sleep(100);
    CHECK(rig.world.reads == reads);
    rig.feed.Set(3, "three", a, Bit(PerfNumber::kGpuTemp));  // and starts again
    CHECK(rig.SentSoon("three", 2));
    rig.feed.Stop();
    const size_t sent = rig.Sent("three");
    rig.feed.Set(4, "four", a, Bit(PerfNumber::kGpuTemp));
    Sleep(50);
    CHECK(rig.Sent("three") == sent);
    CHECK(rig.feed.Clients() == 0);
}

TEST_CASE("numbers: the first ones don't wait a whole period, the next do") {
    World      world;
    std::mutex mutex;
    int        sent = 0;
    PerfFeed   feed{std::make_unique<FakeSource>(world),
                  [&](const std::string&, PerfNumbers, const PerfReading&) {
                      std::lock_guard<std::mutex> lock(mutex);
                      ++sent;
                  },
                  [] { return std::optional<double>(3); }, 60'000};
    const auto count = [&] {
        std::lock_guard<std::mutex> lock(mutex);
        return sent;
    };
    for (int round = 1; round <= 2; ++round) {
        feed.Set(1, "one", nullptr, Bit(PerfNumber::kDropped));
        for (int i = 0; i < 1000 && count() < round; ++i) Sleep(5);
        CHECK(count() == round);
        Sleep(300);
        CHECK(count() == round);
        feed.Set(1, "one", nullptr, 0);  // the game went behind something, and comes back
    }
}

TEST_CASE("numbers: a game that can't be opened is tried again when asked again, and the next on its own") {
    FeedRig rig;
    rig.world.refuses  = true;
    const auto refused = rig.feed.OpenGame(1, 4, L"game.exe");
    CHECK_FALSE(PerfFeed::Readable(*refused));
    CHECK(rig.world.opens == 1);
    rig.world.refuses = false;
    CHECK(PerfFeed::Readable(*rig.feed.OpenGame(1, 4, L"game.exe")));
    CHECK(rig.world.opens == 2);
    CHECK(rig.world.closes == 1);
    rig.world.closes = 0;
    auto next = rig.feed.OpenGame(2, 5, L"next.exe");
    CHECK(PerfFeed::Readable(*next));
    CHECK((next != refused));
    rig.feed.Set(1, "one", std::move(next), Bit(PerfNumber::kFps));
    rig.feed.Drop(1);
    for (int i = 0; i < 200 && rig.world.closes == 0; ++i) Sleep(5);
    CHECK(rig.world.closes == 1);  // its process isn't held once nobody asks
}

TEST_CASE("numbers: a game that hasn't set up its GPU yet gets its numbers once it has") {
    Reads r;
    r.Next();
    r.world.now += 10'000'000;
    CHECK_FALSE(r.Next().fps);
    r.world.counters = {{{kRenderGpu, 0}, 10, 0}};
    r.world.now += 10'000'000;
    CHECK_FALSE(r.Next().fps);
    r.world.now += 10'000'000;
    r.world.counters[0].presents += 75;
    CHECK(*r.Next().fps == doctest::Approx(75));
}

TEST_CASE("numbers: engines that don't draw, or are about as busy, don't move the reading") {
    Reads r;
    r.world.counters = {{{kRenderGpu, 0}, 1, 0}, {{kRenderGpu, 1}, 0, 0}, {{kDisplayGpu, 5}, 0, 0, false}};
    r.Next(Bit(PerfNumber::kGpuLoad));
    const auto second = [&](uint64_t a, uint64_t b) {
        r.world.now += 10'000'000;
        r.world.counters[0].busy += a;
        r.world.counters[1].busy += b;
        r.world.counters[2].busy += 9'000'000;
        r.world.busy += 5'000'000;
        return r.Next(kGamePerfNumbers);
    };
    second(3'000'000, 2'900'000);
    CHECK(r.world.sensors_of.LowPart == kRenderGpu.LowPart);
    CHECK(second(2'900'000, 3'000'000).gpu_load);
    CHECK(second(3'000'000, 2'900'000).gpu_load);
    CHECK_FALSE(second(100'000, 3'000'000).gpu_load);  // it moved: counted from here
    CHECK(second(100'000, 3'000'000).gpu_load);
}

TEST_CASE("numbers: an add-on that keeps asking still gets them, and lost frames alone need no game") {
    FeedRig rig;
    rig.world.counters = {{{kRenderGpu, 0}, 1, 0}};
    const auto game    = rig.feed.OpenGame(1, 4, L"game.exe");
    for (int i = 0; i < 400 && rig.Sent("one") < 3; ++i) {
        rig.feed.Set(1, "one", game, Bit(PerfNumber::kFps));
        Sleep(3);
    }
    CHECK(rig.Sent("one") >= 3);
    rig.world.refuses = true;  // also when each time it is refused the game
    for (int i = 0; i < 400 && rig.Sent("three") < 3; ++i) {
        rig.feed.Set(3, "three", rig.feed.OpenGame(9, 9, L"other.exe"), Bit(PerfNumber::kFps) | Bit(PerfNumber::kDropped));
        Sleep(3);
    }
    CHECK(rig.Sent("three") >= 3);
    rig.feed.Drop(3);
    rig.feed.Drop(1);
    const int opens = rig.world.opens;
    rig.feed.Set(2, "two", nullptr, Bit(PerfNumber::kDropped));
    REQUIRE(rig.SentSoon("two", 1));
    {
        std::lock_guard<std::mutex> lock(rig.mutex);
        CHECK(rig.sent.back().second.dropped == 3.0);
    }
    CHECK(rig.world.opens == opens);
}

TEST_CASE("numbers: a process opens before it has used a GPU, and not under another name") {
    const std::unique_ptr<PerfSource> source = MakeWindowsPerfSource();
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
    const std::unique_ptr<PerfSource>       source = MakeWindowsPerfSource();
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
