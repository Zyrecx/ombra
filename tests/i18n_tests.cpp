// The UI language layer (ombra/i18n.h): .po parsing, plural rules, choosing the language, and the
// whole path from a translation file to Tr(). Every test leaves the process in English, as the
// rest of the suite expects.
#include <doctest/doctest.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <string>

#ifdef _WIN32
#include "ombra/config.h"
#endif
#include "ombra/i18n.h"
#include "ombra/i18n_platform.h"
#include "support/test_env.h"

namespace ombra::test {

namespace {

// A small Russian translation, in the shapes Poedit and Weblate write.
constexpr const char* kRussianPo =
    "# A comment\n"
    "msgid \"\"\n"
    "msgstr \"\"\n"
    "\"Language: ru\\n\"\n"
    "\"Plural-Forms: nplurals=3; plural=(n%10==1 && n%100!=11 ? 0 : n%10>=2 && n%10<=4 && "
    "(n%100<10 || n%100>=20) ? 1 : 2);\\n\"\n"
    "\n"
    "#: src/ombra-ui/screens.cpp:10\n"
    "msgid \"Clip saved\"\n"
    "msgstr \"Клип сохранён\"\n"
    "\n"
    "msgctxt \"verb\"\n"
    "msgid \"Record\"\n"
    "msgstr \"Записать\"\n"
    "\n"
    "msgctxt \"noun\"\n"
    "msgid \"Record\"\n"
    "msgstr \"Запись\"\n"
    "\n"
    "msgid \"{0} clip saved\"\n"
    "msgid_plural \"{0} clips saved\"\n"
    "msgstr[0] \"{0} клип сохранён\"\n"
    "msgstr[1] \"{0} клипа сохранено\"\n"
    "msgstr[2] \"{0} клипов сохранено\"\n"
    "\n"
    "msgid \"Saved to {0} on {1}\"\n"
    "msgstr \"На {1} в папку {0}\"\n"
    "\n"
    "msgid \"\"\n"
    "\"Two \"\n"
    "\"lines\"\n"
    "msgstr \"Две\\n\"\n"
    "\"строки\"\n"
    "\n"
    "#, fuzzy\n"
    "msgid \"Guessed\"\n"
    "msgstr \"Догадка\"\n"
    "\n"
    "msgid \"Untranslated\"\n"
    "msgstr \"\"\n"
    "\n"
    "msgid \"{0} part\"\n"
    "msgid_plural \"{0} parts\"\n"
    "msgstr[0] \"{0} часть\"\n"
    "msgstr[1] \"\"\n"
    "msgstr[2] \"{0} частей\"\n"
    "\n"
    "#~ msgid \"Gone\"\n"
    "#~ msgstr \"Ушло\"\n";

// OMBRA_LANG_DIR holding `files` for the scope of a test; English and no override after.
struct LangDir {
    explicit LangDir(std::initializer_list<std::pair<const wchar_t*, const char*>> files) {
        const std::filesystem::path dir = TestOutputPath(L"i18n-lang");
        std::filesystem::create_directories(dir);
        for (const auto& [name, text] : files) std::ofstream(dir / name, std::ios::binary) << text;
        SetEnvVar("OMBRA_LANG_DIR", dir.wstring());
        SetEnvVar("OMBRA_UI_LANG", L"");
    }
    ~LangDir() {
        SetEnvVar("OMBRA_LANG_DIR", L"");
        SetEnvVar("OMBRA_UI_LANG", L"");
        SetUiLanguage("en");
    }
};

}  // namespace

TEST_CASE("i18n: a .po keeps translated entries and drops fuzzy, empty and obsolete ones") {
    std::string error;
    auto c = Catalog::Parse(kRussianPo, 3, &error);
    REQUIRE_MESSAGE(c, error);
    CHECK(std::wstring(c->Find(L"", L"Clip saved")) == L"Клип сохранён");
    CHECK(std::wstring(c->Find(L"verb", L"Record")) == L"Записать");
    CHECK(std::wstring(c->Find(L"noun", L"Record")) == L"Запись");
    CHECK(c->Find(L"", L"Record") == nullptr);  // context is part of the key
    CHECK(std::wstring(c->Find(L"", L"Two lines")) == L"Две\nстроки");
    CHECK(c->Find(L"", L"Guessed") == nullptr);
    CHECK(c->Find(L"", L"Untranslated") == nullptr);
    CHECK(c->Find(L"", L"Gone") == nullptr);
    CHECK(c->FindPlural(L"", L"{0} part", 0) == nullptr);  // a form missing drops the entry
    CHECK(std::wstring(c->FindPlural(L"", L"{0} clip saved", 2)) == L"{0} клипов сохранено");
    CHECK(c->size() == 6);
}

TEST_CASE("i18n: a .po checked out with CRLF line ends parses the same") {
    std::string crlf;
    for (const char* p = kRussianPo; *p; ++p) {
        if (*p == '\n') crlf += '\r';
        crlf += *p;
    }
    std::string error;
    auto c = Catalog::Parse(crlf, 3, &error);
    REQUIRE_MESSAGE(c, error);
    CHECK(c->size() == 6);
    CHECK(std::wstring(c->Find(L"", L"Clip saved")) == L"Клип сохранён");
    CHECK(std::wstring(c->Find(L"", L"Two lines")) == L"Две\nстроки");
}

TEST_CASE("i18n: a .po is refused when its plural count isn't the language's, or it's malformed") {
    std::string error;
    CHECK_FALSE(Catalog::Parse(kRussianPo, 2, &error));
    CHECK(error.find("nplurals") != std::string::npos);
    CHECK_FALSE(Catalog::Parse("msgid \"a\"\nmsgstr \"b\"\n", 2, &error));  // no header
    CHECK_FALSE(Catalog::Parse("msgid \"\"\nmsgstr \"Plural-Forms: nplurals=2;\"\nmsgid \"a\n", 2, &error));
    CHECK_FALSE(Catalog::Parse("msgid \"\"\nmsgstr \"Plural-Forms: nplurals=2;\"\nbogus \"a\"\n", 2, &error));
}

TEST_CASE("i18n: plural rules pick gettext's form for each language") {
    const Language* ru = FindLanguage("ru");
    REQUIRE(ru);
    const int expect_ru[][2] = {{1, 0}, {2, 1}, {4, 1}, {5, 2}, {11, 2}, {12, 2}, {14, 2}, {21, 0}, {22, 1}, {25, 2}, {111, 2}, {0, 2}};
    for (const auto& [n, form] : expect_ru) CHECK_MESSAGE(ru->plural(n) == form, "ru n=" << n);
    const Language* pl = FindLanguage("pl");
    CHECK(pl->plural(1) == 0);
    CHECK(pl->plural(22) == 1);
    CHECK(pl->plural(21) == 2);  // unlike Russian
    CHECK(FindLanguage("fr")->plural(0) == 0);
    CHECK(FindLanguage("en")->plural(0) == 1);
    CHECK(FindLanguage("cs")->plural(3) == 1);
    CHECK(FindLanguage("sl")->plural(102) == 1);
    for (const Language& l : KnownLanguages()) {
        for (uint64_t n = 0; n < 1000; ++n) {
            const int f = l.plural(n);
            REQUIRE_MESSAGE((f >= 0 && f < l.forms), l.code << " n=" << n);
        }
    }
}

TEST_CASE("i18n: Auto walks Windows' languages, exact match before base language") {
    const std::vector<std::string> avail{"en", "pt-BR", "pt-PT", "ru"};
    CHECK(ResolveLanguage("auto", {"ru-RU", "en-US"}, avail) == "ru");
    CHECK(ResolveLanguage("auto", {"pt-PT"}, avail) == "pt-PT");
    CHECK(ResolveLanguage("auto", {"pt-AO"}, avail) == "pt-BR");
    CHECK(ResolveLanguage("auto", {"ja-JP", "uk-UA", "ru-RU"}, avail) == "ru");  // the first one there is
    CHECK(ResolveLanguage("auto", {"en-GB", "ru-RU"}, avail) == "en");          // English first wins
    CHECK(ResolveLanguage("auto", {}, avail) == "en");
    CHECK(ResolveLanguage("ru", {"de-DE"}, avail) == "ru");
    CHECK(ResolveLanguage("de", {"ru-RU"}, avail) == "en");  // a known code nobody translated yet
    CHECK(ResolveLanguage("qps-ploc", {}, avail) == "qps-ploc");
}

TEST_CASE("i18n: Auto keeps Simplified and Traditional Chinese apart") {
    const std::vector<std::string> avail{"en", "zh-CN"};
    CHECK(ResolveLanguage("auto", {"zh-CN"}, avail) == "zh-CN");
    CHECK(ResolveLanguage("auto", {"zh-SG"}, avail) == "zh-CN");
    CHECK(ResolveLanguage("auto", {"zh-Hans-HK"}, avail) == "zh-CN");
    CHECK(ResolveLanguage("auto", {"zh-TW"}, avail) == "en");
    CHECK(ResolveLanguage("auto", {"zh-HK"}, avail) == "en");
    CHECK(ResolveLanguage("auto", {"zh-Hant-SG"}, avail) == "en");
    CHECK(ResolveLanguage("auto", {"zh-MO", "zh-CN"}, avail) == "zh-CN");  // the next language still counts
    CHECK(ResolveLanguage("auto", {"zh-CHT"}, avail) == "en");
    const std::vector<std::string> both{"en", "zh-CN", "zh-TW"};
    CHECK(ResolveLanguage("auto", {"zh-HK"}, both) == "zh-TW");
    CHECK(ResolveLanguage("auto", {"zh-Hant-MO"}, both) == "zh-TW");
    CHECK(ResolveLanguage("auto", {"zh-SG"}, both) == "zh-CN");
    CHECK(ResolveLanguage("auto", {"zh-TW"}, {"en", "zh-CN"}) == "en");
}

TEST_CASE("i18n: Fmt fills placeholders in the template's order and leaves other braces") {
    CHECK(Fmt(L"На {1} в папку {0}", {L"Clips", L"D:"}) == L"На D: в папку Clips");
    CHECK(Fmt(L"{0}{0}", {L"ab"}) == L"abab");
    CHECK(Fmt(L"{2} {x} {} {", {L"a"}) == L"{2} {x} {} {");
    CHECK(Fmt(L"{10}", {L"0", L"1", L"2", L"3", L"4", L"5", L"6", L"7", L"8", L"9", L"ten"}) == L"ten");
}

TEST_CASE("i18n: English passes the source text through") {
    SetUiLanguage("en");
    CHECK(UiLanguage() == "en");
    const wchar_t* en = L"Clip saved";
    CHECK(Tr(en) == en);  // the same pointer: no lookup, no copy
    CHECK(std::wstring(TrN(1, L"{0} clip", L"{0} clips")) == L"{0} clip");
    CHECK(std::wstring(TrN(0, L"{0} clip", L"{0} clips")) == L"{0} clips");
    CHECK(TrNF(3, L"{0} clip", L"{0} clips", {L"3"}) == L"3 clips");
    CHECK(FormatDecimal(1.5, 1) == L"1.5");
    CHECK(FormatDecimal(-0.25, 2) == L"-0.25");
    CHECK(FormatDecimal(12.0, 0) == L"12");
    CHECK(FormatDecimal(0.1 + 0.2, 3) == L"0.300");
}

TEST_CASE("i18n: every translation Ombra ships is found and parses") {
    const std::vector<std::string> built_in = i18n_detail::BuiltInAmong(KnownLanguages());
#ifndef _WIN32  // there they are in ombra-ui.exe, which may not be built yet
    CHECK(std::find(built_in.begin(), built_in.end(), "ru") != built_in.end());
#endif
    for (const std::string& code : built_in) {
        std::string text, error;
        REQUIRE_MESSAGE(i18n_detail::BuiltInPo(code, text), code);
        const auto c = Catalog::Parse(text, FindLanguage(code)->forms, &error);
        REQUIRE_MESSAGE(c, code << ": " << error);
        CHECK(c->size() > 0);
    }
    std::string text;
    CHECK_FALSE(i18n_detail::BuiltInPo("en", text));
}

TEST_CASE("i18n: a translation from OMBRA_LANG_DIR reaches Tr, TrC, TrN and FormatDecimal") {
    LangDir dir{{L"ru.po", kRussianPo}};
    const auto avail = AvailableLanguages();
    CHECK(std::find(avail.begin(), avail.end(), "ru") != avail.end());
    SetUiLanguage("ru");
    REQUIRE(UiLanguage() == "ru");
    CHECK(std::wstring(Tr(L"Clip saved")) == L"Клип сохранён");
    CHECK(Tr(std::wstring(L"Clip saved")) == L"Клип сохранён");
    CHECK(std::wstring(Tr(L"Not in the file")) == L"Not in the file");
    CHECK(std::wstring(TrC(L"noun", L"Record")) == L"Запись");
    CHECK(TrNF(21, L"{0} clip saved", L"{0} clips saved", {L"21"}) == L"21 клип сохранён");
    CHECK(TrNF(3, L"{0} clip saved", L"{0} clips saved", {L"3"}) == L"3 клипа сохранено");
    CHECK(TrNF(7, L"{0} part", L"{0} parts", {L"7"}) == L"7 parts");  // incomplete entry: English
    CHECK(TrF(L"Saved to {0} on {1}", {L"Clips", L"D:"}) == L"На D: в папку Clips");
    CHECK(FormatDecimal(1.5, 1) == L"1,5");

    // A pointer from before a switch stays valid after it.
    const wchar_t* before = Tr(L"Clip saved");
    SetUiLanguage("en");
    CHECK(std::wstring(before) == L"Клип сохранён");
    CHECK(std::wstring(Tr(L"Clip saved")) == L"Clip saved");
}

TEST_CASE("i18n: a broken translation leaves English") {
    // Polish, not Russian: a language once loaded is kept, and another test loads ru.
    LangDir dir{{L"pl.po", "msgid \"\"\nmsgstr \"Plural-Forms: nplurals=2;\\n\"\n"}};
    SetUiLanguage("pl");
    CHECK(UiLanguage() == "en");
}

TEST_CASE("i18n: OMBRA_UI_LANG overrides the setting; the pseudo-locale marks every string") {
    LangDir dir{};
    SetEnvVar("OMBRA_UI_LANG", L"qps-ploc");
    SetUiLanguage("en");
    REQUIRE(UiLanguage() == "qps-ploc");
    CHECK(std::wstring(Tr(L"Save {0}")) == L"[Šåvé {0}~~]");
    CHECK(std::wstring(TrN(2, L"{0} clip", L"{0} clips")) == Pseudo(L"{0} clips"));
}

#ifdef _WIN32  // config.cpp isn't in the Linux build yet
TEST_CASE("i18n: ui.language allows Auto and exactly the languages Ombra has plural rules for") {
    std::string want = "auto";
    for (const Language& l : KnownLanguages()) want += std::string("|") + l.code;
    const auto& all = AllSettings();
    const auto it = std::find_if(all.begin(), all.end(),
                                 [](const SettingMeta& m) { return std::string(m.key) == "ui.language"; });
    REQUIRE(it != all.end());
    CHECK(std::string(it->allowed) == want);
    CHECK(std::string(it->presets) == want);  // config.h spells the list twice
}
#endif

}  // namespace ombra::test
