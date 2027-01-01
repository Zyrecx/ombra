// The supervisor without a GPU: a fake source and a fixture encoder behind its seams, every one of them
// set, so nothing here reaches a real device or display. Real encoders: pipeline_gpu_tests.cpp.

#include <doctest/doctest.h>

#include "support/fake_capture.h"
#include "support/fixture_encoder.h"

#include "ombra/encoder.h"
#include "ombra/ring.h"
#include "ombra/supervisor.h"
#include "ombra/util.h"

#ifdef _WIN32
#include <winrt/base.h>
#endif

#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace ombra::test {

namespace {

using namespace std::chrono_literals;

constexpr uint32_t kFps = 60;

template <class Pred>
bool WaitFor(Pred pred, std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (pred()) return true;
        std::this_thread::sleep_for(5ms);
    }
    return pred();
}

AdapterId MakeId(unsigned n) {
    AdapterId id{};
#ifdef _WIN32
    id.LowPart = n;
#else
    id.value = n;
#endif
    return id;
}

EncodeAdapter Adapter(EncoderBackend backend, unsigned id) {
    EncodeAdapter a;
    a.backend = backend;
    a.luid    = MakeId(id);
    return a;
}

AdapterFacts Facts(const EncodeAdapter& a, uint32_t vendor) {
    AdapterFacts f;
    f.luid      = a.luid;
    f.vendor_id = vendor;
    return f;
}

// What the encoders of one test share, across the generations that own them.
struct Encoders {
    std::atomic<int>  made{0};
    std::atomic<int>  faulted{0};      // encoders up to this number have faulted
    std::atomic<int>  closed{0};       // opened ones
    std::atomic<bool> leak{false};     // a faulted one leaks its session on Close
};

class RigEncoder final : public FixtureEncoder {
public:
    RigEncoder(Encoders& shared, std::string refusal = {})
        : shared_(shared), number_(++shared.made), refusal_(std::move(refusal)) {}
    bool Open(GpuDevice*, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, const EncoderOptions&) override { return TryIt(); }
    bool TryOpen(GpuDevice*, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, const EncoderOptions&) override { return TryIt(); }
    bool Faulted() const override { return shared_.faulted.load() >= number_; }
    std::string FaultCode() const override { return refusal_; }
    void Close() override {
        if (!open_) return;
        open_ = false;
        if (Faulted() && shared_.leak.load()) NoteEncoderLeaked();
        ++shared_.closed;
    }

private:
    bool TryIt() { return open_ = refusal_.empty(); }

    Encoders&         shared_;
    const int         number_;
    const std::string refusal_;
    bool              open_ = false;
};

const EncodeAdapter kAmd    = Adapter(EncoderBackend::Amf, 1);
const EncodeAdapter kNvidia = Adapter(EncoderBackend::Nvenc, 2);

struct Rig {
    struct Unit {
        int64_t qpc;
        bool    key;
    };

    Rig() : supervisor(kFps, 8000, 1, &ring, EncoderOptions{}) {
        ring.Init(16u << 20, 4u << 20);
        supervisor.SetCaptureFactory([this] {
            ++captures;
            auto source = std::make_unique<FakeSource>();
            source->Publish();
            return source;
        });
        supervisor.SetDisplayProbe([] { return true; });
        // No return check during a test: one that wants it calls this again.
        supervisor.SetAdapterResolver(
            [](const AdapterId* exclude, const AdapterId*) -> std::optional<EncodeAdapter> {
                return exclude && SameLuid(*exclude, kAmd.luid) ? kNvidia : kAmd;
            },
            600000ms);
        supervisor.SetAdapterLister([] {
            return std::vector<AdapterFacts>{Facts(kAmd, kVendorAmd), Facts(kNvidia, kVendorNvidia)};
        });
        supervisor.SetEncoderFactory([this](EncoderBackend) { return std::make_unique<RigEncoder>(encoders); });
        supervisor.SetRuntimeReplacedCheck([] { return false; });
        supervisor.SetHealthProbe([](const EncoderHealthRequest&, WakeEvent*) {
            return EncoderHealthResult{.verdict = HealthVerdict::kPassed};
        });
    }
    ~Rig() { supervisor.Stop(); }

    void Start(bool armed = true) {
        supervisor.Start(
            [this](const IVideoEncoder::AccessUnit& au, const Tick& tick) {
                ring.Append(au.data, au.size, tick.qpc, tick.index, au.is_keyframe);
                std::lock_guard<std::mutex> lock(mutex);
                units.push_back({tick.qpc, au.is_keyframe});
            },
            armed);
    }

    size_t Count() {
        std::lock_guard<std::mutex> lock(mutex);
        return units.size();
    }
    Unit At(size_t i) {
        std::lock_guard<std::mutex> lock(mutex);
        return units.at(i);
    }

    Encoders          encoders;
    std::atomic<int>  captures{0};
    std::mutex        mutex;
    std::vector<Unit> units;
    Ring              ring;
    PipelineSupervisor supervisor;  // last: its watchdog uses the rest
};

}  // namespace

