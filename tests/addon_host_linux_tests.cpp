// What the add-on host does on Linux, where no add-on can be started yet. The rest of it is in
// addon_tests.cpp, which needs one that runs.

#include <doctest/doctest.h>

#include "ombra/addon_host.h"

#include <string>

namespace ombra::test {

TEST_CASE("addon host: starting an add-on is refused on Linux") {
    AddonHost   host({}, {});
    std::string error;
    CHECK_FALSE(host.RunForGame("game-events", "game.exe", error));
    CHECK(error == "add-ons can't run on Linux yet");
    host.Stop();
}

}  // namespace ombra::test
