#include "ombra/i18n.h"

#include <windows.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cwctype>
#include <fstream>
#include <map>
#include <mutex>
#include <sstream>

#include "ombra/brand.h"
#include "ombra/log.h"
#include "ombra/util.h"

namespace ombra {

namespace {

// gettext's Plural-Forms for each language, as an index into msgstr[].
int PluralOne(uint64_t) { return 0; }
int PluralNotOne(uint64_t n) { return n != 1 ? 1 : 0; }
int PluralOver1(uint64_t n) { return n > 1 ? 1 : 0; }
int PluralEastSlavic(uint64_t n) {  // ru uk hr
    if (n % 10 == 1 && n % 100 != 11) return 0;
    if (n % 10 >= 2 && n % 10 <= 4 && (n % 100 < 12 || n % 100 > 14)) return 1;
    return 2;
}
int PluralPolish(uint64_t n) {
    if (n == 1) return 0;
    if (n % 10 >= 2 && n % 10 <= 4 && (n % 100 < 12 || n % 100 > 14)) return 1;
    return 2;
}
int PluralCzech(uint64_t n) { return n == 1 ? 0 : (n >= 2 && n <= 4) ? 1 : 2; }  // cs sk
int PluralRomanian(uint64_t n) {
    if (n == 1) return 0;
    if (n == 0 || (n % 100 > 0 && n % 100 < 20)) return 1;
    return 2;
}
int PluralLithuanian(uint64_t n) {
    if (n % 10 == 1 && n % 100 != 11) return 0;
    if (n % 10 >= 2 && (n % 100 < 10 || n % 100 >= 20)) return 1;
    return 2;
}
int PluralLatvian(uint64_t n) { return n % 10 == 1 && n % 100 != 11 ? 0 : n != 0 ? 1 : 2; }
int PluralSlovenian(uint64_t n) {
    if (n % 100 == 1) return 0;
    if (n % 100 == 2) return 1;
    if (n % 100 == 3 || n % 100 == 4) return 2;
    return 3;
}

// Scripts Inter and Geist both draw (Latin, Cyrillic, Greek). CJK and right-to-left come later.
const std::vector<Language> kLanguages = {
    {"en", L"English", 2, PluralNotOne},
    {"bg", L"Български", 2, PluralNotOne},
    {"ca", L"Català", 2, PluralNotOne},
    {"cs", L"Čeština", 3, PluralCzech},
    {"da", L"Dansk", 2, PluralNotOne},
    {"de", L"Deutsch", 2, PluralNotOne},
    {"el", L"Ελληνικά", 2, PluralNotOne},
    {"es", L"Español", 2, PluralNotOne},
    {"et", L"Eesti", 2, PluralNotOne},
    {"fi", L"Suomi", 2, PluralNotOne},
    {"fr", L"Français", 2, PluralOver1},
    {"hr", L"Hrvatski", 3, PluralEastSlavic},
    {"hu", L"Magyar", 2, PluralNotOne},
    {"id", L"Bahasa Indonesia", 1, PluralOne},
    {"it", L"Italiano", 2, PluralNotOne},
    {"lt", L"Lietuvių", 3, PluralLithuanian},
    {"lv", L"Latviešu", 3, PluralLatvian},
    {"nb", L"Norsk bokmål", 2, PluralNotOne},
    {"nl", L"Nederlands", 2, PluralNotOne},
    {"pl", L"Polski", 3, PluralPolish},
    {"pt-BR", L"Português (Brasil)", 2, PluralOver1},
    {"pt-PT", L"Português (Portugal)", 2, PluralNotOne},
    {"ro", L"Română", 3, PluralRomanian},
    {"ru", L"Русский", 3, PluralEastSlavic},
    {"sk", L"Slovenčina", 3, PluralCzech},
    {"sl", L"Slovenščina", 4, PluralSlovenian},
    {"sv", L"Svenska", 2, PluralNotOne},
    {"tr", L"Türkçe", 2, PluralNotOne},
    {"uk", L"Українська", 3, PluralEastSlavic},
    {"vi", L"Tiếng Việt", 1, PluralOne},
    {"zh-CN", L"简体中文", 1, PluralOne},
};

constexpr const char* kPseudo = "qps-ploc";

bool EqualsNoCase(std::string_view a, std::string_view b) {
    return a.size() == b.size() && _strnicmp(a.data(), b.data(), a.size()) == 0;
}

// What two codes must share for one to stand in for the other: the base language, except that
// Simplified and Traditional Chinese are different written languages, so Chinese also keeps its
// script (an explicit Hans/Hant subtag, else Traditional for Taiwan, Hong Kong and Macau).
std::string FallbackKey(std::string_view code) {
    std::string key(code.substr(0, code.find('-')));
    if (!EqualsNoCase(key, "zh")) return key;
    bool traditional = false;
    for (size_t at = code.find('-'); at != std::string_view::npos;) {
        const size_t next = code.find('-', at + 1);
        const std::string_view sub = code.substr(at + 1, next == std::string_view::npos ? next : next - at - 1);
        if (EqualsNoCase(sub, "Hant") || EqualsNoCase(sub, "CHT")) traditional = true;
        else if (EqualsNoCase(sub, "Hans") || EqualsNoCase(sub, "CHS")) { traditional = false; break; }
        else if (EqualsNoCase(sub, "TW") || EqualsNoCase(sub, "HK") || EqualsNoCase(sub, "MO")) traditional = true;
        at = next;
    }
    return key + (traditional ? "-Hant" : "-Hans");
}

// --- .po parsing --------------------------------------------------------------------------------

// The text of a quoted .po string ("...") with its escapes undone; false if it isn't one.
bool Unquote(std::string_view s, std::string& out) {
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) s.remove_suffix(1);
    if (s.size() < 2 || s.front() != '"' || s.back() != '"') return false;
    s = s.substr(1, s.size() - 2);
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] != '\\') { out += s[i]; continue; }
        if (++i == s.size()) return false;
        switch (s[i]) {
            case 'n': out += '\n'; break;
            case 't': out += '\t'; break;
            case 'r': out += '\r'; break;
            case '"': out += '"'; break;
            case '\\': out += '\\'; break;
            default: return false;
        }
    }
    return true;
}

