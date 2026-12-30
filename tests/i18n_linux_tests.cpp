// Linux's half of the UI language: the user's languages from the locale variables.

#include <doctest/doctest.h>

#include "support/scoped_env_linux.h"

#include "ombra/i18n.h"
#include "ombra/i18n_platform.h"

#include <clocale>
#include <string>
#include <vector>

namespace ombra::test {

namespace {

using Codes = std::vector<std::string>;

Codes Preferred(const char* language, const char* lc_all, const char* lc_messages, const char* lang) {
    const ScopedEnv a("LANGUAGE", language), b("LC_ALL", lc_all), c("LC_MESSAGES", lc_messages), d("LANG", lang);
    return i18n_detail::PreferredUiLanguages();
}

}  // namespace

TEST_CASE("i18n: the user's languages come from LANGUAGE, then LC_ALL, LC_MESSAGES or LANG") {
    CHECK(Preferred(nullptr, nullptr, nullptr, "pt_BR.UTF-8") == Codes{"pt-BR"});
    CHECK(Preferred(nullptr, nullptr, "ru_RU.UTF-8", "en_US.UTF-8") == Codes{"ru-RU"});
    CHECK(Preferred(nullptr, "uk_UA", "ru_RU.UTF-8", "en_US.UTF-8") == Codes{"uk-UA"});
    CHECK(Preferred("ru:en_GB", nullptr, nullptr, "de_DE.UTF-8@euro") == Codes{"ru", "en-GB", "de-DE"});
    CHECK(Preferred("de_DE::ru", nullptr, "", "de_DE.UTF-8") == Codes{"de-DE", "ru"});
}

TEST_CASE("i18n: no locale, or the C one, asks for no language") {
    CHECK(Preferred(nullptr, nullptr, nullptr, nullptr).empty());
    CHECK(Preferred("ru", nullptr, nullptr, "C.UTF-8").empty());  // gettext ignores LANGUAGE then
    CHECK(Preferred("ru", "POSIX", nullptr, "ru_RU.UTF-8").empty());
}

TEST_CASE("i18n: a C in LANGUAGE ends the list, so what follows isn't asked for") {
    CHECK(Preferred("C", nullptr, nullptr, "ru_RU.UTF-8").empty());
    CHECK(Preferred("C:ru", nullptr, nullptr, "ru_RU.UTF-8").empty());
    CHECK(Preferred("uk:C", nullptr, nullptr, "ru_RU.UTF-8") == Codes{"uk"});
}

TEST_CASE("i18n: numbers take the language's decimal mark") {
    for (const Language& l : KnownLanguages()) {
        const bool point = std::string(l.code) == "en" || std::string(l.code) == "zh-CN";
        CHECK_MESSAGE(i18n_detail::DecimalMark(l.code) == (point ? L"." : L","), l.code);
    }
    CHECK(i18n_detail::DecimalMark("qps-ploc").empty());
}

TEST_CASE("i18n: a number keeps its point in English under a locale that writes a comma") {
    const std::string before = setlocale(LC_NUMERIC, nullptr);
    bool              comma  = false;
    for (const char* name : {"ru_RU.UTF-8", "de_DE.UTF-8", "de_AT.UTF-8", "fr_FR.UTF-8"})
        comma = comma || setlocale(LC_NUMERIC, name);
    CHECK(FormatDecimal(1.5, 1) == L"1.5");
    setlocale(LC_NUMERIC, before.c_str());
    if (!comma) MESSAGE("no locale with a comma is generated here: nothing was tested");
}

}  // namespace ombra::test
