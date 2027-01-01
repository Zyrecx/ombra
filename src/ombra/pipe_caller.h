// Who sent a request, as its handler sees it (pipe.h fills it in).
#pragma once

#include "ombra/json.h"

#include <cstdint>
#include <string>

namespace ombra {

// Who is on the other end of a connection: the hello's "app" (empty for the overlay, on the internal
// surface), and what the kernel says.
struct PipeCaller {
    std::string  app;
    uint32_t     pid = 0;
    std::wstring exe;  // full image path, empty when it couldn't be read
    // Ombra's own command line (IsCommandLineClient, pipe.h): the one app allowed to act until consent
    // exists. Decided by the image, never by the "app" name, which any caller can claim.
    bool command_line = false;
    // An add-on Ombra started: its id and the scopes the user approved (AddonScope bits). Set only
    // from the launch record on a handed-over connection (PipeServer::ServeAddon), never from
    // anything the client says.
    std::string addon;
    uint32_t    addon_scopes = 0;
    // A developer's add-on (addon_dev.h): it may sit at a breakpoint before its hello, so it has
    // no hello deadline.
    bool        addon_dev = false;
    bool        addon_bundled = false;  // one that comes with Ombra (AddonKind::kBundled)
    // What Ombra started it for (addon_host.h), sent as the hello reply's "run"; Null sends none.
    JsonValue addon_run;
    // The run its requests act on (AddonHost::ClipRead...); 0 for an app.
    uint64_t  addon_run_id = 0;
    bool      addon_on_save = false;  // a saved clip started that run
    // This connection, never 0 or used twice in an engine run: what it holds (ClipRequest::holder)
    // ends with it.
    uint64_t  connection = 0;
};

}  // namespace ombra