TEST_CASE("supervisor: a build feeds the ring from a key frame on") {
    Rig rig;
    rig.Start();
    REQUIRE(WaitFor([&] { return rig.Count() > 30; }, 5000ms));
    CHECK(rig.At(0).key);
    CHECK(rig.encoders.made.load() == 1);
    CHECK(rig.supervisor.RebuildCount() == 0);
    CHECK(rig.supervisor.CurrentEncodeAdapter().backend == EncoderBackend::Amf);
    rig.supervisor.Stop();
    CHECK(rig.encoders.closed.load() == 1);
    const size_t stopped = rig.Count();
    std::this_thread::sleep_for(60ms);
    CHECK(rig.Count() == stopped);
}

TEST_CASE("supervisor: a faulted encoder is replaced and recording goes on behind a barrier") {
    Rig rig;
    rig.Start();
    REQUIRE(WaitFor([&] { return rig.Count() > 10; }, 5000ms));
    const size_t barriers = rig.ring.BarrierCount();
    rig.encoders.faulted = 1;
    REQUIRE(WaitFor([&] { return rig.supervisor.RebuildCount() == 1; }, 10000ms));
    CHECK(rig.encoders.closed.load() == 1);
    CHECK(rig.encoders.made.load() == 2);
    CHECK(rig.captures.load() == 2);
    const size_t rebuilt = rig.Count();
    CHECK(WaitFor([&] { return rig.Count() > rebuilt + 10; }, 5000ms));
    CHECK(rig.ring.BarrierCount() == barriers + 1);
    CHECK_FALSE(rig.supervisor.CurrentOutage());
}

TEST_CASE("supervisor: disarming closes the encoder, arming starts again on a key frame") {
    Rig rig;
    rig.Start();
    REQUIRE(WaitFor([&] { return rig.Count() > 10; }, 5000ms));
    const size_t barriers = rig.ring.BarrierCount();
    rig.supervisor.SetArmed(false);
    REQUIRE(WaitFor([&] { return rig.encoders.closed.load() == 1; }, 5000ms));
    const size_t disarmed = rig.Count();
    std::this_thread::sleep_for(300ms);
    CHECK(rig.Count() == disarmed);
    CHECK(rig.encoders.made.load() == 1);

    rig.supervisor.SetArmed(true);
    REQUIRE(WaitFor([&] { return rig.Count() > disarmed + 10; }, 5000ms));
    CHECK(rig.At(disarmed).key);
    CHECK(rig.encoders.made.load() == 2);
    CHECK(rig.ring.BarrierCount() == barriers + 1);
}

TEST_CASE("supervisor: Stop ends a health probe that is waiting on the GPU") {
    // Before the rig: its destructor joins the watchdog that calls the lambdas reading them.
    std::atomic<bool> entered{false}, told{false};
    Rig rig;
    rig.supervisor.SetHealthProbe([&](const EncoderHealthRequest& req, WakeEvent* stop) {
        CHECK(SameLuid(req.luid, kAmd.luid));
        entered = true;
        told    = stop && stop->Wait(20000);
        return EncoderHealthResult{.verdict = HealthVerdict::kStopped};
    });
    rig.encoders.leak = true;
    rig.Start();
    REQUIRE(WaitFor([&] { return rig.Count() > 10; }, 5000ms));
    rig.encoders.faulted = 1;
    REQUIRE(WaitFor([&] { return entered.load(); }, 10000ms));
    CHECK(rig.supervisor.HangGated());
    const auto at = std::chrono::steady_clock::now();
    rig.supervisor.Stop();
    CHECK(std::chrono::steady_clock::now() - at < 2000ms);
    CHECK(told.load());
    CHECK(rig.encoders.made.load() == 1);  // none opened on the hung GPU
}

#ifdef _WIN32
// A build that throws on the other GPU must not cost later builds their own try there.
TEST_CASE("supervisor: a throw on the other GPU leaves the next refusal its way to the other one") {
    // Before the rig: its destructor joins the watchdog that calls the lambdas reading them.
    std::atomic<bool> amd_refuses{true}, nvidia_refuses{false}, throw_once{true};
    Rig rig;
    rig.supervisor.SetEncoderFactory([&](EncoderBackend b) -> std::unique_ptr<IVideoEncoder> {
        if (b == EncoderBackend::Nvenc && throw_once.exchange(false)) throw winrt::hresult_error(E_FAIL);
        const bool refuses = (b == EncoderBackend::Amf && amd_refuses) || (b == EncoderBackend::Nvenc && nvidia_refuses);
        return std::make_unique<RigEncoder>(rig.encoders, refuses ? IVideoEncoder::kFaultNoEncoderOnGpu : "");
    });
    rig.Start();  // AMD refuses, NVIDIA throws; the watchdog then builds on NVIDIA
    REQUIRE(WaitFor([&] { return rig.Count() > 10; }, 10000ms));
    CHECK_FALSE(throw_once.load());
    REQUIRE(rig.supervisor.CurrentEncodeAdapter().backend == EncoderBackend::Nvenc);

    amd_refuses    = false;
    nvidia_refuses = true;
    const auto rebuilds  = rig.supervisor.RebuildCount();
    rig.encoders.faulted = rig.encoders.made.load();
    REQUIRE(WaitFor([&] { return rig.supervisor.RebuildCount() > rebuilds; }, 10000ms));
    CHECK(rig.supervisor.CurrentEncodeAdapter().backend == EncoderBackend::Amf);
}
#endif

}  // namespace ombra::test
