// fullscreen.h: when a game counts as being in exclusive fullscreen.

#include <doctest/doctest.h>

#include "ombra/fullscreen.h"

namespace ombra::test {

TEST_CASE("exclusive fullscreen: two looks to count, kept while minimized, gone once it runs another way") {
    ExclusiveState st;
    CHECK(StepExclusive(st, 7, true, false) == 0);
    CHECK(StepExclusive(st, 7, false, false) == 0);  // one look during a mode change isn't enough
    CHECK(StepExclusive(st, 7, true, false) == 0);
    CHECK(StepExclusive(st, 7, true, false) == 7);

    for (int i = 0; i < 5; ++i) CHECK(StepExclusive(st, 7, false, true) == 7);  // the overlay is open
    CHECK(StepExclusive(st, 7, false, false) == 7);  // on its way back
    CHECK(StepExclusive(st, 7, true, false) == 7);

    CHECK(StepExclusive(st, 7, false, false) == 7);  // switched to borderless
    CHECK(StepExclusive(st, 7, false, false) == 0);

    StepExclusive(st, 7, true, false);
    CHECK(StepExclusive(st, 7, true, false) == 7);
    CHECK(StepExclusive(st, 8, false, true) == 0);  // another game
    StepExclusive(st, 8, true, false);
    CHECK(StepExclusive(st, 8, true, false) == 8);
    CHECK(StepExclusive(st, 0, false, false) == 0);  // it closed
}

}  // namespace ombra::test