struct PoEntry {
    std::string context, id, plural;
    std::map<int, std::string> str;
    bool has_context = false, fuzzy = false;
};

std::wstring Key(std::wstring_view context, std::wstring_view id) {
    std::wstring key;
    key.reserve(context.size() + 1 + id.size());
    key.append(context).push_back(L'\x04');
    key.append(id);
    return key;
}

// --- the process language -----------------------------------------------------------------------

struct State {
    std::string     code = "en";
    const Language* language = nullptr;      // nullptr: English or pseudo
    std::unique_ptr<Catalog> catalog;
    bool            pseudo = false;
    // The pseudo-locale's strings, made on first use and kept so Tr's pointers stay valid.
    mutable std::mutex                                     pseudo_mutex;
    mutable std::unordered_map<std::wstring, std::wstring> pseudo_cache;
};

const State kEnglish{};
std::atomic<const State*> g_state{&kEnglish};
std::mutex g_load_mutex;
std::map<std::string, std::unique_ptr<State>> g_loaded;  // never erased: Tr's pointers outlive a switch

std::wstring EnvW(const wchar_t* name) {
    wchar_t buf[MAX_PATH] = {};
    const DWORD n = GetEnvironmentVariableW(name, buf, MAX_PATH);
    return n > 0 && n < MAX_PATH ? std::wstring(buf, n) : std::wstring();
}

