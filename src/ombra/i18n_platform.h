// What i18n.cpp asks of the system: i18n_win.cpp and i18n_linux.cpp each answer it.
#pragma once

#include "ombra/i18n.h"

#include <string>
#include <string_view>
#include <vector>

namespace ombra::i18n_detail {

std::wstring EnvVar(const char* name);  // empty when unset

// The translations Ombra ships with. Linux: <code>.po files in lang/ beside the program (a build
// folder) or in ../share/ombra/lang (installed).
bool BuiltInPo(std::string_view code, std::string& out);
std::vector<std::string> BuiltInAmong(const std::vector<Language>& languages);

// The user's languages, best first, spelled as Windows does ("pt-BR").
std::vector<std::string> PreferredUiLanguages();

// The decimal mark numbers take in `code`; empty if unknown.
std::wstring DecimalMark(const std::string& code);

}  // namespace ombra::i18n_detail
