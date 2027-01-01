// Pictures add-ons hand over (addon_pictures.h).
#include <doctest/doctest.h>

#include "ombra/addon_path.h"
#include "ombra/addon_pictures.h"
#include "ombra/files.h"
#include "ombra/util.h"

#include <filesystem>

using namespace ombra;

namespace {

// A PNG as far as anyone looks before it is drawn; `n` makes each another one.
std::string Png(int n, size_t bytes = 40) {
    std::string s("\x89PNG\r\n\x1a\n\0\0\0\x0dIHDR\0\0\0\x08\0\0\0\x08", 24);
    s += std::to_string(n);
    s.resize(bytes, 'x');
    return s;
}

std::string Base64(const std::string& in) {
    static constexpr char kDigits[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string           out;
    for (size_t i = 0; i < in.size(); i += 3) {
        uint32_t bits = 0;
        for (size_t k = 0; k < 3; ++k) bits = bits << 8 | (i + k < in.size() ? static_cast<uint8_t>(in[i + k]) : 0u);
        for (size_t k = 0; k < 4; ++k) out += i + k > in.size() ? '=' : kDigits[bits >> (18 - 6 * k) & 63];
    }
    return out;
}

struct Rig {
    std::wstring  dir = PathText(std::filesystem::temp_directory_path() / ("ombra-pictures-" + std::to_string(OwnProcessId())));
    AddonPictures pictures{dir};
    std::string   error;
    ~Rig() { pictures.Clear(); }

    std::string Add(uint64_t run, const std::string& png, const std::string& used = {}) {
        error.clear();
        const auto picture = ReadGivenPicture(Base64(png), error);
        return picture ? pictures.Add(run, *picture, {used}, error).value_or("") : "";
    }
    bool There(const std::string& name) const { return std::filesystem::exists(GivenPicturePath(dir, name)); }
};

}  // namespace

TEST_CASE("base64: read whole or not at all") {
    CHECK(FromBase64("") == "");
    CHECK(FromBase64("YQ==") == "a");
    CHECK(FromBase64("YWI=") == "ab");
    CHECK(FromBase64("YWJj/+8=") == "abc\xff\xef");
    for (const std::string bad : {"YQ", "YQ=", "Y===", "YQ==YQ==", "Y Q=", "YQ=a", "====", "YWJ\n"}) {
        CAPTURE(bad);
        CHECK_FALSE(FromBase64(bad));
    }
}

TEST_CASE("add-on pictures: kept by their content, and gone with their run") {
    Rig               r;
    const std::string a = r.Add(1, Png(1)), b = r.Add(1, Png(2)), other = r.Add(2, Png(1));
    REQUIRE(!a.empty());
    CHECK(a != b);
    CHECK(a != other);
    CHECK(r.Add(1, Png(1)) == a);
    CHECK(std::filesystem::file_size(GivenPicturePath(r.dir, a)) == Png(1).size());
    CHECK(r.pictures.Has(1, a));
    CHECK_FALSE(r.pictures.Has(2, a));  // another run's
    r.pictures.Drop(1);
    CHECK_FALSE(r.There(a));
    CHECK_FALSE(r.pictures.Has(1, b));
    CHECK(r.There(other));
    r.pictures.Clear();
    CHECK_FALSE(std::filesystem::exists(r.dir));
}

TEST_CASE("add-on pictures: what isn't a small PNG is refused") {
    Rig r;
    CHECK(r.Add(1, "GIF89a").empty());
    CHECK(r.error == "\"image\" isn't a PNG or a JPEG");
    CHECK_FALSE(r.Add(1, Png(1, kGivenPictureMaxBytes)).empty());
    CHECK(r.Add(1, Png(1, kGivenPictureMaxBytes + 1)).empty());
    CHECK(r.error == "\"image\" is over 45 KB");
    CHECK_FALSE(ReadGivenPicture("no", r.error));
    CHECK(r.error == "\"image\" must be a PNG or JPEG file in base64");
}

TEST_CASE("add-on pictures: a JPEG is judged by its frame header") {
    const std::string start("\xff\xd8\xff\xe0\x00\x06" "JFIF", 10);
    const auto        frame = [](char marker, int w, int h) {
        return std::string("\xff") + marker + std::string("\x00\x0b\x08", 3) + static_cast<char>(h >> 8) + static_cast<char>(h) + static_cast<char>(w >> 8) +
               static_cast<char>(w) + std::string("\x01\x01\x11\x00", 4);
    };
    std::string error;
    for (const char marker : {'\xc0', '\xc1', '\xc2'}) CHECK(CheckGivenPicture(start + frame(marker, 256, 200), error));
    CHECK(CheckGivenPicture(start + "\xff" + frame('\xc0', 1024, 1), error));  // a padding byte
    CHECK_FALSE(CheckGivenPicture(start + frame('\xc0', 1025, 1), error));
    CHECK(error == "\"image\" is over 1024 pixels a side");
    CHECK_FALSE(CheckGivenPicture(start + frame('\xc0', 1, 1025), error));
    const std::string good = start + frame('\xc0', 8, 8);
    for (const std::string& bad : {start, start + frame('\xc0', 0, 8), start + frame('\xc3', 8, 8), good.substr(0, 17), good.substr(0, 1), good.substr(2),
                                   start + std::string("\xff\xda\x00\x02", 4) + frame('\xc0', 8, 8), start + std::string("\xff\xe1\x00\x00", 4) + frame('\xc0', 8, 8),
                                   start + std::string("\xff\xe1\xff\xff", 4)}) {
        CAPTURE(bad.size());
        CHECK_FALSE(CheckGivenPicture(bad, error));
        CHECK(error == "\"image\" isn't a PNG or a JPEG");
    }
}

TEST_CASE("add-on pictures: the oldest goes past the limit, not one a panel shows") {
    Rig               r;
    const std::string first = r.Add(1, Png(0)), second = r.Add(1, Png(1)), others = r.Add(2, Png(0));
    for (size_t i = 2; i < kGivenPicturesMax; ++i) REQUIRE(!r.Add(1, Png(static_cast<int>(i))).empty());
    CHECK(r.There(first));
    CHECK_FALSE(r.Add(1, Png(1000), first).empty());
    CHECK(r.There(first));
    CHECK_FALSE(r.There(second));
    CHECK(r.There(others));
}