// The module the "PO" resources live in: ombra-ui.exe, which is this process or sits beside it
// (the engine, the tests). Mapped as data only while a caller reads it: a resident engine holding
// the image would lock ombra-ui.exe against an update or a rebuild.
class TranslationsModule {
public:
    TranslationsModule() {
        wchar_t exe[MAX_PATH] = {};
        const DWORD n = GetModuleFileNameW(nullptr, exe, MAX_PATH);
        if (n == 0 || n >= MAX_PATH) return;
        std::wstring path(exe, n);
        const size_t slash = path.find_last_of(L"\\/") + 1;
        if (_wcsicmp(path.c_str() + slash, L"" OMBRA_UI_EXE) == 0) {
            module_ = GetModuleHandleW(nullptr);
            return;
        }
        path.resize(slash);
        path += L"" OMBRA_UI_EXE;
        module_ = LoadLibraryExW(path.c_str(), nullptr,
                                 LOAD_LIBRARY_AS_DATAFILE | LOAD_LIBRARY_AS_IMAGE_RESOURCE);
        owned_ = module_ != nullptr;
    }
    ~TranslationsModule() { if (owned_) FreeLibrary(module_); }
    TranslationsModule(const TranslationsModule&) = delete;
    TranslationsModule& operator=(const TranslationsModule&) = delete;
    HMODULE get() const { return module_; }

private:
    HMODULE module_ = nullptr;
    bool owned_ = false;
};

std::wstring ResourceName(std::string_view code) {
    std::wstring name;
    for (char c : code) name += static_cast<wchar_t>(c >= 'a' && c <= 'z' ? c - 'a' + 'A' : c);
    return name;
}

bool ReadFileBytes(const std::wstring& path, std::string& out) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return false;
    std::ostringstream ss;
    ss << f.rdbuf();
    out = ss.str();
    return true;
}

// The .po text for `code`: OMBRA_LANG_DIR's file first, else the built-in resource.
bool PoText(std::string_view code, std::string& out) {
    if (const std::wstring dir = EnvW(L"OMBRA_LANG_DIR"); !dir.empty()) {
        if (ReadFileBytes(dir + L"\\" + WideFromUtf8(std::string(code)) + L".po", out)) return true;
    }
    const TranslationsModule holder;  // `out` is a copy: the mapping goes when this returns
    const HMODULE module = holder.get();
    if (!module) return false;
    HRSRC res = FindResourceW(module, ResourceName(code).c_str(), L"PO");
    HGLOBAL h = res ? LoadResource(module, res) : nullptr;
    const void* data = h ? LockResource(h) : nullptr;
    if (!data) return false;
    out.assign(static_cast<const char*>(data), SizeofResource(module, res));
    return true;
}

std::vector<std::string> PreferredUiLanguages() {
    ULONG count = 0, size = 0;
    if (!GetUserPreferredUILanguages(MUI_LANGUAGE_NAME, &count, nullptr, &size) || size == 0) return {};
    std::vector<wchar_t> buf(size);
    if (!GetUserPreferredUILanguages(MUI_LANGUAGE_NAME, &count, buf.data(), &size)) return {};
    std::vector<std::string> out;
    for (const wchar_t* p = buf.data(); *p; p += wcslen(p) + 1) out.push_back(NarrowUtf8(p));
    return out;
}

const State& Current() { return *g_state.load(std::memory_order_acquire); }

}  // namespace

const std::vector<Language>& KnownLanguages() { return kLanguages; }

const Language* FindLanguage(std::string_view code) {
    for (const Language& l : kLanguages)
        if (EqualsNoCase(l.code, code)) return &l;
    return nullptr;
}

// --- Catalog ------------------------------------------------------------------------------------

