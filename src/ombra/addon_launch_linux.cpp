#include "ombra/addon_launch.h"

#include "ombra/log.h"

#include <utility>

#include <unistd.h>

namespace ombra {

namespace {

constexpr char kNotYet[] = "add-ons can't run on Linux yet";

void CloseOwned(WakeEvent::NativeHandle fd) {
    if (fd != WakeEvent::kNoHandle) close(fd);
}

}  // namespace

// TODO: a sandbox for the confined ones, then a launcher. Until then nothing below ever has a process.
bool CanLaunchAddons(std::string& error) {
    error = kNotYet;
    return false;
}

AddonProcess& AddonProcess::operator=(AddonProcess&& o) noexcept {
    if (this != &o) {
        Close();
        process_ = std::exchange(o.process_, WakeEvent::kNoHandle);
        pid_     = std::exchange(o.pid_, 0);
        job_     = std::exchange(o.job_, WakeEvent::kNoHandle);
        pipe_    = std::exchange(o.pipe_, WakeEvent::kNoHandle);
    }
    return *this;
}

AddonProcess::NativeHandle AddonProcess::TakePipe() { return std::exchange(pipe_, WakeEvent::kNoHandle); }

void AddonProcess::Terminate(uint32_t) const {}

void AddonProcess::Close() {
    CloseOwned(std::exchange(job_, WakeEvent::kNoHandle));
    CloseOwned(std::exchange(pipe_, WakeEvent::kNoHandle));
    CloseOwned(std::exchange(process_, WakeEvent::kNoHandle));
    pid_ = 0;
}

bool AddonNeedsFolderCopy(const InstalledAddon&) { return false; }

std::optional<AddonProcess> LaunchAddon(const InstalledAddon&, const std::string&, std::string& error, bool*) {
    error = kNotYet;
    return std::nullopt;
}

bool AddonInbox::Open(const AddonProcess&) {
    Log::Warn("addons: %s", kNotYet);
    return false;
}

void AddonInbox::Close() { CloseOwned(std::exchange(process_, WakeEvent::kNoHandle)); }

uint64_t AddonInbox::Give(WakeEvent::NativeHandle local, bool) const {
    CloseOwned(local);
    Log::Warn("addons: %s", kNotYet);
    return 0;
}

WakeEvent::NativeHandle OpenToGive(const std::wstring&) {
    Log::Warn("addons: %s", kNotYet);
    return WakeEvent::kNoHandle;
}

bool DeleteAddonContainer(const std::string&) { return true; }  // there is none

bool PrepareAddonDesktop() { return true; }  // no hidden desktop to make here

}  // namespace ombra
