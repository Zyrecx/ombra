// The ring's file on Linux: its space taken up front, and what a disk that refuses does to the ring.
#include <doctest/doctest.h>

#include "support/test_env.h"

#include "ombra/files.h"
#include "ombra/ring.h"
#include "ombra/util.h"

#include <csignal>
#include <cstdint>
#include <string>
#include <vector>

#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>

namespace ombra::test {

namespace {

const std::vector<uint8_t> kAu(1000, 7);

void Append(Ring& ring, int i, bool keyframe) {
    ring.Append(kAu.data(), kAu.size(), 1000 + i, static_cast<uint64_t>(i), keyframe);
}

void CheckGoesOnInRam(Ring& ring) {
    Append(ring, 10, true);
    auto pinned = ring.Pin(0);
    REQUIRE(pinned.size() == 1);
    std::vector<uint8_t> out;
    REQUIRE(pinned.ReadInto(pinned[0], out));
    CHECK(out == kAu);
}

}  // namespace

TEST_CASE("ring file: takes its space at once, and only its owner may read it") {
    const std::wstring path = TestOutputPath(L"space.ringtest.dat");
    std::string        error;
    const auto         arena = CreateFileArena(path, 8u << 20, &error);
    REQUIRE_MESSAGE(arena, error);
    struct stat st{};
    REQUIRE(stat(NarrowUtf8(path).c_str(), &st) == 0);
    CHECK(st.st_size == 8 << 20);
    CHECK(static_cast<int64_t>(st.st_blocks) * 512 >= 8 << 20);
    CHECK((st.st_mode & 0777) == 0600);
}

TEST_CASE("ring file: a file from before is made private too") {
    const std::wstring path = TestOutputPath(L"before.ringtest.dat");
    DiskFile(path, DiskFile::Mode::kCreate);
    REQUIRE(chmod(NarrowUtf8(path).c_str(), 0644) == 0);
    std::string error;
    const auto  arena = CreateFileArena(path, 1u << 20, &error);
    REQUIRE_MESSAGE(arena, error);
    struct stat st{};
    REQUIRE(stat(NarrowUtf8(path).c_str(), &st) == 0);
    CHECK((st.st_mode & 0777) == 0600);
}

TEST_CASE("ring file: one another ring records into is left alone") {
    const std::wstring path = TestOutputPath(L"shared.ringtest.dat");
    std::string        error;
    const auto         first = CreateFileArena(path, 1u << 20, &error);
    REQUIRE_MESSAGE(first, error);
    REQUIRE(first->Write(0, kAu.data(), kAu.size()));
    CHECK_FALSE(CreateFileArena(path, 1u << 20, &error));
    CHECK_FALSE(error.empty());
    CHECK(LookAtFile(path));
    std::vector<uint8_t> out;
    REQUIRE(first->ReadInto(0, kAu.size(), out));
    CHECK(out == kAu);
}

TEST_CASE("ring file: one that doesn't fit says so and leaves nothing behind") {
    const std::wstring path = TestOutputPath(L"too-big.ringtest.dat");
    std::string        error;
    CHECK_FALSE(CreateFileArena(path, size_t{1} << 60, &error));
    CHECK_FALSE(error.empty());
    CHECK_FALSE(LookAtFile(path));
}

TEST_CASE("ring file: a write the disk refuses moves the ring to RAM") {
    Ring ring;
    REQUIRE(ring.Init(1u << 19, 1u << 18, TestOutputPath(L"refused.ringtest.dat")));
    for (int i = 0; i < 5; ++i) Append(ring, i, i == 0);

    rlimit was{};
    REQUIRE(getrlimit(RLIMIT_FSIZE, &was) == 0);
    const auto handler = std::signal(SIGXFSZ, SIG_IGN);
    rlimit none = was;
    none.rlim_cur = 0;
    REQUIRE(setrlimit(RLIMIT_FSIZE, &none) == 0);
    Append(ring, 5, false);
    setrlimit(RLIMIT_FSIZE, &was);
    std::signal(SIGXFSZ, handler);

    CHECK(ring.TakeStorageLost());
    CHECK(ring.LiveBytes() == 0);
    CheckGoesOnInRam(ring);
}

TEST_CASE("ring file: footage that can't be read back fails that save, and the ring moves to RAM") {
    const std::wstring path = TestOutputPath(L"gone.ringtest.dat");
    Ring ring;
    REQUIRE(ring.Init(1u << 19, 1u << 18, path));
    for (int i = 0; i < 5; ++i) Append(ring, i, i == 0);
    auto pinned = ring.Pin(0);
    REQUIRE(pinned.size() == 5);
    REQUIRE(truncate(NarrowUtf8(path).c_str(), 0) == 0);  // a mapped page would raise SIGBUS here
    std::vector<uint8_t> out;
    CHECK_FALSE(pinned.ReadInto(pinned[2], out));
    pinned.Unpin();

    Append(ring, 6, false);
    CHECK(ring.TakeStorageLost());
    CHECK(ring.LiveBytes() == 0);
    CheckGoesOnInRam(ring);
}

}  // namespace ombra::test
