// The ring's storage on Windows: committed pages and a memory-mapped file.
#include "ombra/ring.h"

#include "ombra/util.h"

#include <windows.h>

#include <algorithm>
#include <cstring>

namespace ombra {

uint8_t* RamArena::Reserve(size_t bytes) {
    return static_cast<uint8_t*>(VirtualAlloc(nullptr, bytes, MEM_RESERVE, PAGE_NOACCESS));
}

bool RamArena::CommitPages(uint8_t* at, size_t bytes) {
    return VirtualAlloc(at, bytes, MEM_COMMIT, PAGE_READWRITE) != nullptr;
}

void RamArena::DecommitPages(uint8_t* at, size_t bytes) { VirtualFree(at, bytes, MEM_DECOMMIT); }

void RamArena::Unreserve(uint8_t* base, size_t /*bytes*/) { VirtualFree(base, 0, MEM_RELEASE); }

namespace {

// Its own function: __try can't share one with objects that need unwinding. Only a failed page-in
// is caught, so a real access violation still crashes where it can be seen.
bool CopyMapped(void* to, const void* from, size_t size) {
    __try {
        std::memcpy(to, from, size);
        return true;
    } __except (GetExceptionCode() == EXCEPTION_IN_PAGE_ERROR ? EXCEPTION_EXECUTE_HANDLER
                                                              : EXCEPTION_CONTINUE_SEARCH) {
        return false;
    }
}

// No FILE_FLAG_NO_BUFFERING and no explicit flush on Write: neither buys anything for a scratch
// buffer nobody reads outside this process, and a flush per Append would blow the pacer thread's
// 16.67ms per-tick budget for no benefit.
class FileArena final : public IRingArena {
public:
    FileArena() = default;
    FileArena(const FileArena&) = delete;
    FileArena& operator=(const FileArena&) = delete;
    ~FileArena() override {
        if (view_) UnmapViewOfFile(view_);
        if (mapping_) CloseHandle(mapping_);
        if (file_ != INVALID_HANDLE_VALUE) CloseHandle(file_);
    }

    // Null, or the call that failed.
    const char* Open(const std::wstring& file_path, size_t physical_bytes) {
        size_ = physical_bytes;
        file_ = CreateFileW(file_path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ,
                            nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file_ == INVALID_HANDLE_VALUE) return "CreateFileW";
        LARGE_INTEGER size_li;
        size_li.QuadPart = static_cast<LONGLONG>(physical_bytes);
        mapping_ = CreateFileMappingW(file_, nullptr, PAGE_READWRITE, static_cast<DWORD>(size_li.HighPart),
                                      size_li.LowPart, nullptr);
        if (!mapping_) return "CreateFileMappingW";
        view_ = static_cast<uint8_t*>(MapViewOfFile(mapping_, FILE_MAP_WRITE, 0, 0, 0));
        return view_ ? nullptr : "MapViewOfFile";
    }

    // A mapped view whose drive was removed raises EXCEPTION_IN_PAGE_ERROR on the next page it
    // touches; these catch it and return false instead of taking the engine down.
    bool Write(size_t offset, const uint8_t* data, size_t size) override {
        const size_t first_chunk = (std::min)(size, size_ - offset);
        if (!CopyMapped(view_ + offset, data, first_chunk)) return false;
        return first_chunk == size || CopyMapped(view_, data + first_chunk, size - first_chunk);
    }
    bool ReadInto(size_t offset, size_t length, std::vector<uint8_t>& out) const override {
        out.resize(length);
        const size_t first_chunk = (std::min)(length, size_ - offset);
        if (!CopyMapped(out.data(), view_ + offset, first_chunk)) return false;
        return first_chunk == length || CopyMapped(out.data() + first_chunk, view_, length - first_chunk);
    }
    size_t Size() const override { return size_; }

private:
    HANDLE   file_    = INVALID_HANDLE_VALUE;
    HANDLE   mapping_ = nullptr;
    uint8_t* view_    = nullptr;
    size_t   size_    = 0;
};

}  // namespace

std::unique_ptr<IRingArena> CreateFileArena(const std::wstring& file_path, size_t physical_bytes,
                                            std::string* error) {
    auto fail = [&](const char* what) {
        if (error) *error = std::string(what) + " failed, error " + std::to_string(GetLastError());
        return nullptr;
    };
    if (!EnsureParentDir(file_path)) return fail("creating the folder");
    auto arena = std::make_unique<FileArena>();
    if (const char* failed = arena->Open(file_path, physical_bytes)) return fail(failed);
    return arena;
}

}  // namespace ombra
