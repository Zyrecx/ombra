// What config.cpp asks of the system: config_win.cpp and config_linux.cpp each answer it.
#pragma once

#include <string>

namespace ombra::config_detail {

// The variables in a path the user may have typed, filled in: %NAME% on Windows; $NAME, ${NAME} and a leading ~
// on Linux. One that isn't set stays as typed.
std::wstring ExpandVariables(const std::wstring& path);

// The same folder by name: Windows ignores case, Linux doesn't.
bool SameFolderName(const std::wstring& a, const std::wstring& b);

enum class ConfigRead { kRead, kMissing, kUnreadable };

// The file's bytes. kUnreadable is not kMissing: nothing may be written over it then.
ConfigRead ReadWholeFile(const std::wstring& path, std::string& text);

// Puts `text` in place of the file in one step: whenever the process dies or the power goes, the file holds the
// old contents or all of the new ones. Written beside it as .tmp first, so the last step is a rename on one
// volume. False, with the old file untouched, if any step fails or the file is read-only.
bool ReplaceWholeFile(const std::wstring& path, const std::string& text);

}  // namespace ombra::config_detail
