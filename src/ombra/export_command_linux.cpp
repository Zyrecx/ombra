#include "ombra/export_command.h"

#include <cstdio>

namespace ombra {

// Needs a GPU decoder and the hardware encoders (clip_reencode.h), which Linux doesn't have yet.
int RunExport(const Config&, int, wchar_t**) {
    std::printf("error exporting isn't available on Linux yet\n");
    return 1;
}

}  // namespace ombra
