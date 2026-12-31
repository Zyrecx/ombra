// What every video encoder shares (encoder.h). The encoders themselves run in the "gpu" suite.

#include <doctest/doctest.h>

#include "ombra/encoder.h"

namespace ombra::test {

TEST_CASE("IsAnnexB: start-code-prefixed SPS/PPS only") {
    CHECK(IsAnnexB({0, 0, 0, 1, 0x67, 0x64}));
    CHECK(IsAnnexB({0, 0, 1, 0x67}));
    // avcC (starts with configurationVersion 1) and length-prefixed NALs are not.
    CHECK_FALSE(IsAnnexB({1, 0x64, 0x00, 0x2a, 0xff}));
    CHECK_FALSE(IsAnnexB({0, 0, 0, 0x19, 0x67}));
    CHECK_FALSE(IsAnnexB({}));
}

}  // namespace ombra::test