std::unique_ptr<Catalog> Catalog::Parse(std::string_view po, int forms, std::string* error) {
    auto fail = [&](int line, const char* what) -> std::unique_ptr<Catalog> {
        if (error) *error = "line " + std::to_string(line) + ": " + what;
        return nullptr;
    };
    if (po.size() >= 3 && po.substr(0, 3) == "\xEF\xBB\xBF") po.remove_prefix(3);

    auto catalog = std::unique_ptr<Catalog>(new Catalog());
    std::vector<PoEntry> entries(1);
    std::string* target = nullptr;  // where a continuation line ("...") goes
    bool header_seen = false;
    int  line_no = 0;

    for (size_t at = 0; at <= po.size();) {
        size_t end = po.find('\n', at);
        if (end == std::string_view::npos) end = po.size();
        std::string_view line = po.substr(at, end - at);
        at = end + 1;
        ++line_no;
        while (!line.empty() && (line.front() == ' ' || line.front() == '\t')) line.remove_prefix(1);
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);

        // A new entry starts at its flags, msgctxt or msgid, whichever comes first.
        const PoEntry& cur = entries.back();
        const bool has_body = !cur.id.empty() || !cur.str.empty();
        const bool started = cur.has_context || has_body;
        if (line.empty()) { target = nullptr; continue; }
        if (line[0] == '#') {
            target = nullptr;
            if (line.substr(0, 2) == "#~") continue;  // obsolete
            if (line.substr(0, 2) == "#,") {
                if (started) entries.emplace_back();
                if (line.find("fuzzy") != std::string_view::npos) entries.back().fuzzy = true;
            }
            continue;
        }
        if (line[0] == '"') {
            if (!target || !Unquote(line, *target)) return fail(line_no, "stray or malformed string");
            continue;
        }
        const size_t space = line.find(' ');
        if (space == std::string_view::npos) return fail(line_no, "keyword without a string");
        const std::string_view keyword = line.substr(0, space);
        std::string_view value = line.substr(space + 1);
        if ((keyword == "msgctxt" && started) || (keyword == "msgid" && has_body)) entries.emplace_back();
        PoEntry& e = entries.back();
        if (keyword == "msgctxt") { e.has_context = true; target = &e.context; }
        else if (keyword == "msgid") target = &e.id;
        else if (keyword == "msgid_plural") target = &e.plural;
        else if (keyword == "msgstr") target = &e.str[0];
        else if (keyword.substr(0, 7) == "msgstr[" && keyword.back() == ']') {
            const int form = std::atoi(std::string(keyword.substr(7)).c_str());
            if (form < 0 || form >= 8) return fail(line_no, "bad plural index");
            target = &e.str[form];
        } else {
            return fail(line_no, "unknown keyword");
        }
        if (!Unquote(value, *target)) return fail(line_no, "malformed string");
    }

    for (const PoEntry& e : entries) {
        if (e.id.empty() && !e.has_context) {
            if (e.str.empty()) continue;
            // The header: its nplurals must be the language's.
            header_seen = true;
            const std::string& h = e.str.begin()->second;
            const size_t np = h.find("nplurals=");
            if (np == std::string::npos) return fail(0, "header has no Plural-Forms");
            if (std::atoi(h.c_str() + np + 9) != forms) return fail(0, "nplurals doesn't match the language");
            continue;
        }
        if (e.fuzzy || e.id.empty()) continue;
        std::vector<std::wstring> out;
        if (e.plural.empty()) {
            auto it = e.str.find(0);
            if (it == e.str.end() || it->second.empty()) continue;
            out.push_back(WideFromUtf8(it->second));
        } else {
            for (int f = 0; f < forms; ++f) {
                auto it = e.str.find(f);
                if (it == e.str.end() || it->second.empty()) { out.clear(); break; }
                out.push_back(WideFromUtf8(it->second));
            }
            if (out.empty()) continue;
        }
        catalog->entries_[Key(WideFromUtf8(e.context), WideFromUtf8(e.id))] = std::move(out);
    }
    if (!header_seen) return fail(0, "no header entry");
    return catalog;
}

const wchar_t* Catalog::Find(std::wstring_view context, std::wstring_view id) const {
    auto it = entries_.find(Key(context, id));
    return it == entries_.end() ? nullptr : it->second.front().c_str();
}

const wchar_t* Catalog::FindPlural(std::wstring_view context, std::wstring_view id, int form) const {
    auto it = entries_.find(Key(context, id));
    if (it == entries_.end() || form < 0 || form >= static_cast<int>(it->second.size())) return nullptr;
    return it->second[form].c_str();
}

