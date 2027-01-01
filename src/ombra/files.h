// Files by wide path, where the systems differ: files_win.cpp and files_linux.cpp each answer it.
#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>

namespace ombra {

// A path found by listing a folder. path::wstring() throws on Linux when a name isn't UTF-8; here such a name
// gets replacement characters, and no file answers to it.
std::wstring PathText(const std::filesystem::path& path);

struct FileFacts {
    uint64_t bytes      = 0;
    int64_t  written_ns = 0;  // when it was last written, in nanoseconds since 1970
    bool     folder     = false;
};
// Empty: nothing is there, or it can't be asked.
std::optional<FileFacts> LookAtFile(const std::wstring& path);

// The same file or folder by name: Windows ignores case, Linux doesn't.
bool SamePath(const std::wstring& a, const std::wstring& b);
// SamePath, or on Linux two spellings of one existing file, in a folder that ignores case. Asks the disk there.
bool NamesSameFile(const std::wstring& a, const std::wstring& b);

// `name` cut to what a file or folder name may hold with `spare` more ASCII characters after it: 255 UTF-16 units
// on Windows, 255 bytes on Linux, where a Japanese character takes three. Never half a character.
std::wstring FitFileName(std::wstring name, size_t spare);
// How much of that room `name` takes.
size_t FileNameLength(const std::wstring& name);

// The error of the last call here that failed, for the log: GetLastError on Windows, errno on Linux.
int LastFileError();

bool RemoveFile(const std::wstring& path);
// Renames `from` to `to` on the same volume, in place of a file already there. `to_disk`: returns once a power
// cut can't undo the rename.
bool RenameOver(const std::wstring& from, const std::wstring& to, bool to_disk = false);
// The same for a file or a folder, but never over something else. A change of case alone is a rename too.
enum class Renamed { kDone, kTaken, kInUse, kOther };
Renamed RenameNew(const std::wstring& from, const std::wstring& to, bool to_disk = false);

// A new folder in one that exists. kTaken: something has that name.
enum class FolderMade { kDone, kTaken, kOther };
FolderMade MakeNewFolder(const std::wstring& path);
// Never a file, nor a folder with something in it.
bool RemoveEmptyFolder(const std::wstring& path);
// The room on the disk `folder` is on. Empty: it can't be asked, or the file system doesn't count it.
std::optional<uint64_t> FreeBytesAt(const std::wstring& folder);

// An open file. What another program may do with it meanwhile is per mode, and holds between Ombra's own
// processes on Linux, where nothing binds the others.
class DiskFile {
public:
    enum class Mode {
        kRead,    // an existing file, unless someone is writing it
        kCreate,  // a new file, or an old one emptied; others may only read it
        kNew,     // the same, but never an old one
        kUpdate,  // an existing file, read and written; no one else may open it
    };
    enum class Problem { kNone, kMissing, kInUse, kTaken, kOther };  // kTaken: kNew found a file there

    DiskFile(const std::wstring& path, Mode mode);
    // One someone else opened and keeps: a HANDLE, or a file descriptor cast to a pointer (not 0:
    // null is none). Never closed here.
    explicit DiskFile(void* handle);
    ~DiskFile();
    DiskFile(const DiskFile&) = delete;
    DiskFile& operator=(const DiskFile&) = delete;

    bool     IsOpen() const;
    Problem  problem() const { return problem_; }  // why it didn't open
    void     Close();
    std::optional<uint64_t> Size() const;  // empty when it can't be asked, as on a share that dropped
    // All of [offset, offset + size). May move the place Write goes on from.
    bool ReadAt(uint64_t offset, void* to, size_t size) const;
    bool SeekTo(uint64_t offset);
    bool Write(const void* from, size_t size);  // all of it, at the place SeekTo or the last Write left
    bool CutTo(uint64_t size);                  // the file ends there, and Write goes on there
    bool Sync();                                // waits until its bytes and size are on the disk

private:
    void*   handle_;
    bool    borrowed_ = false;
    Problem problem_  = Problem::kNone;
};

// A lock between processes, by a name that starts with InstancePaths::instance_mutex. It ends with its holder,
// also when that one dies.
class NamedLock {
public:
    NamedLock(const std::wstring& name, int wait_ms);
    ~NamedLock();
    NamedLock(const NamedLock&) = delete;
    NamedLock& operator=(const NamedLock&) = delete;
    bool held() const { return held_; }

private:
    void* handle_;
    bool  held_ = false;
};

}  // namespace ombra
