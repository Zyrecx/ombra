#include "ombra/diagnostics.h"

#include "ombra/brand.h"
#include "ombra/config.h"
#include "ombra/crash.h"
#include "ombra/diagnostics_system.h"
#include "ombra/files.h"
#include "ombra/paths.h"
#include "ombra/util.h"
#include "ombra/version.h"
#include "ombra/zip_writer.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cwchar>
#include <filesystem>
#include <sstream>

namespace ombra {

namespace {

constexpr std::string_view kOpen   = "\xC2\xAB";  // «
constexpr std::string_view kClose  = "\xC2\xBB";  // »

bool IsSep(char c) { return c == '\\' || c == '/'; }

// A path starts with a drive (C:\ or C:/, not inside a word) or a UNC prefix (\\server), as written
// or JSON-escaped (C:\\, \\\\server: config.json, the settings: line). 0 = no path, 1 = a path,
// 2 = a JSON-escaped one. On Linux also at a slash that doesn't go on from a word or a URL's scheme.
int PathStartsAt(std::string_view s, size_t i) {
    auto alnum = [&](size_t k) { return k < s.size() && std::isalnum(static_cast<unsigned char>(s[k])); };
    auto bs    = [&](size_t k) { return k < s.size() && s[k] == '\\'; };
    if (i + 2 < s.size() && std::isalpha(static_cast<unsigned char>(s[i])) && s[i + 1] == ':' && IsSep(s[i + 2])) {
        if (i > 0 && alnum(i - 1)) return 0;
        return bs(i + 2) && bs(i + 3) ? 2 : 1;
    }
    // Not after a word, %VAR% or another backslash: "%USERPROFILE%\\Videos" is a JSON-escaped
    // relative path, not \\Videos.
    if (bs(i) && bs(i + 1) && (i == 0 || (!bs(i - 1) && !alnum(i - 1) && s[i - 1] != '%'))) {
        if (bs(i + 2) && bs(i + 3) && alnum(i + 4)) return 2;
        if (alnum(i + 2)) return 1;
    }
    if (kPathSeparator == L'/' && i + 1 < s.size() && s[i] == '/') {
        const char next = s[i + 1], before = i > 0 ? s[i - 1] : ' ';
        if (next == '/' || next == '"' || std::isspace(static_cast<unsigned char>(next))) return 0;
        // Not in "60/1", "./logs", "<path>/clip.mp4" or "https://".
        if ((i > 0 && alnum(i - 1)) || before == '.' || before == '_' || before == '-' || before == '>') return 0;
        if (before == '/' && i > 1 && s[i - 2] == ':') return 0;
        return 1;
    }
    return 0;
}

// Where a path that starts at `i` ends. Paths hold spaces, commas, parentheses and apostrophes, so the end
// is a double quote, a line or field break, two spaces (log columns), " key=" (the next pair) or another path.
size_t PathEnd(std::string_view s, size_t i) {
    for (; i < s.size(); ++i) {
        const char c = s[i];
        if (c == '"' || c == '\r' || c == '\n' || c == '\t' || c == '<' || c == '>' ||
            c == '|' || c == '\xC2' /* « » */)
            return i;
        if (c == ',' && PathStartsAt(s, i + 1)) return i;
        if (c == ' ') {
            if (i + 1 < s.size() && (s[i + 1] == ' ' || PathStartsAt(s, i + 1))) return i;
            size_t j = i + 1;
            while (j < s.size() && (std::isalnum(static_cast<unsigned char>(s[j])) || s[j] == '_' || s[j] == '.')) ++j;
            if (j > i + 1 && j < s.size() && s[j] == '=') return i;
        }
    }
    return s.size();
}

// One pass, longest name first at each position, so a replacement ("<user>") is never matched
// again by another name. ASCII case-insensitive; other bytes must match exactly.
std::string ReplaceNames(const std::string& text, const ScrubContext& ctx) {
    auto names = ctx.names;
    names.erase(std::remove_if(names.begin(), names.end(), [](const auto& n) { return n.first.size() < 3; }),
                names.end());
    std::sort(names.begin(), names.end(), [](const auto& a, const auto& b) { return a.first.size() > b.first.size(); });
    if (names.empty()) return text;
    auto lower = [](char c) { return static_cast<char>(std::tolower(static_cast<unsigned char>(c))); };
    std::string out;
    out.reserve(text.size());
    for (size_t i = 0; i < text.size();) {
        bool hit = false;
        for (const auto& [name, replacement] : names) {
            if (text.size() - i < name.size()) continue;
            size_t k = 0;
            while (k < name.size() && lower(text[i + k]) == lower(name[k])) ++k;
            if (k == name.size()) {
                out += replacement;
                i += name.size();
                hit = true;
                break;
            }
        }
        if (!hit) out.push_back(text[i++]);
    }
    return out;
}

// The names of the files in `dir` that end in `extension` (".log"), in order.
std::vector<std::wstring> List(const std::wstring& dir, const wchar_t* extension) {
    namespace fs = std::filesystem;
    std::vector<std::wstring> names;
    std::error_code           error;
    for (fs::directory_iterator it(fs::path(dir), error), end; !error && it != end; it.increment(error)) {
        std::error_code unreadable;
        if (it->is_directory(unreadable)) continue;
        if (SameIgnoringCase(PathText(it->path().extension()), extension))
            names.push_back(PathText(it->path().filename()));
    }
    std::sort(names.begin(), names.end());
    return names;
}

// "ombra-20261106.log", "samples-20261106.csv", "samples-20261106-1.csv" (a second file the same
// day) -> "20261106": the first 8 digits after a '-' that end at '.' or '-'. "" if none.
std::string DateOf(const std::wstring& name) {
    for (size_t i = name.find(L'-'); i != std::wstring::npos; i = name.find(L'-', i + 1)) {
        if (i + 9 >= name.size() || (name[i + 9] != L'.' && name[i + 9] != L'-')) continue;
        std::string d;
        for (size_t k = i + 1; k <= i + 8 && name[k] >= L'0' && name[k] <= L'9'; ++k)
            d.push_back(static_cast<char>(name[k]));
        if (d.size() == 8) return d;
    }
    return {};
}

// YYYYMMDD `days - 1` days before `today`.
std::string FirstDay(const std::string& today, int days) {
    using namespace std::chrono;
    const sys_days       last = year{std::stoi(today.substr(0, 4))} / std::stoi(today.substr(4, 2)) / std::stoi(today.substr(6, 2));
    const year_month_day first{last - std::chrono::days{(std::max)(days - 1, 0)}};
    char                 buf[32];
    std::snprintf(buf, sizeof(buf), "%04d%02u%02u", static_cast<int>(first.year()), static_cast<unsigned>(first.month()),
                  static_cast<unsigned>(first.day()));
    return buf;
}

constexpr const char* kReadme =
    "Ombra diagnostics bundle\r\n"
    "\r\n"
    "logs/, telemetry/, crashes/*.txt, config.json and system.txt are scrubbed: folders in paths,\r\n"
    "window titles, device names and your user and computer names are replaced. Exe, clip and GPU\r\n"
    "names are kept.\r\n"
    "\r\n"
    "crashes/*.dmp are memory snapshots of a crashed Ombra process. Your user and computer names are\r\n"
    "masked in them where they're found (in folder paths, for one), but the rest can't be scrubbed:\r\n"
    "they may hold other folder names or window titles. Delete them before sharing if that matters to you.\r\n";

}  // namespace

std::string ScrubText(std::string_view text, const ScrubContext& ctx) {
    std::string out;
    out.reserve(text.size());
    for (size_t i = 0; i < text.size();) {
        if (text.compare(i, kOpen.size(), kOpen) == 0) {
            // The last » on the line, not the first: titles hold » themselves ("Forum » Thread").
            // Over-redacting the rest of a line is the safe way to be wrong.
            const size_t eol   = std::min(text.find('\n', i), text.size());
            const size_t close = text.substr(0, eol).rfind(kClose);
            if (close != std::string_view::npos && close >= i + kOpen.size()) {
                out += kOpen;
                out += "redacted";
                out += kClose;
                i = close + kClose.size();
                continue;
            }
        }
        if (const int kind = PathStartsAt(text, i)) {
            size_t end = PathEnd(text, i);
            while (end > i && (text[end - 1] == ' ' || text[end - 1] == '.')) --end;  // "... in C:\x." prose
            size_t last = end;
            while (last > i && !IsSep(text[last - 1])) --last;
            // A JSON-escaped path keeps its escaping, so config.json stays valid JSON.
            out += kind == 2 ? "<path>\\\\" : text[i] == '/' ? "<path>/" : "<path>\\";
            out.append(text.substr(last, end - last));
            i = end;
            continue;
        }
        out.push_back(text[i++]);
    }
    return ReplaceNames(out, ctx);
}

namespace {

wchar_t FoldAscii(wchar_t c) { return c >= L'A' && c <= L'Z' ? static_cast<wchar_t>(c - L'A' + L'a') : c; }

// Whether `units` (code units of `width` bytes, little-endian) sit at `at` in `bytes`, ASCII
// letters in any case.
bool UnitsAt(const std::string& bytes, size_t at, const std::wstring& units, size_t width) {
    if (at + units.size() * width > bytes.size()) return false;
    for (size_t k = 0; k < units.size(); ++k) {
        const auto* p    = reinterpret_cast<const unsigned char*>(bytes.data() + at + k * width);
        const wchar_t c  = width == 2 ? static_cast<wchar_t>(p[0] | (p[1] << 8)) : static_cast<wchar_t>(p[0]);
        if (FoldAscii(c) != FoldAscii(units[k])) return false;
    }
    return true;
}

// Whether the unit at `at` (of `width` bytes) could continue a name: an ASCII letter or digit.
// Anything else ends it, non-ASCII included: a dump's binary often sits right against a string
// (one real dump had 0x8000 just before the name), and masking a little too
// much costs nothing while missing the name leaks it. Out of range counts as not, so a name at
// either end of the dump still matches.
bool NameUnitAt(const std::string& bytes, size_t at, size_t width) {
    if (at + width > bytes.size()) return false;
    const auto*   p = reinterpret_cast<const unsigned char*>(bytes.data() + at);
    const wchar_t c = width == 2 ? static_cast<wchar_t>(p[0] | (p[1] << 8)) : static_cast<wchar_t>(p[0]);
    return (c >= L'0' && c <= L'9') || (FoldAscii(c) >= L'a' && FoldAscii(c) <= L'z');
}

// A whole name, not part of a longer word: "user" in "\Users\user\" but not in "user32.dll".
bool WholeNameAt(const std::string& bytes, size_t at, size_t units, size_t width) {
    return (at < width || !NameUnitAt(bytes, at - width, width)) && !NameUnitAt(bytes, at + units * width, width);
}

void Mask(std::string& bytes, size_t at, size_t units, size_t width) {
    for (size_t k = 0; k < units; ++k) {
        bytes[at + k * width] = '_';
        if (width == 2) bytes[at + k * width + 1] = 0;
    }
}

}  // namespace

size_t MaskNamesInDump(std::string& dump, const ScrubContext& ctx) {
    static const std::wstring kUsersBack = L"\\users\\", kUsersFwd = L"/users/";
    size_t                    masked     = 0;
    auto                      names      = ctx.names;  // longest first, as ScrubText: "ana.silva" before "ana"
    std::stable_sort(names.begin(), names.end(), [](const auto& a, const auto& b) { return a.first.size() > b.first.size(); });
    for (const auto& entry : names) {
        if (entry.first.size() < 3) continue;  // as ScrubText
        const std::wstring wide = WideFromUtf8(entry.first);
        if (wide.size() < 3) continue;
        // UTF-16: anywhere, at either byte parity (a dump's strings aren't always 2-aligned).
        for (size_t i = 0; i + wide.size() * 2 <= dump.size(); ++i) {
            if (FoldAscii(static_cast<unsigned char>(dump[i])) != FoldAscii(wide[0]) && wide[0] < 0x80) continue;
            if (!UnitsAt(dump, i, wide, 2) || !WholeNameAt(dump, i, wide.size(), 2)) continue;
            Mask(dump, i, wide.size(), 2);
            i += wide.size() * 2 - 1;
            ++masked;
        }
        // 8-bit: the UTF-8 bytes, as one unit each.
        std::wstring narrow;
        for (unsigned char c : entry.first) narrow.push_back(static_cast<wchar_t>(c));
        const bool bare = narrow.size() >= 8;
        for (size_t i = 0; i + narrow.size() <= dump.size(); ++i) {
            if (FoldAscii(static_cast<unsigned char>(dump[i])) != FoldAscii(narrow[0])) continue;
            const bool anchored = i >= 7 && (UnitsAt(dump, i - 7, kUsersBack, 1) || UnitsAt(dump, i - 7, kUsersFwd, 1));
            if (!(bare || anchored) || !UnitsAt(dump, i, narrow, 1) || !WholeNameAt(dump, i, narrow.size(), 1))
                continue;
            Mask(dump, i, narrow.size(), 1);
            i += narrow.size() - 1;
            ++masked;
        }
    }
    return masked;
}

std::string SystemInfo() { return std::string("Ombra ") + AppVersion() + " (" + BuildCommit() + ")\n" + MachineInfo(); }

std::string BugReportUrl(const std::string& machine_info, const std::string& reference) {
    const auto enc = [](std::string_view v) {
        std::string out;
        for (unsigned char ch : v) {
            if (std::isalnum(ch) || ch == '-' || ch == '_' || ch == '.' || ch == '~') {
                out += static_cast<char>(ch);
            } else {
                char hex[4];
                std::snprintf(hex, sizeof(hex), "%%%02X", ch);
                out += hex;
            }
        }
        return out;
    };
    std::string windows, gpus;
    std::istringstream in(machine_info);
    for (std::string line; std::getline(in, line);) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.rfind("Windows build ", 0) == 0) windows = "Windows 11 (build " + line.substr(14) + ")";
        if (line.rfind("Linux system ", 0) == 0) windows = line.substr(13);  // the form has one field for the system
        if (line.rfind("GPU ", 0) != 0) continue;
        const size_t colon = line.find(": "), end = line.find("  vendor 0x");
        if (colon == std::string::npos || end == std::string::npos || end <= colon) continue;
        if (line.compare(end + 11, 4, "1414") == 0) continue;  // Microsoft Basic Render Driver
        gpus += (gpus.empty() ? "" : " + ") + line.substr(colon + 2, end - colon - 2);
    }
    std::string url = std::string(kRepoUrl) + "/issues/new?template=bug_report.yml&version=" + enc(AppVersion());
    if (!gpus.empty()) url += "&gpu=" + enc(gpus.substr(0, 200));
    if (!windows.empty()) url += "&windows=" + enc(windows);
    if (!reference.empty()) url += "&logs=" + enc("Sent from Settings, reference " + reference);
    return url;
}

