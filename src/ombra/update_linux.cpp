// No setup program runs here (kRunsSetup), so an update is only ever announced.
#include "ombra/update.h"
#include "ombra/update_platform.h"

#include <cerrno>

namespace ombra {

namespace update_detail {

InstallKind ThisInstallKind() { return InstallKind::Portable; }
uint32_t    StartSetup(const std::wstring&, const std::wstring&) { return ENOSYS; }
void        ReportSetupLeftOldVersion(const std::wstring&, int64_t) {}

}  // namespace update_detail

const char* SetupLogState(const std::wstring&, int64_t) { return "missing"; }
void        CleanupStaleInstallers(const std::wstring&, const std::string&) {}

}  // namespace ombra
