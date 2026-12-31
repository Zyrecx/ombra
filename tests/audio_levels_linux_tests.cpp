#include <doctest/doctest.h>

#include "ombra-ui/audio_levels.h"

#include <cstdlib>
#include <vector>

namespace ombra::test {

using namespace ombra_ui;

TEST_CASE("audio levels: without PipeWire every meter reads zero") {
    setenv("PIPEWIRE_REMOTE", "ombra-tests-none", 1);  // never the user's own server
    {
        const auto         reader = MakePipeWireLevelReader();
        std::vector<float> peaks{1.0f};
        reader->Read({{"desktop", false, "", ""}, {"mic", true, "gone", ""}, {"app:x", false, "", "x"}}, &peaks);
        CHECK(peaks == std::vector<float>{0.0f, 0.0f, 0.0f});
        reader->Read({}, &peaks);
        CHECK(peaks.empty());
    }
    unsetenv("PIPEWIRE_REMOTE");
}

}  // namespace ombra::test
