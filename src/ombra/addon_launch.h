// Starting an add-on's process (spec-addons "Lifecycle", "Permission levels").
//
// Only Ombra ever starts an add-on, and it hands the add-on an already-open connection to itself
// instead of a pipe name: a private named-pipe instance whose client end the child inherits as
// its only inherited handle. The child finds it on its command line, `--ombra-pipe=<handle>`
// (decimal), as a synchronous byte-mode handle it reads and writes with ReadFile/WriteFile, and
// speaks the public API over it, starting with the hello. Since nothing else can reach that
// instance, the connection itself says which add-on is talking.
//
// A confined add-on (the default) runs in its own AppContainer, named after its id, with no
// capabilities: it can't open Ombra's pipe by name, read the user's files, reach loopback, or open
// other processes. The container gets read+execute on the add-on's own folder, which it needs to
// load its DLLs; a bundled add-on whose folder can't be granted runs from a copy (AddonRunSlot).
// A full-access add-on runs as a normal process with the user's rights.
//
// Either way it runs in a job object that kills it when Ombra closes the job (engine exit, or
// AddonProcess going away) and that ends it instead of showing a crash dialog; at below-normal
// priority; and never with a console window or focus.
//
// AppContainer profiles belong to the user, not to an Ombra instance: an isolated instance
// (OMBRA_HOME, tests) names its containers with a suffix of its own, so it never shares one with
// the installed Ombra.
#pragma once

#include "ombra/addon_manifest.h"

#include <windows.h>

#include <optional>
#include <string>

namespace ombra {

// A running add-on's handles. Destroying it closes the job, which ends the process if it still runs.
class AddonProcess {
public:
    AddonProcess() = default;
    AddonProcess(HANDLE process, DWORD pid, HANDLE job, HANDLE pipe)
        : process_(process), pid_(pid), job_(job), pipe_(pipe) {}
    ~AddonProcess() { Close(); }
    AddonProcess(AddonProcess&& o) noexcept { *this = std::move(o); }
    AddonProcess& operator=(AddonProcess&& o) noexcept;
    AddonProcess(const AddonProcess&)            = delete;
    AddonProcess& operator=(const AddonProcess&) = delete;

    HANDLE process() const { return process_; }  // signalled when it exits
    DWORD  pid() const { return pid_; }
    // The server end of its connection (overlapped, already connected). Whoever serves it takes
    // it: TakePipe leaves this object without one.
    HANDLE TakePipe();
    // Ends the process (and anything it started) with `exit_code`, keeping the handles.
    void Terminate(UINT exit_code) const;
    // Ends the process now (the job's TerminateJobObject), then closes everything.
    void Close();

private:
    HANDLE process_ = nullptr;
    DWORD  pid_     = 0;
    HANDLE job_     = nullptr;
    HANDLE pipe_    = nullptr;
};

// The AppContainer profile name for add-on `id` in this instance.
std::wstring AddonContainerName(const std::string& id);

// Whether a confined add-on must run from a copy: its folder is on a drive without permissions, or
// its sandbox can't be let into it (this tries, as LaunchAddon does). False when the sandbox itself
// can't be made: a copy wouldn't help, and LaunchAddon says why.
bool AddonNeedsFolderCopy(const InstalledAddon& addon);

// Starts the add-on's entry. On failure `error` says why in one sentence and nothing is left
// running. Creates the AppContainer profile on first use. With `entry_sha256` (lowercase hex), it
// starts only an entry with that hash, held unwritable from the hash to the start; empty skips
// the check (tests).
std::optional<AddonProcess> LaunchAddon(const InstalledAddon& addon, const std::string& entry_sha256,
                                        std::string& error);

// A connected pipe pair only its two ends reach (the add-on's own connection is one): `server`
// overlapped, not inheritable; `client` synchronous and inheritable. Both the caller's.
bool MakeAddonConnection(HANDLE& server, HANDLE& client, std::string& error);

// Removes add-on `id`'s AppContainer profile (uninstall, test cleanup). True if it is gone.
bool DeleteAddonContainer(const std::string& id);

}  // namespace ombra