std::wstring DefaultBundlePath() {
    std::wstring dir;
    if (Instance().isolated) {
        dir = Instance().data_dir;  // tests and --drive never write into the user's Downloads
    } else {
        dir = DownloadsFolder();
    }
    if (dir.empty()) return {};
    const std::tm now = LocalTimeNow();
    wchar_t       when[32];
    std::swprintf(when, std::size(when), L"%04d-%02d-%02d %02d-%02d", now.tm_year + 1900, now.tm_mon + 1, now.tm_mday,
                  now.tm_hour, now.tm_min);
    const std::wstring stem = JoinPath(dir, OMBRA_PRODUCT_NAME L" logs ") + when;
    std::wstring       path = stem + L".zip";
    for (int n = 2; LookAtFile(path) && n < 100; ++n)
        path = stem + L"-" + std::to_wstring(n) + L".zip";
    return path;
}

BundleResult WriteDiagnosticsBundle(const std::wstring& zip_path, const BundleOptions& options) {
    BundleResult       result;
    const std::wstring data = Instance().data_dir;
    if (data.empty()) {
        result.error = "no data folder";
        return result;
    }
    std::string today = options.today;
    if (today.empty()) {
        const std::tm now = LocalTimeNow();
        char          buf[40];
        std::snprintf(buf, sizeof(buf), "%04d%02d%02d", now.tm_year + 1900, now.tm_mon + 1, now.tm_mday);
        today = buf;
    }
    const std::string  first = FirstDay(today, options.days);
    const ScrubContext ctx   = MachineScrubContext();
    ZipWriter          zip;

    zip.Add("README.txt", kReadme);
    zip.Add("system.txt", ScrubText(SystemInfo(), ctx));
    auto add_dated = [&](const wchar_t* sub, const wchar_t* extension, const char* folder) {
        const std::wstring dir = JoinPath(data, sub);
        for (const std::wstring& name : List(dir, extension)) {
            const std::string date = DateOf(name);
            if (date.empty() || date < first || date > today) continue;
            zip.Add(std::string(folder) + "/" + NarrowUtf8(name), ScrubText(ReadWhileWritten(JoinPath(dir, name)), ctx));
        }
    };
    add_dated(L"logs", L".log", "logs");
    add_dated(L"telemetry", L".csv", "telemetry");
    // Crash reports: every one kept (crash.h prunes to 5), whatever their age.
    const std::wstring crashes = JoinPath(data, L"crashes");
    for (const std::wstring& name : List(crashes, L".txt"))
        zip.Add("crashes/" + NarrowUtf8(name), ScrubText(ReadWhileWritten(JoinPath(crashes, name)), ctx));
    for (const std::wstring& name : List(crashes, L".dmp")) {
        const std::wstring path = JoinPath(crashes, name);
        if (const auto dump_file = LookAtFile(path); dump_file && dump_file->bytes > crash::kMaxDumpBytes) {
            zip.Add("crashes/" + NarrowUtf8(name) + ".left-out.txt",
                    "Too big for this zip: " + std::to_string(dump_file->bytes) + " bytes.\n");
            continue;
        }
        std::string dump = ReadWhileWritten(path);
        MaskNamesInDump(dump, ctx);
        zip.Add("crashes/" + NarrowUtf8(name), dump);
    }
    const std::wstring config = JoinPath(ConfigDirW(), L"config.json");
    if (LookAtFile(config)) zip.Add("config.json", ScrubText(ReadWhileWritten(config), ctx));

    zip.Finish();
    result.files = zip.Count();
    result.bytes = zip.Bytes().size();
    if (result.bytes > 0xFFFFFFFFull) {  // no ZIP64 (zip_writer.h); offsets would wrap
        result.error = "the bundle is over 4 GB";
        return result;
    }
    result.ok    = zip.Write(zip_path);
    if (!result.ok) result.error = "could not write the zip (error " + std::to_string(LastFileError()) + ")";
    return result;
}

}  // namespace ombra
