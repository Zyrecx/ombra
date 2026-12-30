#include "ombra-ui/drives.h"

#include <doctest/doctest.h>

using namespace ombra_ui;

namespace {
constexpr uint64_t kGB = 1ull << 30;
}

TEST_CASE("drives: a disk replay goes on a hard drive with twice the room, else where most is free") {
    const Drive  ssd{L"ssd", 500 * kGB, false}, small_ssd{L"small", 50 * kGB, false};
    const Drive  hdd{L"hdd", 100 * kGB, true}, unsaid{L"unsaid", 90 * kGB, std::nullopt};
    std::wstring why;

    CHECK(SuggestRingFile({{ssd, hdd}}, 20 * kGB, &why) == L"hdd");
    CHECK(why == L"A hard drive, with the most room.");
    CHECK(SuggestRingFile({{ssd, hdd}}, 50 * kGB, &why) == L"ssd");  // exactly twice isn't enough
    CHECK(why == L"Most free space.");
    CHECK(SuggestRingFile({{small_ssd, ssd}}, kGB, &why) == L"ssd");
    CHECK(why == L"Most free space. All your drives are SSDs.");
    CHECK(SuggestRingFile({{ssd}}, kGB, &why) == L"ssd");
    CHECK(why == L"Your only drive, an SSD.");
    CHECK(SuggestRingFile({{}}, kGB, nullptr).empty());
    CHECK(SuggestRingFile({{{L"full", 0, false}}}, kGB, nullptr).empty());
}

TEST_CASE("drives: the reason claims nothing about a drive that didn't say what it is, or can't take the file") {
    std::wstring why;
    CHECK(SuggestRingFile({{{L"a", kGB, std::nullopt}}}, 1, &why) == L"a");
    CHECK(why == L"Most free space.");
    CHECK(SuggestRingFile({{{L"a", kGB, false}, {L"b", 2 * kGB, std::nullopt}}}, 1, &why) == L"b");
    CHECK(why == L"Most free space.");
    CHECK(SuggestRingFile({{{L"a", kGB, false}}, true}, 1, &why) == L"a");
    CHECK(why == L"Most free space.");
}

TEST_CASE("drives: this PC has one that takes the file, and says how much is free") {
    const DriveList list = ListDrives();
    REQUIRE_FALSE(list.drives.empty());
    std::wstring why;
    CHECK(SuggestRingFile(list, 1, &why).ends_with(L"ring.dat"));
    CHECK_FALSE(why.empty());
    for (const Drive& d : list.drives) CHECK(FreeSpaceText(d.ring_file.substr(0, d.ring_file.find_last_of(L"\\/"))).find(L" free") != std::wstring::npos);
    CHECK(FreeSpaceText(L"no-such-folder").empty());
}
