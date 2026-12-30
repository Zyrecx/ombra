#pragma once

// A clip saved by `ombra export` (engine.cpp RunExport), a program of its own so the save goes on when the
// overlay closes. clip_export.cpp holds what is said between the two, clip_export_win.cpp and
// clip_export_linux.cpp how the program is started, stopped and listened to.

#include "ombra/clip_edits.h"
#include "ombra/clip_ranges.h"
#include "ombra/video_codec.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace ombra_ui {

struct ClipExportJob {
    std::wstring                      src, dst;
    std::vector<ombra::ClipRange>     parts;            // what it keeps, at least one
    bool                              to_end = false;   // the last part goes on to the clip's end, whatever it says
    std::vector<bool>                 tracks;           // empty: all
    std::vector<float>                gains;            // per track; empty: as recorded
    std::optional<ombra::ClipCrop>    crop;
    uint64_t                          max_bytes = 0;    // 0: at the clip's own rate
    std::optional<ombra::VideoCodec>  codec;            // instead of the clip's
    bool                              copy_video = false;
    bool                              replace = false;  // the original goes to the bin and the new file takes its name
};
// Without the program's own name, and without --cancel and --overlay, which StartClipExport adds.
std::vector<std::wstring> ExportArguments(const ClipExportJob& job);

struct ClipExportNews {
    enum class Kind { kNone, kProgress, kFinishing, kDone, kFailed };
    Kind        kind = Kind::kNone;
    uint32_t    done = 0, total = 0;     // kProgress
    double      start_s = 0, end_s = 0;  // kDone: what the file holds, in the source's time
    std::string text;                    // kDone: "saved", "replaced" or "kept"; kFailed: why
};
// One line the export wrote. kNone for any it has no news in.
ClipExportNews ReadExportLine(std::string_view line);

// The overlay's hold on a running export, for the UI thread. Letting go of it says the overlay has closed: the
// export goes on, and shows its result itself.
class ClipExportControl {
public:
    ~ClipExportControl();
    ClipExportControl(const ClipExportControl&) = delete;
    ClipExportControl& operator=(const ClipExportControl&) = delete;
    void Stop();

private:
    friend struct ClipExportStart StartClipExport(const std::wstring&, std::vector<std::wstring>);
    struct Impl;
    explicit ClipExportControl(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

// What the export says, for one worker thread.
class ClipExportOutput {
public:
    ~ClipExportOutput();  // on Linux waits for the program to end
    ClipExportOutput(const ClipExportOutput&) = delete;
    ClipExportOutput& operator=(const ClipExportOutput&) = delete;
    size_t      Read(char* to, size_t size);  // waits for more; 0 at the end
    std::string HowItEnded();                 // after the end: "exit code 3"

private:
    friend struct ClipExportStart StartClipExport(const std::wstring&, std::vector<std::wstring>);
    struct Impl;
    explicit ClipExportOutput(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

struct ClipExportStart {
    std::unique_ptr<ClipExportControl> control;  // both null when it didn't start
    std::shared_ptr<ClipExportOutput>  output;
    std::string                        error;
};
// `program` is the engine's, hidden and behind the rest of the system's work. It inherits nothing but its
// output and what --cancel and --overlay name: on Windows an event and this process, on Linux an eventfd,
// readable once it should stop, and a pipe that hangs up once the overlay has closed. What libraries write to
// stderr comes with its output on Windows, and goes where this program's goes on Linux.
ClipExportStart StartClipExport(const std::wstring& program, std::vector<std::wstring> args);

// Passes on all its news until it ends. The last is always kDone or kFailed, and only the last.
void FollowExport(ClipExportOutput& output, const std::function<void(const ClipExportNews&)>& news);

}  // namespace ombra_ui
