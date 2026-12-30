#include "ombra/clip_ops.h"
#include "ombra/clip_ops_platform.h"

#include "ombra/files.h"
#include "ombra/i18n.h"
#include "ombra/log.h"
#include "ombra/paths.h"
#include "ombra/util.h"

#include <algorithm>
#include <cwchar>
#include <cwctype>

namespace ombra {

using namespace clip_ops_detail;

namespace {
// A backslash is an ordinary character in a Linux name.
constexpr const wchar_t* kSlashes = kPathSeparator == L'\\' ? L"\\/" : L"/";
}

std::wstring clip_ops_detail::LockName(const std::wstring& clip) {
    uint64_t h = 1469598103934665603ull;  // FNV-1a
    for (const wchar_t c : LockPath(clip)) h = (h ^ static_cast<uint64_t>(c)) * 1099511628211ull;
    wchar_t hex[17];
    std::swprintf(hex, std::size(hex), L"%016llx", static_cast<unsigned long long>(h));
    return Instance().instance_mutex + L"-clip-" + hex;
}

bool RecycleClip(const std::wstring& path, void* owner) {
    if (!Instance().isolated) return MoveToBin(path, owner);
    // Linux would delete a file that is still being written.
    const bool in_use = DiskFile(path, DiskFile::Mode::kRead).problem() == DiskFile::Problem::kInUse;
    return !in_use && RemoveFile(path);
}

bool ReplaceWithEdited(const std::wstring& src, const std::wstring& edited) {
    const std::optional<FileTimes> times = TimesOf(src);
    if (!RecycleClip(src)) return false;
    if (times) SetTimes(edited, *times);
    if (RenameNew(edited, src, true) == Renamed::kDone) return true;
    // The original is in the Recycle Bin and the edit kept its own name: still both recoverable.
    Log::Warn("clips: replace: rename failed (%d)", LastFileError());
    return false;
}

std::wstring ClipRenameTarget(const std::wstring& clip, const std::wstring& name, std::wstring* why) {
    auto fail = [&](const wchar_t* reason) {
        if (why) *why = reason;
        return std::wstring();
    };
    const size_t slash = clip.find_last_of(kSlashes);
    const std::wstring folder = slash == std::wstring::npos ? std::wstring() : clip.substr(0, slash + 1);
    const std::wstring file = clip.substr(folder.size());
    const size_t dot = file.find_last_of(L'.');
    const std::wstring ext = dot == std::wstring::npos ? std::wstring() : file.substr(dot);

    auto trim = [](std::wstring s) {
        const size_t b = s.find_last_not_of(L" .");
        const size_t a = s.find_first_not_of(L' ');
        if (b == std::wstring::npos || a > b) return std::wstring();
        return s.substr(a, b - a + 1);
    };
    std::wstring stem = trim(name);
    if (stem == file.substr(0, dot == std::wstring::npos ? file.size() : dot)) return clip;  // as prefilled
    if (!ext.empty() && stem.size() >= ext.size() &&
        SameIgnoringCase(stem.substr(stem.size() - ext.size()), ext))
        stem = trim(stem.substr(0, stem.size() - ext.size()));
    if (stem.empty()) return fail(N_(L"Type a name"));
    for (wchar_t c : stem)
        if (c < 0x20 || wcschr(L"<>:\"/\\|?*", c)) return fail(N_(L"A name can't contain \\ / : * ? \" < > |"));
    // The device names, with any extension after them. On Linux too, like the characters above: clips are
    // shared with people on Windows, and lie on drives both systems use.
    std::wstring device = stem.substr(0, stem.find(L'.'));
    device.erase(device.find_last_not_of(L' ') + 1);
    for (auto& c : device) c = static_cast<wchar_t>(std::towupper(c));
    static const wchar_t* const kDevices[] = {L"CON", L"PRN", L"AUX", L"NUL", L"CONIN$", L"CONOUT$"};
    bool reserved = std::any_of(std::begin(kDevices), std::end(kDevices), [&](const wchar_t* d) { return device == d; });
    if (device.size() == 4 && (device.starts_with(L"COM") || device.starts_with(L"LPT")) &&
        (std::iswdigit(device[3]) || wcschr(L"¹²³", device[3])))
        reserved = true;
    if (reserved) return fail(N_(L"Windows keeps that name for itself"));
    const std::wstring target = folder + stem + ext;
    if (NameTooLong(stem + ext, target, clip)) return fail(N_(L"That name is too long"));
    if (LookAtFile(target) && !NamesSameFile(target, clip)) return fail(N_(L"Another file has that name"));
    return target;
}

bool RenameClip(const std::wstring& clip, const std::wstring& target, std::wstring* why) {
    if (target == clip) return true;
    const Renamed result = RenameNew(clip, target);
    if (result == Renamed::kDone) return true;
    Log::Warn("clips: rename %ls failed (%d)", clip.c_str(), LastFileError());
    if (why) {
        *why = result == Renamed::kTaken ? N_(L"Another file has that name")
             : result == Renamed::kInUse ? N_(L"The clip is in use")
                                         : N_(L"Couldn't rename the clip");
    }
    return false;
}

}  // namespace ombra
