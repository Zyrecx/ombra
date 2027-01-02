// What this test program does when RunThisExe (ombra/child_process.h) starts it again as `child-test <what>`.
#pragma once

#include <string>
#include <vector>

namespace ombra::test {

// `args` from "child-test" on. The exit code.
int RunTestChild(const std::vector<std::string>& args);

}  // namespace ombra::test
