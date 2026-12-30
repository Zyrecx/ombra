#include "support/hevc_fixture.h"

#include <doctest/doctest.h>

#include <filesystem>
#include <fstream>
#include <iterator>

namespace ombra::test {

namespace {

struct Nal {
    size_t begin = 0;  // first byte after the start code
    size_t end   = 0;
};

std::vector<Nal> SplitNals(const std::vector<uint8_t>& d) {
    std::vector<Nal> nals;
    auto find_start = [&](size_t from, size_t& code_len) -> size_t {
        for (size_t p = from; p + 3 <= d.size(); ++p) {
            if (d[p] == 0 && d[p + 1] == 0) {
                if (d[p + 2] == 1) { code_len = 3; return p; }
                if (p + 4 <= d.size() && d[p + 2] == 0 && d[p + 3] == 1) { code_len = 4; return p; }
            }
        }
        code_len = 0;
        return d.size();
    };
    size_t code_len = 0;
    size_t start = find_start(0, code_len);
    while (start < d.size()) {
        const size_t payload = start + code_len;
        size_t next_len = 0;
        const size_t next = find_start(payload, next_len);
        nals.push_back({payload, next});
        start = next;
        code_len = next_len;
    }
    return nals;
}

void AppendNal(std::vector<uint8_t>& out, const std::vector<uint8_t>& d, const Nal& n) {
    static constexpr uint8_t kStart[4] = {0, 0, 0, 1};
    out.insert(out.end(), kStart, kStart + 4);
    out.insert(out.end(), d.begin() + n.begin, d.begin() + n.end);
}

}  // namespace

bool LoadHevcFixture(const std::wstring& path, uint32_t width, uint32_t height, uint32_t fps,
                     HevcFixture& out, std::string& error) {
    std::ifstream in(std::filesystem::path(path), std::ios::binary);
    if (!in) {
        error = "cannot open fixture";
        return false;
    }
    const std::vector<uint8_t> data((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());

    out = {};
    out.width  = width;
    out.height = height;
    out.fps    = fps;

    std::vector<uint8_t> sets[3];  // VPS, SPS, PPS
    HevcFixture::Au current;
    bool have_current = false;
    for (const Nal& n : SplitNals(data)) {
        if (n.end - n.begin < 2) continue;
        const uint8_t type = (data[n.begin] >> 1) & 0x3F;  // nal_unit_type
        if (type == 35) {  // AUD starts a new access unit
            if (have_current && !current.annexb.empty()) out.aus.push_back(std::move(current));
            current = {};
            have_current = true;
            continue;
        }
        if (type >= 32 && type <= 34 && sets[type - 32].empty()) AppendNal(sets[type - 32], data, n);
        if (type == 19 || type == 20) current.idr = true;  // IDR_W_RADL, IDR_N_LP
        AppendNal(current.annexb, data, n);
        have_current = true;
    }
    if (have_current && !current.annexb.empty()) out.aus.push_back(std::move(current));

    for (const auto& s : sets) {
        if (s.empty()) {
            error = "fixture lacks a VPS, SPS or PPS";
            return false;
        }
        out.vps_sps_pps.insert(out.vps_sps_pps.end(), s.begin(), s.end());
    }
    if (out.aus.empty() || !out.aus.front().idr) {
        error = "first access unit is not an IDR";
        return false;
    }
    return true;
}

const HevcFixture& StandardHevcFixture() {
    static const HevcFixture fixture = [] {
        HevcFixture f;
        std::string error;
        const bool ok = LoadHevcFixture(std::wstring(OMBRA_TEST_FIXTURE_DIR) + L"/testsrc2_320x180_60fps_4s.hevc",
                                        320, 180, 60, f, error);
        REQUIRE_MESSAGE(ok, error);
        REQUIRE(f.aus.size() == 240);
        return f;
    }();
    return fixture;
}

}  // namespace ombra::test
