// The GPU layer on Mesa's software GPU: the shaders against values computed here, and a context that
// several threads share.

#include <doctest/doctest.h>

#include "support/nv12_pattern.h"

#include "ombra/frame_scaler.h"
#include "ombra/gpu_linux.h"
#include "ombra/nv12_readback.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace ombra::test {

namespace {

std::shared_ptr<GpuDevice> SoftwareGpu() {
    std::string error;
    auto        device = GpuDevice::Open({}, error);
    REQUIRE_MESSAGE(device, error);
    return device;
}

std::shared_ptr<GpuTexture> Picture(GpuDevice& device, uint32_t w, uint32_t h, const void* bgra) {
    std::string error;
    auto        texture = GpuTexture::Create(device, GL_RGBA8, w, h, error, bgra);
    REQUIRE_MESSAGE(texture, error);
    return texture;
}

// Each output pixel is the mean of the source area it covers.
std::vector<uint8_t> AreaFilter(const std::vector<uint8_t>& src, uint32_t sw, uint32_t sh, uint32_t dw, uint32_t dh) {
    std::vector<uint8_t> out;
    const double         rx = double(sw) / dw, ry = double(sh) / dh;
    for (uint32_t y = 0; y < dh; ++y)
        for (uint32_t x = 0; x < dw; ++x)
            for (uint32_t c = 0; c < 4; ++c) {
                double sum = 0;
                for (uint32_t sy = 0; sy < sh; ++sy) {
                    const double h = (std::min)(ry * (y + 1), sy + 1.0) - (std::max)(ry * y, double(sy));
                    if (h <= 0) continue;
                    for (uint32_t sx = 0; sx < sw; ++sx) {
                        const double w = (std::min)(rx * (x + 1), sx + 1.0) - (std::max)(rx * x, double(sx));
                        if (w > 0) sum += w * h * src[(size_t(sy) * sw + sx) * 4 + c];
                    }
                }
                out.push_back(static_cast<uint8_t>(std::lround(sum / (rx * ry))));
            }
    return out;
}

}  // namespace

TEST_CASE("linux gpu: a picture comes back as it went in, whole and in part") {
    const auto                 device = SoftwareGpu();
    const std::vector<uint8_t> px     = Pattern();
    const auto                 texture = Picture(*device, kWidth, kHeight, px.data());
    std::string                error;
    std::vector<uint8_t>       back(px.size());
    REQUIRE_MESSAGE(texture->ReadPixels(0, 0, kWidth, kHeight, back.data(), error), error);
    CHECK(back == px);

    std::vector<uint8_t> part(3 * 2 * 4), want;
    REQUIRE_MESSAGE(texture->ReadPixels(7, 5, 3, 2, part.data(), error), error);
    for (uint32_t y = 5; y < 7; ++y) {
        const auto row = px.begin() + (size_t(y) * kWidth + 7) * 4;
        want.insert(want.end(), row, row + 3 * 4);
    }
    CHECK(part == want);
}

TEST_CASE("linux gpu: NV12 for the CPU encoder has the BT.709 limited values") {
    const auto                 device = SoftwareGpu();
    const std::vector<uint8_t> px     = Pattern();
    const auto                 source = Picture(*device, kWidth, kHeight, px.data());
    Nv12Readback               readback;
    std::string                error;
    REQUIRE_MESSAGE(readback.Open(device.get(), kWidth, kHeight, error), error);
    REQUIRE_MESSAGE(readback.AddSlot(source.get(), error), error);
    Nv12Readback::Planes planes;
    REQUIRE_MESSAGE(readback.Map(0, planes, error), error);
    Planes got;
    for (uint32_t y = 0; y < kHeight; ++y) {
        const uint8_t* const row = planes.luma + size_t(y) * planes.luma_pitch;
        got.y.insert(got.y.end(), row, row + kWidth);
    }
    for (uint32_t y = 0; y < kHeight / 2; ++y) {
        const uint8_t* const row = planes.chroma + size_t(y) * planes.chroma_pitch;
        got.uv.insert(got.uv.end(), row, row + kWidth);
    }
    readback.Unmap();
    const Planes want = Expected(px);
    CHECK(WorstDifference(got.y, want.y) <= 1);
    CHECK(WorstDifference(got.uv, want.uv) <= 1);
}

TEST_CASE("linux gpu: the scaler averages the area each pixel covers") {
    const auto                 device = SoftwareGpu();
    const std::vector<uint8_t> px     = Pattern();
    const auto                 source = Picture(*device, kWidth, kHeight, px.data());
    struct Size { uint32_t w, h; };
    for (const Size size : {Size{kWidth / 2, kHeight / 2}, Size{208, 120}}) {
        CAPTURE(size.w);
        FrameScaler scaler;
        std::string error;
        REQUIRE_MESSAGE(scaler.Open(device.get(), {source.get()}, kWidth, kHeight, size.w, size.h, error), error);
        scaler.Scale(0);
        std::vector<uint8_t> got(size_t(size.w) * size.h * 4);
        REQUIRE_MESSAGE(scaler.Output()->ReadPixels(0, 0, size.w, size.h, got.data(), error), error);
        CHECK(WorstDifference(got, AreaFilter(px, kWidth, kHeight, size.w, size.h)) <= 1);
    }
}

TEST_CASE("linux gpu: threads take turns on one device, and what is made in it may outlive its owner") {
    auto                        device  = SoftwareGpu();
    std::shared_ptr<GpuTexture> texture = Picture(*device, 64, 64, nullptr);
    const std::shared_ptr<GpuTexture> own[2]{Picture(*device, 64, 64, nullptr), Picture(*device, 64, 64, nullptr)};
    int                         wrong[2]{};
    const auto                  paint = [&](int which, float level) {
        const float rgba[4]{level, level, level, 1.0f};
        for (int i = 0; i < 200; ++i) {
            const GpuUse use(*device);  // the two calls below take it again
            uint8_t      px[4]{};
            std::string  error;
            own[which]->Clear(rgba);
            if (!own[which]->ReadPixels(63, 63, 1, 1, px, error) || px[0] != std::lround(level * 255)) ++wrong[which];
        }
    };
    std::thread a(paint, 0, 0.2f), b(paint, 1, 0.8f);
    a.join();
    b.join();
    CHECK(wrong[0] == 0);
    CHECK(wrong[1] == 0);
    CHECK_FALSE(device->Lost());

    device.reset();
    uint8_t     px[4]{};
    std::string error;
    const float white[4]{1.0f, 1.0f, 1.0f, 1.0f};
    texture->Clear(white);
    CHECK_MESSAGE(texture->ReadPixels(0, 0, 1, 1, px, error), error);
    CHECK(px[2] == 255);
}

TEST_CASE("linux gpu: a GPU that isn't there is refused with a reason") {
    std::string error;
    CHECK_FALSE(GpuDevice::Open(AdapterId{~uint64_t{0}}, error));
    CHECK_FALSE(error.empty());
}

}  // namespace ombra::test
