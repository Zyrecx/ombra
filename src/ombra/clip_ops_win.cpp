#include "ombra/clip_ops.h"
#include "ombra/clip_ops_platform.h"

#include "ombra/log.h"
#include "ombra/util.h"

#include <windows.h>

#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <wrl/client.h>
#include <wrl/implements.h>

#include <algorithm>
#include <thread>

namespace ombra {
namespace {

using Microsoft::WRL::ComPtr;

// Vetoes a delete the shell would do permanently rather than into the Recycle Bin (a file too
// big for the bin, a drive without one): with FOF_NOCONFIRMATION it would otherwise go silently.
// Delete and Replace both promise the Recycle Bin.
class RecycleOnlySink : public Microsoft::WRL::RuntimeClass<Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>,
                                                            IFileOperationProgressSink> {
public:
    bool recycled = false;
    STDMETHODIMP PreDeleteItem(DWORD flags, IShellItem*) override {
        return (flags & TSF_DELETE_RECYCLE_IF_POSSIBLE) ? S_OK : HRESULT_FROM_WIN32(ERROR_CANCELLED);
    }
    STDMETHODIMP PostDeleteItem(DWORD, IShellItem*, HRESULT hr, IShellItem* newly_created) override {
        recycled = SUCCEEDED(hr) && newly_created != nullptr;  // the item now in the Recycle Bin
        return S_OK;
    }
    STDMETHODIMP StartOperations() override { return S_OK; }
    STDMETHODIMP FinishOperations(HRESULT) override { return S_OK; }
    STDMETHODIMP PreRenameItem(DWORD, IShellItem*, LPCWSTR) override { return S_OK; }
    STDMETHODIMP PostRenameItem(DWORD, IShellItem*, LPCWSTR, HRESULT, IShellItem*) override { return S_OK; }
    STDMETHODIMP PreMoveItem(DWORD, IShellItem*, IShellItem*, LPCWSTR) override { return S_OK; }
    STDMETHODIMP PostMoveItem(DWORD, IShellItem*, IShellItem*, LPCWSTR, HRESULT, IShellItem*) override { return S_OK; }
    STDMETHODIMP PreCopyItem(DWORD, IShellItem*, IShellItem*, LPCWSTR) override { return S_OK; }
    STDMETHODIMP PostCopyItem(DWORD, IShellItem*, IShellItem*, LPCWSTR, HRESULT, IShellItem*) override { return S_OK; }
    STDMETHODIMP PreNewItem(DWORD, IShellItem*, LPCWSTR) override { return S_OK; }
    STDMETHODIMP PostNewItem(DWORD, IShellItem*, LPCWSTR, LPCWSTR, DWORD, HRESULT, IShellItem*) override { return S_OK; }
    STDMETHODIMP UpdateProgress(UINT, UINT) override { return S_OK; }
    STDMETHODIMP ResetTimer() override { return S_OK; }
    STDMETHODIMP PauseTimer() override { return S_OK; }
    STDMETHODIMP ResumeTimer() override { return S_OK; }
};

// IFileOperation is apartment-threaded: run it on a thread of its own in an STA.
bool RecycleOnSta(const std::wstring& path, HWND owner) {
    bool result = false;
    std::thread([&] {
        const HRESULT init = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
        {
            ComPtr<IFileOperation> op;
            ComPtr<IShellItem> item;
            if (SUCCEEDED(CoCreateInstance(CLSID_FileOperation, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&op))) &&
                SUCCEEDED(SHCreateItemFromParsingName(path.c_str(), nullptr, IID_PPV_ARGS(&item)))) {
                op->SetOwnerWindow(owner);
                op->SetOperationFlags(FOFX_RECYCLEONDELETE | FOF_NOCONFIRMATION | FOF_SILENT | FOF_NOERRORUI);
                auto sink = Microsoft::WRL::Make<RecycleOnlySink>();
                if (SUCCEEDED(op->DeleteItem(item.Get(), sink.Get()))) {
                    op->PerformOperations();  // a veto reports failure; `recycled` says what happened
                    if (!sink->recycled) Log::Warn("clips: %ls was not moved to the Recycle Bin", path.c_str());
                    result = sink->recycled;
                }
            }
        }
        if (SUCCEEDED(init)) CoUninitialize();
    }).join();
    return result && GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES;
}

}  // namespace

namespace clip_ops_detail {

bool MoveToBin(const std::wstring& path, void* owner) { return RecycleOnSta(path, static_cast<HWND>(owner)); }

std::optional<FileTimes> TimesOf(const std::wstring& path) {
    HANDLE h = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return std::nullopt;
    FILETIME   created{}, written{};
    const bool ok = GetFileTime(h, &created, nullptr, &written) != 0;
    CloseHandle(h);
    if (!ok) return std::nullopt;
    const auto ticks = [](const FILETIME& t) { return static_cast<int64_t>((uint64_t{t.dwHighDateTime} << 32) | t.dwLowDateTime); };
    return FileTimes{ticks(created), ticks(written)};
}

void SetTimes(const std::wstring& path, const FileTimes& times) {
    HANDLE h = CreateFileW(path.c_str(), FILE_WRITE_ATTRIBUTES, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    const auto filetime = [](int64_t t) { return FILETIME{static_cast<DWORD>(t), static_cast<DWORD>(static_cast<uint64_t>(t) >> 32)}; };
    const FILETIME created = filetime(times.created), written = filetime(times.written);
    SetFileTime(h, &created, nullptr, &written);
    CloseHandle(h);
}

bool NameTooLong(const std::wstring& name, const std::wstring& target, const std::wstring& clip) {
    // Players and other apps still choke on paths past MAX_PATH.
    return name.size() > 255 || (target.size() >= MAX_PATH && target.size() > clip.size());
}

std::wstring LockPath(const std::wstring& clip) {
    wchar_t full[MAX_PATH * 4];
    const DWORD n = GetFullPathNameW(clip.c_str(), static_cast<DWORD>(std::size(full)), full, nullptr);
    std::wstring path = (n > 0 && n < std::size(full)) ? std::wstring(full, n) : clip;
    std::replace(path.begin(), path.end(), L'/', L'\\');
    return LowerCase(path);
}

}  // namespace clip_ops_detail

ClipBusyLock::ClipBusyLock(const std::wstring& clip) {
    handle_ = CreateMutexW(nullptr, FALSE, clip_ops_detail::LockName(clip).c_str());
    alone_ = handle_ && GetLastError() != ERROR_ALREADY_EXISTS;
}

ClipBusyLock::~ClipBusyLock() {
    if (handle_) CloseHandle(handle_);
}

bool ClipBusy(const std::wstring& clip) {
    HANDLE h = OpenMutexW(SYNCHRONIZE, FALSE, clip_ops_detail::LockName(clip).c_str());
    if (!h) return false;
    CloseHandle(h);
    return true;
}

}  // namespace ombra
