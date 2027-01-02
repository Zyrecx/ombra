// NVENC through the vendored API 11.1 header (third_party/ffnvcodec-11.1): drivers 471.41 to 569,
// H.264 and HEVC (11.1 has no AV1).
#include "ombra/nvenc.h"

#ifdef _MSC_VER
#pragma warning(push, 0)
#endif
#include "ffnvcodec-11.1/nvEncodeAPI.h"
#ifdef _MSC_VER
#pragma warning(pop)
#endif

static_assert(((NVENCAPI_MAJOR_VERSION << 4) | NVENCAPI_MINOR_VERSION) == ombra::kNvencApi11_1,
              "nvenc11.cpp must see the 11.1 header");

#define OMBRA_NVENC_NS nvenc11
#include "nvenc_impl.inl"
