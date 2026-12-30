#include "ombra/i18n_platform.h"

#include <windows.h>

#include <cwchar>

#include "ombra/brand.h"
#include "ombra/util.h"

namespace ombra::i18n_detail {

namespace {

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

HRSRC FindPo(HMODULE module, std::string_view code) {
    std::wstring name;
    for (char c : code) name += static_cast<wchar_t>(c >= 'a' && c <= 'z' ? c - 'a' + 'A' : c);
    return module ? FindResourceW(module, name.c_str(), L"PO") : nullptr;
}

}  // namespace

std::wstring EnvVar(const char* name) {
    wchar_t buf[MAX_PATH] = {};
    const DWORD n = GetEnvironmentVariableW(WideFromUtf8(name).c_str(), buf, MAX_PATH);
    return n > 0 && n < MAX_PATH ? std::wstring(buf, n) : std::wstring();
}

bool BuiltInPo(std::string_view code, std::string& out) {
    const TranslationsModule holder;  // `out` is a copy: the mapping goes when this returns
    const HMODULE module = holder.get();
    HRSRC res = FindPo(module, code);
    HGLOBAL h = res ? LoadResource(module, res) : nullptr;
    const void* data = h ? LockResource(h) : nullptr;
    if (!data) return false;
    out.assign(static_cast<const char*>(data), SizeofResource(module, res));
    return true;
}

std::vector<std::string> BuiltInAmong(const std::vector<Language>& languages) {
    const TranslationsModule holder;
    std::vector<std::string> out;
    for (const Language& l : languages)
        if (FindPo(holder.get(), l.code)) out.push_back(l.code);
    return out;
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

std::wstring DecimalMark(const std::string& code) {
    wchar_t mark[8] = {};
    return GetLocaleInfoEx(WideFromUtf8(code).c_str(), LOCALE_SDECIMAL, mark, 8) > 1 ? mark : L"";
}

}  // namespace ombra::i18n_detail
