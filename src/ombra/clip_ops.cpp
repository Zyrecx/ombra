#include "ombra/clip_ops.h"

#include "ombra/i18n.h"
#include "ombra/log.h"
#include "ombra/paths.h"

#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <wrl/client.h>
#include <wrl/implements.h>

#include <algorithm>
#include <cwctype>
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

std::wstring LockName(const std::wstring& clip) {
    wchar_t full[MAX_PATH * 4];
    const DWORD n = GetFullPathNameW(clip.c_str(), static_cast<DWORD>(std::size(full)), full, nullptr);
    std::wstring path = (n > 0 && n < std::size(full)) ? std::wstring(full, n) : clip;
    uint64_t h = 1469598103934665603ull;  // FNV-1a over the case-folded path
    for (wchar_t c : path) {
        h ^= static_cast<uint64_t>(std::towlower(c == L'/' ? L'\\' : c));
        h *= 1099511628211ull;
    }
    wchar_t hex[17];
    swprintf_s(hex, L"%016llx", static_cast<unsigned long long>(h));
    return Instance().instance_mutex + L"-clip-" + hex;
}

}  // namespace

bool RecycleClip(const std::wstring& path, HWND owner) {
    if (Instance().isolated) return DeleteFileW(path.c_str()) != 0;
    return RecycleOnSta(path, owner);
}

bool ReplaceWithEdited(const std::wstring& src, const std::wstring& edited) {
    FILETIME created{}, accessed{}, written{};
    HANDLE h = CreateFileW(src.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, 0, nullptr);
    const bool have_times = h != INVALID_HANDLE_VALUE && GetFileTime(h, &created, &accessed, &written);
    if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    if (!RecycleClip(src)) return false;
    if (have_times) {
        HANDLE w = CreateFileW(edited.c_str(), FILE_WRITE_ATTRIBUTES, 0, nullptr, OPEN_EXISTING, 0, nullptr);
        if (w != INVALID_HANDLE_VALUE) {
            SetFileTime(w, &created, nullptr, &written);
            CloseHandle(w);
        }
    }
    if (MoveFileExW(edited.c_str(), src.c_str(), MOVEFILE_WRITE_THROUGH)) return true;
    // The original is in the Recycle Bin and the edit kept its own name: still both recoverable.
    Log::Warn("clips: replace: rename failed (%lu)", GetLastError());
    return false;
}

std::wstring ClipRenameTarget(const std::wstring& clip, const std::wstring& name, std::wstring* why) {
    auto fail = [&](const wchar_t* reason) {
        if (why) *why = reason;
        return std::wstring();
    };
    const size_t slash = clip.find_last_of(L"\\/");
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
        _wcsicmp(stem.c_str() + stem.size() - ext.size(), ext.c_str()) == 0)
        stem = trim(stem.substr(0, stem.size() - ext.size()));
    if (stem.empty()) return fail(N_(L"Type a name"));
    for (wchar_t c : stem)
        if (c < 0x20 || wcschr(L"<>:\"/\\|?*", c)) return fail(N_(L"A name can't contain \\ / : * ? \" < > |"));
    // The device names, with any extension after them.
    std::wstring device = stem.substr(0, stem.find(L'.'));
    device.erase(device.find_last_not_of(L' ') + 1);
    for (auto& c : device) c = static_cast<wchar_t>(std::towupper(c));
    static const wchar_t* const kDevices[] = {L"CON", L"PRN", L"AUX", L"NUL", L"CONIN$", L"CONOUT$"};
    bool reserved = std::any_of(std::begin(kDevices), std::end(kDevices), [&](const wchar_t* d) { return device == d; });
    if (device.size() == 4 && (device.starts_with(L"COM") || device.starts_with(L"LPT")) &&
        (std::iswdigit(device[3]) || wcschr(L"¹²³", device[3])))
        reserved = true;
    if (reserved) return fail(N_(L"Windows keeps that name for itself"));
    // Players and other apps still choke on paths past MAX_PATH.
    const std::wstring target = folder + stem + ext;
    if (stem.size() + ext.size() > 255 || (target.size() >= MAX_PATH && target.size() > clip.size()))
        return fail(N_(L"That name is too long"));
    if (_wcsicmp(target.c_str(), clip.c_str()) != 0 && GetFileAttributesW(target.c_str()) != INVALID_FILE_ATTRIBUTES)
        return fail(N_(L"Another file has that name"));
    return target;
}

bool RenameClip(const std::wstring& clip, const std::wstring& target, std::wstring* why) {
    if (target == clip) return true;
    if (MoveFileExW(clip.c_str(), target.c_str(), 0)) return true;  // no REPLACE_EXISTING: never over a file
    const DWORD err = GetLastError();
    Log::Warn("clips: rename %ls failed (%lu)", clip.c_str(), err);
    if (why) {
        *why = err == ERROR_ALREADY_EXISTS || err == ERROR_FILE_EXISTS ? N_(L"Another file has that name")
             : err == ERROR_SHARING_VIOLATION || err == ERROR_ACCESS_DENIED ? N_(L"The clip is in use")
                                                                            : N_(L"Couldn't rename the clip");
    }
    return false;
}

ClipBusyLock::ClipBusyLock(const std::wstring& clip) {
    mutex_ = CreateMutexW(nullptr, FALSE, LockName(clip).c_str());
    alone_ = mutex_ && GetLastError() != ERROR_ALREADY_EXISTS;
}

ClipBusyLock::~ClipBusyLock() {
    if (mutex_) CloseHandle(mutex_);
}

bool ClipBusy(const std::wstring& clip) {
    HANDLE h = OpenMutexW(SYNCHRONIZE, FALSE, LockName(clip).c_str());
    if (!h) return false;
    CloseHandle(h);
    return true;
}

}  // namespace ombra