// --- choosing the language ----------------------------------------------------------------------

std::string ResolveLanguage(std::string_view setting, const std::vector<std::string>& preferred,
                            const std::vector<std::string>& available) {
    auto find_exact = [&](std::string_view code) -> const std::string* {
        for (const std::string& a : available)
            if (EqualsNoCase(a, code)) return &a;
        return nullptr;
    };
    if (EqualsNoCase(setting, kPseudo)) return kPseudo;
    if (!EqualsNoCase(setting, "auto")) {
        if (const std::string* a = find_exact(setting)) return *a;
        return "en";
    }
    for (const std::string& want : preferred) {
        if (const std::string* a = find_exact(want)) return *a;
        for (const std::string& a : available)
            if (EqualsNoCase(FallbackKey(a), FallbackKey(want))) return a;
    }
    return "en";
}

std::vector<std::string> AvailableLanguages() {
    std::vector<std::string> out{"en"};
    const std::wstring dir = EnvW(L"OMBRA_LANG_DIR");
    const TranslationsModule holder;
    const HMODULE module = holder.get();
    for (const Language& l : kLanguages) {
        if (std::string_view(l.code) == "en") continue;
        const bool file = !dir.empty() &&
            GetFileAttributesW((dir + L"\\" + WideFromUtf8(l.code) + L".po").c_str()) != INVALID_FILE_ATTRIBUTES;
        if (file || (module && FindResourceW(module, ResourceName(l.code).c_str(), L"PO")))
            out.push_back(l.code);
    }
    return out;
}

std::string AutoLanguage(const std::vector<std::string>& available) {
    return ResolveLanguage("auto", PreferredUiLanguages(), available);
}

std::string ResolveUiLanguage(const std::string& setting) {
    std::string want = setting.empty() ? "auto" : setting;
    if (const std::wstring env = EnvW(L"OMBRA_UI_LANG"); !env.empty()) want = NarrowUtf8(env);
    return ResolveLanguage(want, PreferredUiLanguages(), AvailableLanguages());
}

void SetUiLanguage(const std::string& setting) {
    const std::string code = ResolveUiLanguage(setting);

    std::lock_guard lock(g_load_mutex);
    if (code == "en") { g_state.store(&kEnglish, std::memory_order_release); return; }
    if (auto it = g_loaded.find(code); it != g_loaded.end()) {
        g_state.store(it->second.get(), std::memory_order_release);
        return;
    }
    auto state = std::make_unique<State>();
    state->code = code;
    std::string pseudo_po;
    if (code == kPseudo && !PoText(kPseudo, pseudo_po)) {
        state->pseudo = true;  // every call marked
    } else if (code == kPseudo) {
        // OMBRA_LANG_DIR's qps-ploc.po (scripts/i18n.py pseudo): only the template's text is
        // marked, so a string the extractor misses stays English on screen.
        std::string error;
        state->language = FindLanguage("en");
        state->catalog = Catalog::Parse(pseudo_po, state->language->forms, &error);
        if (!state->catalog) {
            Log::Error("i18n: qps-ploc.po: %s; marking every string", error.c_str());
            state->language = nullptr;
            state->pseudo = true;
        } else {
            Log::Info("i18n: qps-ploc from the template, %zu strings", state->catalog->size());
        }
    } else {
        state->language = FindLanguage(code);
        std::string text, error;
        if (!state->language || !PoText(code, text)) {
            Log::Error("i18n: no translation for %s", code.c_str());
            g_state.store(&kEnglish, std::memory_order_release);
            return;
        }
        state->catalog = Catalog::Parse(text, state->language->forms, &error);
        if (!state->catalog) {
            Log::Error("i18n: %s.po: %s; staying in English", code.c_str(), error.c_str());
            g_state.store(&kEnglish, std::memory_order_release);
            return;
        }
        Log::Info("i18n: %s, %zu strings", code.c_str(), state->catalog->size());
    }
    g_state.store(g_loaded.emplace(code, std::move(state)).first->second.get(), std::memory_order_release);
}

