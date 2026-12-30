#include "ombra/i18n_platform.h"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>

#include "ombra/util.h"

namespace ombra::i18n_detail {

namespace {

namespace fs = std::filesystem;

std::string Env(const char* name) {
    const char* v = std::getenv(name);
    return v ? v : "";
}

// Empty if there is none.
fs::path PoFile(std::string_view code) {
    std::error_code ec;
    const fs::path  program = fs::read_symlink("/proc/self/exe", ec);
    if (ec) return {};
    const std::string name = std::string(code) + ".po";
    for (const fs::path& dir : {program.parent_path() / "lang", program.parent_path().parent_path() / "share/ombra/lang"}) {
        if (fs::is_regular_file(dir / name, ec)) return dir / name;
    }
    return {};
}

// "pt_BR.UTF-8@euro" -> "pt-BR"; empty for "C" and "POSIX", which name no language.
std::string CodeOf(std::string locale) {
    locale.resize(std::min(locale.find_first_of(".@"), locale.size()));
    if (locale == "C" || locale == "POSIX") return {};
    std::replace(locale.begin(), locale.end(), '_', '-');
    return locale;
}

}  // namespace

std::wstring EnvVar(const char* name) { return WideFromUtf8(Env(name)); }

bool BuiltInPo(std::string_view code, std::string& out) {
    const fs::path path = PoFile(code);
    if (path.empty()) return false;
    std::ifstream f(path, std::ios::binary);
    if (!f) return false;
    std::ostringstream ss;
    ss << f.rdbuf();
    out = ss.str();
    return true;
}

std::vector<std::string> BuiltInAmong(const std::vector<Language>& languages) {
    std::vector<std::string> out;
    for (const Language& l : languages)
        if (!PoFile(l.code).empty()) out.push_back(l.code);
    return out;
}

// gettext's rules: the first of LC_ALL, LC_MESSAGES and LANG that is set names the locale, and LANGUAGE,
// a list, goes before it unless that locale is "C". A "C" in the list ends it: English from there on.
std::vector<std::string> PreferredUiLanguages() {
    std::string set;
    for (const char* name : {"LC_ALL", "LC_MESSAGES", "LANG"})
        if (set.empty()) set = Env(name);
    const std::string locale = CodeOf(set);
    if (locale.empty()) return {};

    std::vector<std::string> out;
    std::istringstream       list(Env("LANGUAGE"));
    for (std::string entry; std::getline(list, entry, ':');) {
        if (entry.empty()) continue;
        const std::string code = CodeOf(entry);
        if (code.empty()) return out;
        out.push_back(code);
    }
    if (std::find(out.begin(), out.end(), locale) == out.end()) out.push_back(locale);
    return out;
}

// Not asked of the C library: it only knows the locales generated on this PC. In glibc's own data every
// language in KnownLanguages takes a comma except these two.
std::wstring DecimalMark(const std::string& code) {
    if (!FindLanguage(code)) return {};
    return code == "en" || code == "zh-CN" ? L"." : L",";
}

}  // namespace ombra::i18n_detail
