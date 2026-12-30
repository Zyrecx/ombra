// What clip_ops.cpp asks of the system, beside ClipBusyLock and ClipBusy, which clip_ops_win.cpp and
// clip_ops_linux.cpp define whole.
#pragma once

#include <cstdint>
#include <optional>
#include <string>

namespace ombra::clip_ops_detail {

// To the Recycle Bin or the trash, never deleting: false leaves the file where it is.
bool MoveToBin(const std::wstring& path, void* owner);

struct FileTimes {  // in the system's own units
    int64_t created = 0;  // 0 on Linux, where it can't be set
    int64_t written = 0;
};
std::optional<FileTimes> TimesOf(const std::wstring& path);
void                     SetTimes(const std::wstring& path, const FileTimes& times);

// `name` is `target`'s last part; `clip` is what the file is called now.
bool NameTooLong(const std::wstring& name, const std::wstring& target, const std::wstring& clip);

// One spelling per file, for the busy lock.
std::wstring LockPath(const std::wstring& clip);
std::wstring LockName(const std::wstring& clip);  // clip_ops.cpp

}  // namespace ombra::clip_ops_detail
