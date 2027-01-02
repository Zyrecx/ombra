// Starting an add-on's process (spec-addons "Lifecycle", "Permission levels").
//
// Only Ombra ever starts an add-on, and it hands the add-on an already-open connection to itself
// instead of a pipe name: a private named-pipe instance whose client end the child inherits as
// its only inherited handle. The child finds it on its command line, `--ombra-pipe=<handle>`
// (decimal), as a synchronous byte-mode handle it reads and writes with ReadFile/WriteFile, and
// speaks the public API over it, starting with the hello. Since nothing else can reach that
// instance, the connection itself says which add-on is talking.
//
// A confined add-on (the default) runs in its own AppContainer, named after its id, with at
// most two capabilities, each given with its scope: the internet's ("internet") and Windows' media
// sessions' ("media"). It can't open Ombra's pipe by name, read the user's files, reach loopback, or
// open other processes. It runs on a hidden desktop, where
// it can't see the screen (shared with the other add-ons started there, closed to other sandboxed
// programs), unless scope "window" lets it show windows on the user's; its environment holds only
// what Windows needs. Some of the user's registry stays readable, saved environment variables among
// it. The container gets read+execute on the add-on's own folder, which it needs to load its DLLs; a
// bundled add-on whose folder can't be granted runs from a copy (AddonRunSlot).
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
#include "ombra/wake_event.h"

#include <cstdint>
#include <optional>
#include <string>
#include <utility>

namespace ombra {

// A running add-on's handles. Destroying it closes the job, which ends the process if it still runs.
class AddonProcess {
public:
    using NativeHandle = WakeEvent::NativeHandle;  // kNoHandle: none

    AddonProcess() = default;
    AddonProcess(NativeHandle process, uint32_t pid, NativeHandle job, NativeHandle pipe)
        : process_(process), pid_(pid), job_(job), pipe_(pipe) {}
    ~AddonProcess() { Close(); }
    AddonProcess(AddonProcess&& o) noexcept { *this = std::move(o); }
    AddonProcess& operator=(AddonProcess&& o) noexcept;
    AddonProcess(const AddonProcess&)            = delete;
    AddonProcess& operator=(const AddonProcess&) = delete;

    NativeHandle process() const { return process_; }  // signalled when it exits
    uint32_t     pid() const { return pid_; }
    // The server end of its connection (overlapped, already connected). Whoever serves it takes
    // it: TakePipe leaves this object without one.
    NativeHandle TakePipe();
    // Ends the process (and anything it started) with `exit_code`, keeping the handles.
    void Terminate(uint32_t exit_code) const;
    // Ends the process now (the job's TerminateJobObject), then closes everything.
    void Close();

private:
    NativeHandle process_ = WakeEvent::kNoHandle;
    uint32_t     pid_     = 0;
    NativeHandle job_     = WakeEvent::kNoHandle;
    NativeHandle pipe_    = WakeEvent::kNoHandle;
};

// Makes the hidden desktop now, for a process that still has one thread: making it switches the
// process's window station for a moment, and a thread whose first window call fell in it would stay
// on the wrong one. Without this call the first launch that needs it makes it. It is tried once: after
// a failure every confined launch without scope "window" fails. False when it couldn't.
bool PrepareAddonDesktop();

// The AppContainer profile name for add-on `id` in this instance.
std::wstring AddonContainerName(const std::string& id);

// Whether Ombra can start add-ons on this system at all. False with `error` (one sentence): trying again won't help.
bool CanLaunchAddons(std::string& error);

// Whether a confined add-on must run from a copy: its folder is on a drive without permissions, or
// its sandbox can't be let into it (this tries, as LaunchAddon does). False when the sandbox itself
// can't be made: a copy wouldn't help, and LaunchAddon says why.
bool AddonNeedsFolderCopy(const InstalledAddon& addon);

// Starts the add-on's entry. On failure `error` says why in one sentence and nothing is left
// running. Creates the AppContainer profile on first use. With `entry_sha256` (lowercase hex), it
// starts only an entry with that hash, held unwritable from the hash to the start; empty skips
// the check (tests). `changed`, if given, is set when the entry has another hash: trying again
// won't help, as it may after any other failure.
std::optional<AddonProcess> LaunchAddon(const InstalledAddon& addon, const std::string& entry_sha256,
                                        std::string& error, bool* changed = nullptr);

// A connected pipe pair only its two ends reach (the add-on's own connection is one): `server`
// overlapped, not inheritable; `client` synchronous and inheritable. Both the caller's.
bool MakeAddonConnection(WakeEvent::NativeHandle& server, WakeEvent::NativeHandle& client, std::string& error);

// An add-on's process, held open for handing it files and connections and nothing more. Its own
// handle, so the process's id stays its own while this is open.
class AddonInbox {
public:
    AddonInbox() = default;
    ~AddonInbox() { Close(); }
    AddonInbox(const AddonInbox&)            = delete;
    AddonInbox& operator=(const AddonInbox&) = delete;

    // Once. False (logged) when the system refuses.
    bool Open(const AddonProcess& process);
    void Close();
    // `local` (closed either way) as a handle in the add-on, as the number the add-on uses; 0 (logged)
    // when it couldn't be. `read_only`: to read a file with and nothing more, else with `local`'s own access.
    uint64_t Give(WakeEvent::NativeHandle local, bool read_only) const;
    // For a child of Ombra's that hands the add-on things itself.
    WakeEvent::NativeHandle Native() const { return process_; }

private:
    WakeEvent::NativeHandle process_ = WakeEvent::kNoHandle;
};

// The file at `path`, open to read, for AddonInbox::Give: nobody writes, renames or deletes it while it is
// open. kNoHandle (logged) when it can't be, as while someone writes it.
WakeEvent::NativeHandle OpenToGive(const std::wstring& path);

// Removes add-on `id`'s AppContainer profile (uninstall, test cleanup). True if it is gone.
bool DeleteAddonContainer(const std::string& id);

}  // namespace ombra
