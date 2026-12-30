// The UI's language. Source code is written in English, and that English text is the key: a
// translation is a gettext .po file (lang/<code>.po), and a string it lacks shows in English, so a
// new string never breaks anything.
//
//   Tr(L"Clip saved")                          plain text
//   TrC(L"verb", L"Record")                    the same English with another meaning (msgctxt)
//   TrNF(n, L"{0} clip saved", L"{0} clips saved", {count})
//                                              a count: the language's CLDR plural form
//   TrF(L"Saved to {0}", {folder})             {0}, {1}... filled in, in the translation's order
//   N_(L"Clips")                               marks text kept in a table and translated where it
//                                              is shown, so scripts/i18n.py finds it
//
// A few UI helpers translate their own arguments (screens.cpp's row_of and AppearanceRow, the
// memory card's legend): scripts/i18n.py KEYWORDS lists them, so their literals need no N_.
//
// Every language ships inside ombra-ui.exe as a "PO" resource named by its code; the engine reads
// them from there for the tray. On Linux they are installed as files (i18n_platform.h). Only
// the active language is parsed. OMBRA_LANG_DIR (a folder of <code>.po files) overrides the
// built-in ones, so a translator sees a change without building.
// OMBRA_UI_LANG overrides ui.language (tests, --drive); "qps-ploc" is the pseudo-locale, which
// accents and lengthens every translated string so untranslated or clipped text shows up. With a
// qps-ploc.po in OMBRA_LANG_DIR (scripts/i18n.py pseudo) it marks only the template's strings.
//
// Lookups are lock-free. SetUiLanguage may run on any thread; a language once loaded is kept for
// the life of the process, so a pointer Tr returned stays valid after a switch.
#pragma once

#include <cstdint>
#include <initializer_list>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#define N_(s) s

namespace ombra {

// One language Ombra knows how to pluralize. A .po for a code not listed here is refused.
struct Language {
    const char*    code;         // BCP 47 as Windows writes it: "ru", "pt-BR"
    const wchar_t* native_name;  // in its own language: "Русский"; never translated
    int            forms;        // the .po's nplurals
    int (*plural)(uint64_t n);   // n -> msgstr[] index, gettext's order for the language
};

// Every language with a plural rule, English first. ui.language's allowed values are these codes
// plus "auto" (a test keeps config.h in step).
const std::vector<Language>& KnownLanguages();
const Language* FindLanguage(std::string_view code);

// A parsed .po file. Fuzzy, obsolete and untranslated entries are left out, as is a plural entry
// with any form missing.
class Catalog {
public:
    // nullptr and *error set when the file can't be read or its nplurals isn't `forms`.
    static std::unique_ptr<Catalog> Parse(std::string_view po, int forms, std::string* error);

    // The translation, or nullptr. `context` empty for none.
    const wchar_t* Find(std::wstring_view context, std::wstring_view id) const;
    const wchar_t* FindPlural(std::wstring_view context, std::wstring_view id, int form) const;
    size_t size() const { return entries_.size(); }

private:
    std::unordered_map<std::wstring, std::vector<std::wstring>> entries_;  // ctx \x04 id -> forms
};

// Picks a language for `setting` ("auto" or a code): an available code as is; "auto" walks
// `preferred` (Windows' list, best first) for an exact match, then a base-language one ("pt-AO" ->
// "pt-BR"). "en" when nothing matches. Pure, for tests; SetUiLanguage supplies the real lists.
std::string ResolveLanguage(std::string_view setting, const std::vector<std::string>& preferred,
                            const std::vector<std::string>& available);

// The language ui.language `setting` shows on this PC (OMBRA_UI_LANG wins): ResolveLanguage over
// Windows' list and the shipped translations. Loads nothing.
std::string ResolveUiLanguage(const std::string& setting);

// Sets the process language from ui.language (OMBRA_UI_LANG wins) and loads its catalog. A
// catalog that won't load is logged and leaves English.
void SetUiLanguage(const std::string& setting);
// The language in use: "en", a code from KnownLanguages, or "qps-ploc".
std::string UiLanguage();
// "en" and every code a translation ships for (or OMBRA_LANG_DIR holds), in KnownLanguages order.
std::vector<std::string> AvailableLanguages();
// What "auto" picks on this PC from `available` (AvailableLanguages' list).
std::string AutoLanguage(const std::vector<std::string>& available);

const wchar_t* Tr(const wchar_t* en);
const wchar_t* TrC(const wchar_t* context, const wchar_t* en);
std::wstring   Tr(const std::wstring& en);  // text that arrives at run time (setting titles)
// The form for `n`; English picks `one` for 1, else `other`.
const wchar_t* TrN(uint64_t n, const wchar_t* one, const wchar_t* other);

// `tmpl` with {0}, {1}... replaced by `args`; any other brace is left alone.
std::wstring Fmt(std::wstring_view tmpl, std::initializer_list<std::wstring_view> args);
inline std::wstring TrF(const wchar_t* en, std::initializer_list<std::wstring_view> args) {
    return Fmt(Tr(en), args);
}
inline std::wstring TrNF(uint64_t n, const wchar_t* one, const wchar_t* other,
                         std::initializer_list<std::wstring_view> args) {
    return Fmt(TrN(n, one, other), args);
}

// `value` with `decimals` places and the language's decimal mark ("1.5" / "1,5").
std::wstring FormatDecimal(double value, int decimals);

// The pseudo-locale's rendering of `en` (exposed for tests).
std::wstring Pseudo(std::wstring_view en);

}  // namespace ombra
