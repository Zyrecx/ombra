// Where a clip, recording or screenshot goes when the output folder and FallbackClipsDir (paths.h)
// both refuse it: the product's folder at the root of a drive. Apart from paths.cpp, which the CLI
// links without the log.
#pragma once

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace ombra {

struct FolderCheck;  // util.h

// Why the output folder refused a file, as a toast can say it. kBlocked: Windows said no (access
// denied, Controlled folder access) or gave an error none of the others explains.
enum class FolderRefusal : uint8_t { kBlocked, kFull, kMissing, kReadOnly };
FolderRefusal RefusalOf(const FolderCheck& check);
// "blocked", "full", "missing", "read_only": the names the notice log and the pipe use.
const char*   RefusalName(FolderRefusal r);
FolderRefusal RefusalFromName(const std::string& s);  // an unknown name is "blocked"

// Windows only (last_resort_win.cpp), down to VideosPlace.
// Where a folder that couldn't be created sits against the Videos folder, for a report that
// carries no paths: "videos" (Videos itself), "in_videos" (below it), "above_videos" (one of its
// parents), "elsewhere"; "" when `failed_dir` is empty.
const char* FailedDirPlace(const std::wstring& failed_dir, const std::wstring& videos);
// Where the Videos folder is: "onedrive" (under one of `onedrive_roots`), "profile" (under
// `profile`), "elsewhere"; "unknown" when `videos` is empty.
const char* VideosPlace(const std::wstring& videos, const std::wstring& profile,
                        const std::vector<std::wstring>& onedrive_roots);
// Defender's Controlled folder access mode, policy first: "off", "block", "audit", "disk_block",
// "disk_audit", "value_N" for another value, "absent" with no Defender key, "unknown" when the
// registry can't be read. Always "absent" on Linux.
std::string ControlledFolderAccessMode();
// Why a folder refused, past its error code, as path-free key/value pairs for an error report:
// where the refusing folder sits, whether Videos is there, where it lives, Controlled folder
// access and whether the volume is read-only (on Linux only that). Empty unless `check` refused for "no_folder" or
// "not_writable".
std::vector<std::pair<std::string, std::string>> FolderRefusalContext(const FolderCheck& check);

// The folder a file went to, empty when no last resort was needed, and why the output folder
// didn't take it.
struct LastResort {
    std::wstring  folder;
    FolderRefusal reason = FolderRefusal::kBlocked;
};

// The product's folder at the root of each fixed drive with `bytes` free, most room first (inside
// OMBRA_HOME for an isolated instance). On Linux only drives this user can write to.
std::vector<std::wstring> LastResortClipsDirs(uint64_t bytes);

// The last-resort folders that have taken a clip, kept in data_dir so the Clips screen lists them
// without looking through the drives.
void RememberLastResortDir(const std::wstring& dir);
std::vector<std::wstring> UsedLastResortDirs();

}  // namespace ombra