std::string UiLanguage() { return Current().code; }

// --- lookups ------------------------------------------------------------------------------------

namespace {

const wchar_t* PseudoOf(const State& s, const wchar_t* en) {
    std::lock_guard lock(s.pseudo_mutex);
    auto [it, fresh] = s.pseudo_cache.try_emplace(en);
    if (fresh) it->second = Pseudo(en);
    return it->second.c_str();
}

}  // namespace

const wchar_t* TrC(const wchar_t* context, const wchar_t* en) {
    const State& s = Current();
    if (!en || (!s.catalog && !s.pseudo)) return en;
    if (s.pseudo) return PseudoOf(s, en);
    const wchar_t* t = s.catalog->Find(context ? context : L"", en);
    return t ? t : en;
}

const wchar_t* Tr(const wchar_t* en) { return TrC(nullptr, en); }

std::wstring Tr(const std::wstring& en) { return Tr(en.c_str()); }

const wchar_t* TrN(uint64_t n, const wchar_t* one, const wchar_t* other) {
    const wchar_t* english = n == 1 ? one : other;
    const State& s = Current();
    if (s.pseudo) return PseudoOf(s, english);
    if (!s.catalog) return english;
    const wchar_t* t = s.catalog->FindPlural(L"", one, s.language->plural(n));
    return t ? t : english;
}

std::wstring Fmt(std::wstring_view tmpl, std::initializer_list<std::wstring_view> args) {
    std::wstring out;
    out.reserve(tmpl.size() + 16);
    for (size_t i = 0; i < tmpl.size(); ++i) {
        if (tmpl[i] == L'{') {
            size_t j = i + 1;
            size_t index = 0;
            while (j < tmpl.size() && tmpl[j] >= L'0' && tmpl[j] <= L'9') index = index * 10 + (tmpl[j++] - L'0');
            if (j > i + 1 && j < tmpl.size() && tmpl[j] == L'}' && index < args.size()) {
                out.append(*(args.begin() + index));
                i = j;
                continue;
            }
        }
        out.push_back(tmpl[i]);
    }
    return out;
}

std::wstring FormatDecimal(double value, int decimals) {
    wchar_t buf[64];
    swprintf_s(buf, L"%.*f", decimals, value);
    std::wstring s = buf;
    const State& st = Current();
    if (st.language) {
        wchar_t mark[8] = {};
        const std::wstring locale = WideFromUtf8(st.code);
        if (GetLocaleInfoEx(locale.c_str(), LOCALE_SDECIMAL, mark, 8) > 1 && mark[0] != L'.') {
            if (const size_t dot = s.find(L'.'); dot != std::wstring::npos) s.replace(dot, 1, mark);
        }
    }
    return s;
}

std::wstring Pseudo(std::wstring_view en) {
    static constexpr std::wstring_view kFrom = L"aceinosuyACEINOSUY";
    static constexpr std::wstring_view kTo   = L"åçéîñöšûýÅÇÉÎÑÖŠÛÝ";
    if (en.empty()) return {};  // an empty detail or button stays absent
    std::wstring out = L"[";
    size_t letters = 0;
    for (size_t i = 0; i < en.size(); ++i) {
        // {0} placeholders pass through untouched.
        if (en[i] == L'{') {
            const size_t close = en.find(L'}', i);
            if (close != std::wstring_view::npos) {
                out.append(en.substr(i, close - i + 1));
                i = close;
                continue;
            }
        }
        const size_t k = kFrom.find(en[i]);
        out.push_back(k == std::wstring_view::npos ? en[i] : kTo[k]);
        if (iswalpha(en[i])) ++letters;
    }
    out.append((letters * 35 + 99) / 100, L'~');  // translations run ~35% longer than English
    out.push_back(L']');
    return out;
}

}  // namespace ombra
