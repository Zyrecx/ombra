// The Linux frame source on a PipeWire daemon of its own, with Mesa's software GPU.
#include "ombra/pipewire_capture_linux.h"

#include "support/pipewire_linux.h"

#include <doctest/doctest.h>

#include <chrono>
#include <functional>
#include <thread>

using namespace ombra;
using namespace ombra::test;

namespace {

bool Within5s(const std::function<bool()>& met) {
    for (const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(5); std::chrono::steady_clock::now() < end;) {
        if (met()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return false;
}

PipeWireCapture::Connect To(const TestPipeWire& daemon, uint32_t node) {
    return [&daemon, node](bool, const CaptureTarget&) { return PipeWireCapture::Remote{daemon.Connect(), node, {}, false}; };
}

uint32_t Pixel(PipeWireCapture& capture, uint32_t x, uint32_t y) {
    const auto           claim = capture.ClaimSlotForEncoding();
    std::vector<uint8_t> bgra;
    uint32_t             pitch = 0;
    capture.ReadSlotRegionBGRA(claim.slot, x, y, 1, 1, bgra, pitch);
    capture.ReleaseEncodingSlot();
    return bgra.size() == 4 ? bgra[0] | bgra[1] << 8 | bgra[2] << 16 : 0xDEAD0000u;
}

// Every pixel but the first, which is white.
bool Shows(PipeWireCapture& capture, uint32_t colour) {
    return Within5s([&] { return capture.HasFrame() && Pixel(capture, capture.Width() - 1, capture.Height() - 1) == colour; });
}

}  // namespace

#define OMBRA_TEST_PIPEWIRE(name)                       \
    TestPipeWire name;                                  \
    if (!name.Running()) {                              \
        MESSAGE("skipped: PipeWire isn't installed");   \
        return;                                         \
    }

TEST_CASE("pipewire capture: a still desktop's one picture arrives, and each new one after it") {
    OMBRA_TEST_PIPEWIRE(daemon)
    PictureSource desktop(daemon, 322, 181);
    desktop.Show(0x00102030);
    PipeWireCapture capture(To(daemon, desktop.Node()));
    REQUIRE_MESSAGE(capture.TryOpen(true, {}, {}), capture.FaultReason());
    CHECK(capture.Width() == 322);
    CHECK(capture.Height() == 180);  // even
    capture.StartCapture();
    CHECK(Shows(capture, 0x00102030));
    CHECK(Pixel(capture, 0, 0) == 0x00FFFFFF);  // the top row is the first
    CHECK(Pixel(capture, 0, 179) == 0x00102030);

    const uint64_t before = capture.ClaimSlotForEncoding().frame;
    capture.ReleaseEncodingSlot();
    desktop.SendEmpty();
    desktop.Show(0x00A0B0C0);
    CHECK(Shows(capture, 0x00A0B0C0));
    CHECK(capture.ClaimSlotForEncoding().frame > before);
    CHECK(capture.IsHealthy());
}

TEST_CASE("pipewire capture: the slot being encoded keeps its picture") {
    OMBRA_TEST_PIPEWIRE(daemon)
    PictureSource desktop(daemon, 320, 180);
    desktop.Show(0x00000011);
    PipeWireCapture capture(To(daemon, desktop.Node()));
    REQUIRE_MESSAGE(capture.TryOpen(true, {}, {}), capture.FaultReason());
    REQUIRE(Shows(capture, 0x00000011));
    const auto claimed = capture.ClaimSlotForEncoding();
    const auto shown   = [&] {
        std::vector<uint8_t> bgra;
        uint32_t             pitch = 0;
        capture.ReadSlotRegionBGRA(claimed.slot, 9, 9, 1, 1, bgra, pitch);
        return bgra.empty() ? 0 : bgra[0];
    };
    for (uint32_t colour = 0x20; colour < 0x25; ++colour) {
        desktop.Show(colour);
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        CHECK(shown() == 0x11);
    }
    capture.ReleaseEncodingSlot();
    CHECK(Shows(capture, 0x24));
}

TEST_CASE("pipewire capture: a new size is reported, and its picture is there after Recreate") {
    OMBRA_TEST_PIPEWIRE(daemon)
    PictureSource desktop(daemon, 320, 180);
    desktop.Show(0x00000011);
    PipeWireCapture capture(To(daemon, desktop.Node()));
    REQUIRE_MESSAGE(capture.TryOpen(true, {}, {}), capture.FaultReason());
    REQUIRE(Shows(capture, 0x00000011));
    desktop.Resize(400, 240, 0x00332211);
    REQUIRE(Within5s([&] { return capture.SizeChanged(); }));
    CHECK(capture.PendingWidth() == 400);
    CHECK(capture.PendingHeight() == 240);
    CHECK(capture.Width() == 320);
    REQUIRE(capture.Recreate(400, 240));
    CHECK(capture.HasFrame());  // no further picture comes
    CHECK(Pixel(capture, 399, 239) == 0x00332211);
    CHECK_FALSE(capture.SizeChanged());

    // Back to the old size just before a Recreate for another: the picture isn't lost, and its size is reported.
    REQUIRE(capture.Recreate(200, 100));
    CHECK_FALSE(capture.HasFrame());
    REQUIRE(capture.SizeChanged());
    CHECK(capture.PendingWidth() == 400);
    REQUIRE(capture.Recreate(400, 240));
    CHECK(capture.HasFrame());
    CHECK(Pixel(capture, 399, 239) == 0x00332211);
}

TEST_CASE("pipewire capture: a turned monitor is recorded upright") {
    OMBRA_TEST_PIPEWIRE(daemon)
    PictureSource desktop(daemon, 320, 180);
    desktop.Show(0x00112233);
    struct Case {
        uint32_t turn, w, h, x, y;  // the size it then has, and where the desktop's first pixel goes
    };
    for (const Case c : {Case{1, 180, 320, 179, 0}, Case{2, 320, 180, 319, 179}, Case{3, 180, 320, 0, 319}, Case{4, 320, 180, 319, 0},
                         Case{5, 180, 320, 0, 0}, Case{6, 320, 180, 0, 179}, Case{7, 180, 320, 179, 319}}) {
        CAPTURE(c.turn);
        desktop.Place(c.turn, 0, 0, 0, 0);
        PipeWireCapture capture(To(daemon, desktop.Node()));
        REQUIRE_MESSAGE(capture.TryOpen(true, {}, {}), capture.FaultReason());
        REQUIRE(Within5s([&] { return capture.HasFrame(); }));
        CHECK(capture.Width() == c.w);
        CHECK(capture.Height() == c.h);
        CHECK_FALSE(capture.SizeChanged());
        CHECK(Pixel(capture, c.x, c.y) == 0x00FFFFFF);
        CHECK(Pixel(capture, c.w / 2, c.h / 2) == 0x00112233);
    }
}

TEST_CASE("pipewire capture: only the part that is the picture is recorded") {
    OMBRA_TEST_PIPEWIRE(daemon)
    PictureSource desktop(daemon, 320, 180);
    desktop.Show(0x00112233);
    desktop.Place(0, 0, 0, 100, 50);
    PipeWireCapture capture(To(daemon, desktop.Node()));
    REQUIRE_MESSAGE(capture.TryOpen(true, {}, {}), capture.FaultReason());
    CHECK(Shows(capture, 0x00112233));
    CHECK(capture.Width() == 100);
    CHECK(capture.Height() == 50);
    CHECK(Pixel(capture, 0, 0) == 0x00FFFFFF);
    desktop.Place(0, 20, 10, 100, 50);
    CHECK(Within5s([&] { return Pixel(capture, 0, 0) == 0x00112233; }));
}

TEST_CASE("pipewire capture: another source on the same stream gets the picture again") {
    OMBRA_TEST_PIPEWIRE(daemon)
    PictureSource desktop(daemon, 320, 180);
    desktop.Show(0x00445566);
    for (int i = 0; i < 3; ++i) {
        PipeWireCapture capture(To(daemon, desktop.Node()));
        REQUIRE_MESSAGE(capture.TryOpen(true, {}, {}), capture.FaultReason());
        CHECK(Shows(capture, 0x00445566));
    }
}

TEST_CASE("pipewire capture: a stream that ends is a fault, with its reason") {
    OMBRA_TEST_PIPEWIRE(daemon)
    auto            desktop = std::make_unique<PictureSource>(daemon, 320, 180);
    PipeWireCapture capture(To(daemon, desktop->Node()));
    REQUIRE_MESSAGE(capture.TryOpen(true, {}, {}), capture.FaultReason());
    SUBCASE("the desktop ends it") { desktop = nullptr; }
    SUBCASE("PipeWire stops") { daemon.Stop(); }
    CHECK(Within5s([&] { return !capture.IsHealthy(); }));
    MESSAGE(capture.HealthIssue());
}

TEST_CASE("pipewire capture: what can't be opened says why, without a wait") {
    OMBRA_TEST_PIPEWIRE(daemon)
    const auto started = std::chrono::steady_clock::now();
    PipeWireCapture missing(To(daemon, 4242));
    CHECK_FALSE(missing.TryOpen(true, {}, {}));
    CHECK(missing.FaultReason() == "the desktop's stream isn't there");
    PipeWireCapture waiting([](bool, const CaptureTarget&) { return PipeWireCapture::Remote{-1, 0, "the dialog is open", true}; });
    CHECK_FALSE(waiting.TryOpen(true, {}, {}));
    CHECK(waiting.WaitingForDisplay());
    CHECK(waiting.FaultReason() == "the dialog is open");
    CHECK(std::chrono::steady_clock::now() - started < std::chrono::seconds(4));
}

TEST_CASE("pipewire capture: a changed cursor setting asks for another stream") {
    OMBRA_TEST_PIPEWIRE(daemon)
    PictureSource   desktop(daemon, 320, 180);
    PipeWireCapture capture(To(daemon, desktop.Node()));
    REQUIRE_MESSAGE(capture.TryOpen(true, {}, {}), capture.FaultReason());
    capture.SetCursorCaptureEnabled(true);
    CHECK(capture.IsHealthy());
    capture.SetCursorCaptureEnabled(false);
    CHECK_FALSE(capture.IsHealthy());
}
