// The ring's mapped file on Windows when its drive goes away.
#include <doctest/doctest.h>

#include "support/test_env.h"

#include "ombra/ring.h"

#include <windows.h>

#include <cstdint>
#include <string>
#include <vector>

namespace ombra::test {

namespace {

// Rewrites an access violation at `page` into the code a removed drive raises, so the real __try in
// FileArena runs on a real fault. Proves the handler; only pulling a real drive proves Windows raises
// this code.
void*  g_fault_page = nullptr;
LONG CALLBACK FaultAsInPageError(EXCEPTION_POINTERS* info) {
    auto* record = info->ExceptionRecord;
    if (record->ExceptionCode == EXCEPTION_ACCESS_VIOLATION &&
        record->ExceptionInformation[1] >= reinterpret_cast<ULONG_PTR>(g_fault_page) &&
        record->ExceptionInformation[1] < reinterpret_cast<ULONG_PTR>(g_fault_page) + 4096) {
        record->ExceptionCode = EXCEPTION_IN_PAGE_ERROR;
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

}  // namespace

TEST_CASE("ring: a failed page-in on a real mapped file doesn't kill the process") {
    const std::wstring path = TestOutputPath(L"page-fault.ringtest.dat");
    Ring ring;
    REQUIRE(ring.Init(1u << 19, 1u << 18, path));
    CHECK_FALSE(ring.TakeStorageLost());
    const std::vector<uint8_t> au(1000, 7);
    for (int i = 0; i < 5; ++i) ring.Append(au.data(), au.size(), 1000 + i, static_cast<uint64_t>(i), i == 0);

    void* page = VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    REQUIRE(page);
    DWORD old_protect = 0;
    REQUIRE(VirtualProtect(page, 4096, PAGE_NOACCESS, &old_protect));
    g_fault_page = page;
    void* handler = AddVectoredExceptionHandler(1, FaultAsInPageError);
    REQUIRE(handler);
    ring.Append(static_cast<const uint8_t*>(page), 1000, 1005, 5, false);
    RemoveVectoredExceptionHandler(handler);
    VirtualFree(page, 0, MEM_RELEASE);

    CHECK(ring.TakeStorageLost());
    CHECK(ring.LiveBytes() == 0);
    ring.Append(au.data(), au.size(), 1010, 10, true);
    auto pinned = ring.Pin(0);
    REQUIRE(pinned.size() == 1);
    std::vector<uint8_t> out;
    REQUIRE(pinned.ReadInto(pinned[0], out));
    CHECK(out == au);
    pinned.Unpin();
    ring.Init(1u << 19, 1u << 18);  // lets go of nothing on disk: TakeStorageLost closed the file
    DeleteFileW(path.c_str());
}

}  // namespace ombra::test
