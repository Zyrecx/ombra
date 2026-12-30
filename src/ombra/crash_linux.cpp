#include "ombra/crash.h"

#include "ombra/log.h"

#include <cstdlib>

namespace ombra::crash {

// No dumps on Linux so far: the line in the log and the exit code are what a fatal error leaves. Not exit(), which
// runs static destructors under live threads.
void Fatal(const char* reason) {
    Log::Error("fatal: %s", reason);
    std::_Exit(static_cast<int>(kExitDie));
}

}  // namespace ombra::crash
