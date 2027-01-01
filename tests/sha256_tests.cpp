// SHA-256 of files and bytes (sha256.h). The wanted values: FIPS 180-2's examples, and NIST's for a million a's.
#include <doctest/doctest.h>

#include "ombra/files.h"
#include "ombra/sha256.h"
#include "ombra/util.h"
#include "support/test_env.h"

#include <string>

namespace ombra::test {

namespace {
constexpr char kAbc[]     = "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad";
constexpr char kNothing[] = "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855";
constexpr char kMillion[] = "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0";
}  // namespace

TEST_CASE("sha256: bytes") {
    CHECK(Sha256Hex("abc") == kAbc);
    CHECK(Sha256Hex({}) == kNothing);
    Sha256 pieces;
    pieces.Update("a", 1);
    pieces.Update(nullptr, 0);
    pieces.Update("bc", 2);
    CHECK(pieces.Finish() == kAbc);
}

TEST_CASE("sha256: a file") {
    const std::wstring path = TestOutputPath(L"sha256.bin");
    REQUIRE(EnsureParentDir(path));
    const auto write = [&](const std::string& text) {
        DiskFile file(path, DiskFile::Mode::kCreate);
        REQUIRE(file.Write(text.data(), text.size()));
    };
    CHECK(Sha256File(path).empty());  // none there
    write("abc");
    CHECK(Sha256File(path) == kAbc);
    write("");
    CHECK(Sha256File(path) == kNothing);
    write(std::string(1'000'000, 'a'));  // more than is read at once
    CHECK(Sha256File(path) == kMillion);

    DiskFile open(path, DiskFile::Mode::kRead);
    REQUIRE(open.SeekTo(10));
    CHECK(Sha256OfFile(open) == kMillion);
}

}  // namespace ombra::test
