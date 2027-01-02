// A picture of noise and the BT.709 limited NV12 it must become, computed here: what both systems'
// converters are checked against.
#pragma once

#include <doctest/doctest.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <vector>

namespace ombra::test {

// Neither side is a multiple of 16, so a texture with padding has it right and below.
inline constexpr uint32_t kWidth = 310, kHeight = 180, kAlignedW = 320, kAlignedH = 192;

struct Planes {
    std::vector<uint8_t> y, uv;  // tightly packed, kWidth bytes a row
};

// Noise: every channel changes from pixel to pixel, so a shifted or swapped read can't match.
inline std::vector<uint8_t> Pattern() {
    std::vector<uint8_t> px(size_t(kWidth) * kHeight * 4);
    uint32_t             seed = 12345;
    for (size_t i = 0; i < px.size(); ++i) {
        seed  = seed * 1664525 + 1013904223;
        px[i] = i % 4 == 3 ? uint8_t{255} : static_cast<uint8_t>(seed >> 24);
    }
    return px;
}

inline Planes Expected(const std::vector<uint8_t>& px) {
    Planes     p;
    const auto channel = [&](uint32_t x, uint32_t y, int c) { return px[(size_t(y) * kWidth + x) * 4 + c] / 255.0; };
    const auto luma    = [](double r, double g, double b) { return 0.2126 * r + 0.7152 * g + 0.0722 * b; };
    for (uint32_t y = 0; y < kHeight; ++y)
        for (uint32_t x = 0; x < kWidth; ++x)
            p.y.push_back(static_cast<uint8_t>(
                std::lround(16 + 219 * luma(channel(x, y, 2), channel(x, y, 1), channel(x, y, 0)))));
    for (uint32_t y = 0; y < kHeight; y += 2)
        for (uint32_t x = 0; x < kWidth; x += 2) {
            double bgr[3]{};
            for (int c = 0; c < 3; ++c)
                for (uint32_t i = 0; i < 4; ++i) bgr[c] += channel(x + (i & 1), y + (i >> 1), c) / 4;
            const double l = luma(bgr[2], bgr[1], bgr[0]);
            p.uv.push_back(static_cast<uint8_t>(std::lround(128 + 224 * (bgr[0] - l) / 1.8556)));
            p.uv.push_back(static_cast<uint8_t>(std::lround(128 + 224 * (bgr[2] - l) / 1.5748)));
        }
    return p;
}

inline int WorstDifference(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b) {
    REQUIRE(a.size() == b.size());
    int worst = 0;
    for (size_t i = 0; i < a.size(); ++i) worst = (std::max)(worst, std::abs(int(a[i]) - int(b[i])));
    return worst;
}

}  // namespace ombra::test
