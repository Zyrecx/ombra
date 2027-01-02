// The Linux test program: doctest's own options, in a folder of its own (test_env.h).
#define DOCTEST_CONFIG_IMPLEMENT
#include <doctest/doctest.h>

#include "support/child_verbs.h"
#include "support/test_env.h"

#include "ombra/log.h"

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

int main(int argc, char** argv) {
    if (argc > 1 && std::strcmp(argv[1], "child-test") == 0)  // child_process_tests.cpp
        return ombra::test::RunTestChild(std::vector<std::string>(argv + 1, argv + argc));
    // A child this program can't be yet: not the whole suite once more.
    if (argc > 1 && argv[1][0] != '-') {
        std::fprintf(stderr, "ombra-tests: unknown verb %s\n", argv[1]);
        return 2;
    }
    ombra::test::InitTestEnvironment();
    ombra::Log::SetEcho(false);
    doctest::Context context(argc, argv);
    const int result = context.run();
    ombra::Log::Shutdown();
    return result;
}
