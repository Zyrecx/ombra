#include "ombra/derived_clip.h"
#include "ombra/derived_clip_platform.h"

#include "ombra/clip_file.h"
#include "ombra/files.h"
#include "ombra/log.h"
#include "ombra/paths.h"
#include "ombra/save.h"
#include "ombra/util.h"

#include <atomic>
#include <cstdint>
#include <utility>

namespace ombra {

using namespace derived_clip_detail;

namespace {

struct ClipName {
    std::wstring dir;   // with its separator
    std::wstring stem;
};

ClipName Split(const std::wstring& path) {
    const size_t slash = path.find_last_of(kPathSeparators);
    ClipName     out;
    if (slash != std::wstring::npos) out.dir = path.substr(0, slash + 1);
    out.stem         = path.substr(out.dir.size());
    const size_t dot = out.stem.find_last_of(L'.');
    if (dot != std::wstring::npos && dot > 0) out.stem.resize(dot);
    return out;
}

// `stem` cut so that the whole name fits.
std::wstring NameWith(const std::wstring& before, const std::wstring& stem, const std::wstring& after) {
    return before + FitFileName(stem, FileNameLength(before) + FileNameLength(after)) + after;
}

}  // namespace

std::wstring ClipInsideRoot(const std::wstring& clip, const std::wstring& root) {
    const std::wstring file = FinalPath(clip, false);
    std::wstring       dir  = FinalPath(root, true);
    if (file.empty() || dir.empty()) return {};
    if (dir.back() != kPathSeparator) dir += kPathSeparator;
    if (file.size() <= dir.size() || !SamePath(file.substr(0, dir.size()), dir)) return {};
    return file;
}

std::wstring DerivedClipPath(const std::wstring& src, const std::wstring& label) {
    const ClipName name = Split(src);
    for (int n = 1; n < 1000; ++n) {
        const std::wstring number = n == 1 ? L"" : L" " + std::to_wstring(n);
        const std::wstring path   = name.dir + NameWith(L"", name.stem, L" (" + label + number + L").mp4");
        if (!NameTaken(path)) return path;
    }
    return {};
}

bool DerivedClip::Begin(const std::wstring& src, const std::wstring& label, WakeEvent::NativeHandle& writer, std::string& error) {
    writer = WakeEvent::kNoHandle;
    if (Started()) {
        error = "a clip is already being written";
        return false;
    }
    const auto facts = LookAtFile(src);
    if (label.empty() || !facts || facts->folder) {
        error = "the clip can't be found";
        return false;
    }
    const ClipName     name = Split(src);
    const std::wstring dir  = name.dir.empty() ? std::wstring(L".") + kPathSeparator : name.dir;
    // A floor, not a bound: the new clip may be larger than its source.
    const auto free_bytes = FreeBytesAt(dir);
    if (free_bytes && *free_bytes < ClipRoomNeeded(facts->bytes)) {
        error = "there isn't enough free space beside the clip";
        return false;
    }
    SweepLeftovers(dir);

    static std::atomic<uint32_t> serial{0};
    Made                         made = Made::kTaken;
    for (int attempt = 0; attempt < 8 && made == Made::kTaken; ++attempt) {
        temp_ = name.dir + NameWith(L".", name.stem, L" (" + label + L") " + std::to_wstring(OwnProcessId()) + L"-" +
                                                         std::to_wstring(serial.fetch_add(1)) + kDerivedClipPartExt);
        made  = MakeFile(temp_, writer, keeper_);
    }
    if (made != Made::kDone) {
        Log::Warn("derived clip: couldn't create %ls (%d)", temp_.c_str(), LastFileError());
        error = "couldn't create a file beside the clip";
        temp_.clear();
        return false;
    }
    src_   = src;
    label_ = label;
    Log::Info("derived clip: writing %ls", temp_.c_str());
    return true;
}

DerivedClip::Result DerivedClip::Finish(std::wstring& path, std::string& error) {
    if (!Started()) {
        error = "no clip is being written";
        return Result::kFailed;
    }
    const NoWriters closed(temp_, keeper_);  // until the rename is done
    if (closed.state() == NoWriters::State::kSome) {
        error = "close the file before finishing it";
        return Result::kStillOpen;
    }
    if (closed.state() == NoWriters::State::kGone) {
        Log::Warn("derived clip: couldn't reopen %ls (%d)", temp_.c_str(), LastFileError());
        error = "the new clip's file is gone";
        Abandon();
        return Result::kFailed;
    }

    ClipInfo    info;
    std::string why;
    if (!ReadClipInfo(temp_, info, &why)) {
        Log::Info("derived clip: %ls isn't a clip (%s)", temp_.c_str(), why.c_str());
        error = "the file isn't a clip Ombra can read: " + why;
        Abandon();
        return Result::kNotAClip;
    }

    // A name taken between the pick and the rename picks again.
    for (int attempt = 0; attempt < 4; ++attempt) {
        const std::wstring dst = DerivedClipPath(src_, label_);
        if (dst.empty()) break;
        const Renamed renamed = RenameKept(keeper_, temp_, dst);
        if (renamed == Renamed::kDone) {
            CloseKeeper(std::exchange(keeper_, WakeEvent::kNoHandle));
            Log::Info("derived clip: %ls", dst.c_str());
            temp_.clear();
            path = dst;
            return Result::kDone;
        }
        if (renamed != Renamed::kTaken) {
            Log::Warn("derived clip: couldn't rename %ls to %ls (%d)", temp_.c_str(), dst.c_str(), LastFileError());
            break;
        }
    }
    error = "couldn't name the new clip";
    Abandon();
    return Result::kFailed;
}

void DerivedClip::Abandon() {
    if (!Started()) return;
    if (!DeleteKept(keeper_, temp_)) Log::Warn("derived clip: couldn't delete %ls (%d)", temp_.c_str(), LastFileError());
    CloseKeeper(std::exchange(keeper_, WakeEvent::kNoHandle));
    temp_.clear();
}

}  // namespace ombra
