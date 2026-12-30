// The Linux test program: doctest's own options, in a folder of its own (test_env.h).
#define DOCTEST_CONFIG_IMPLEMENT
#include <doctest/doctest.h>

#include "support/test_env.h"

#include "ombra/log.h"

int main(int argc, char** argv) {
    ombra::test::InitTestEnvironment();
    ombra::Log::SetEcho(false);
    doctest::Context context(argc, argv);
    const int result = context.run();
    ombra::Log::Shutdown();
    return result;
}
