// A clip made from another by something other than a save: an add-on's output now, the frame pass
// in `ombra.exe export` later (spec-addons "Scopes", "Build order"). It is written to a hidden
// temporary file beside its source and becomes a clip only once it is finished, read back as a clip
// (ReadClipInfo) and renamed to "<source> (<label>).mp4" beside it; until then the Clips screen
// never lists it (not an .mp4), and anything that ends early deletes it.
//
// Ombra holds the temporary file open from start to end, so it is deleted even if the writer still
// holds it when the run ends (on Windows at its last close). The writer gets its own handle (or opens
// the path, unconfined) and must close it before Finish: Finish refuses a file someone still writes,
// so nothing changes it between the check and the rename. On Linux, where the file system has no leases
// (network ones) or gives the file another owner (some NTFS and exFAT mounts), it only sees a writer that uses the handle it was given.
#pragma once

#include "ombra/wake_event.h"

#include <string>

namespace ombra {

// The temporary file's extension. Begin removes leftovers of an earlier run in its folder that
// nobody holds open (an engine that died mid-run).
inline constexpr wchar_t kDerivedClipPartExt[] = L".ombra-part";

// `clip`'s full final path (symbolic links and junctions resolved) when it is a file inside the
// folder `root` (resolved the same way), else empty. What a clip action may be started on.
std::wstring ClipInsideRoot(const std::wstring& clip, const std::wstring& root);

// "<dir>\<stem> (<label>).mp4", "<stem> (<label> 2).mp4"...: the first name not taken, or empty. A stem too long
// for a file name with that is cut.
std::wstring DerivedClipPath(const std::wstring& src, const std::wstring& label);

class DerivedClip {
public:
    DerivedClip() = default;
    ~DerivedClip() { Abandon(); }
    DerivedClip(const DerivedClip&)            = delete;
    DerivedClip& operator=(const DerivedClip&) = delete;

    // Creates the temporary file beside `src` for a clip labelled `label` (already a file-name
    // component: ClipTitleForName). `writer` receives a handle that reads and writes data, and on
    // Windows nothing more (no delete, rename, attributes or permissions); the caller owns it (it may
    // be duplicated into another process, then closed). False with `error` set (one sentence), and no `writer`.
    bool Begin(const std::wstring& src, const std::wstring& label, WakeEvent::NativeHandle& writer, std::string& error);
    bool Started() const { return keeper_ != WakeEvent::kNoHandle; }
    const std::wstring& TempPath() const { return temp_; }

    // Makes the written file a clip beside its source: refused (and kept, so the writer may close
    // its handle and ask again) while anyone still has it open for writing; deleted when it isn't a
    // clip Ombra can read. True with `path` set to the new clip.
    enum class Result { kDone, kStillOpen, kNotAClip, kFailed };
    Result Finish(std::wstring& path, std::string& error);

    // Deletes the temporary file (once its last handle closes). Nothing once finished.
    void Abandon();

private:
    std::wstring            src_;
    std::wstring            label_;
    std::wstring            temp_;
    WakeEvent::NativeHandle keeper_ = WakeEvent::kNoHandle;  // Ombra's own: never writes the data
};

}  // namespace ombra
