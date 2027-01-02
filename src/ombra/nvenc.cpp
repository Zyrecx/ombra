#include "ombra/nvenc.h"

#include "ombra/nvenc_feed.h"

#include <algorithm>
#include <atomic>
#include <charconv>

namespace ombra {

namespace {

std::atomic<uint32_t> g_max_api_for_test{0};

// OMBRA_NVENC_MAX_API="major.minor", read once; 0 when unset or malformed.
uint32_t MaxApiFromEnvironment() {
    const std::string text  = NvencMaxApiVariable();
    const size_t      start = std::min(text.find_first_not_of(' '), text.size());
    const char* const end   = text.data() + text.size();
    uint32_t          major = 0, minor = 0;
    const auto        a     = std::from_chars(text.data() + start, end, major);
    if (a.ec != std::errc{} || a.ptr == end || *a.ptr != '.') return 0;
    const auto b = std::from_chars(a.ptr + 1, end, minor);
    if (b.ec != std::errc{} || major > 0xFFFFFFF || minor > 0xF) return 0;
    return (major << 4) | minor;
}

// The export read before a copy is picked, so without either header: NVENCSTATUS is an int-sized enum
// whose NV_ENC_SUCCESS is 0, and NVENCAPI means nothing in 64-bit code.
using GetMaxVer_t           = int (*)(uint32_t*);
constexpr int kNvEncSuccess = 0;

}  // namespace

uint32_t NvencReportedMaxApi(void*& library) {
    library = LoadNvencLibrary();
    if (!library) return 0;
    auto     get_max = reinterpret_cast<GetMaxVer_t>(NvencSymbol(library, "NvEncodeAPIGetMaxSupportedVersion"));
    uint32_t max     = 0;
    if (!get_max || get_max(&max) != kNvEncSuccess) return 0;
    return max;
}

NvencApi NvencApiFor(uint32_t driver_max) {
    if (driver_max >= kNvencApi13_0) return NvencApi::V13_0;
    if (driver_max >= kNvencApi11_1) return NvencApi::V11_1;
    return NvencApi::TooOld;
}

void SetNvencMaxApiForTest(uint32_t max_api) { g_max_api_for_test.store(max_api); }

uint32_t NvencEffectiveMaxApi(uint32_t reported) {
    static const uint32_t from_env = MaxApiFromEnvironment();
    const uint32_t        test     = g_max_api_for_test.load();
    const uint32_t        cap      = test ? test : from_env;
    return cap && cap < reported ? cap : reported;
}

std::unique_ptr<IVideoEncoder> CreateNvencEncoder() {
    void*          library = nullptr;  // the encoder's from here on
    const uint32_t max = NvencEffectiveMaxApi(NvencReportedMaxApi(library));
    // No driver: the 13.0 copy's Open names what's missing. Below 11.1: the 11.1 copy's Open says
    // the driver is too old.
    if (max == 0 || NvencApiFor(max) == NvencApi::V13_0) return nvenc13::CreateEncoder(library);
    return nvenc11::CreateEncoder(library);  // Open logs the driver's API and the one it uses
}

}  // namespace ombra
