#include "ombra/http.h"

#include "ombra/util.h"
#include "ombra/version.h"

#include <winhttp.h>

#include <thread>
#include <vector>

namespace ombra {

namespace {

struct WinHttpHandle {
    HINTERNET h = nullptr;
    WinHttpHandle() = default;
    explicit WinHttpHandle(HINTERNET x) : h(x) {}
    ~WinHttpHandle() {
        if (h) WinHttpCloseHandle(h);
    }
    WinHttpHandle(const WinHttpHandle&)            = delete;
    WinHttpHandle& operator=(const WinHttpHandle&) = delete;
};

// WinHTTP's codes for "this PC isn't online", which is most failed checks.
std::string DescribeWinHttpError(DWORD code) {
    switch (code) {
        case ERROR_WINHTTP_NAME_NOT_RESOLVED:
        case ERROR_WINHTTP_CANNOT_CONNECT:
        case ERROR_WINHTTP_CONNECTION_ERROR: return "no connection (" + std::to_string(code) + ")";
        case ERROR_WINHTTP_TIMEOUT:          return "timed out";
        case ERROR_WINHTTP_SECURE_FAILURE:   return "the secure connection failed (" + std::to_string(code) + ")";
        default:                             return "error " + std::to_string(code);
    }
}

}  // namespace

bool HttpGet(const std::wstring& url, const wchar_t* accept, uint64_t max_bytes,
             const std::function<bool(const char*, size_t)>& sink, std::string* error, DWORD* status_out) {
    if (status_out) *status_out = 0;
    URL_COMPONENTS parts{};
    parts.dwStructSize      = sizeof(parts);
    wchar_t host[256]       = {};
    wchar_t path[2048]      = {};
    parts.lpszHostName      = host;
    parts.dwHostNameLength  = ARRAYSIZE(host);
    parts.lpszUrlPath       = path;
    parts.dwUrlPathLength   = ARRAYSIZE(path);
    wchar_t extra[2048]     = {};
    parts.lpszExtraInfo     = extra;
    parts.dwExtraInfoLength = ARRAYSIZE(extra);
    if (!WinHttpCrackUrl(url.c_str(), 0, 0, &parts) || parts.nScheme != INTERNET_SCHEME_HTTPS) {
        *error = "not an https URL";
        return false;
    }
    // The User-Agent GitHub requires: the product and version only.
    const std::wstring agent = L"Ombra/" + WideFromUtf8(AppVersion());
    WinHttpHandle session(WinHttpOpen(agent.c_str(), WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                      WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0));
    if (!session.h) {
        *error = "WinHttpOpen failed (" + std::to_string(GetLastError()) + ")";
        return false;
    }
    WinHttpSetTimeouts(session.h, 15000, 15000, 30000, 60000);
    WinHttpHandle connect(WinHttpConnect(session.h, host, parts.nPort, 0));
    const std::wstring object = std::wstring(path) + extra;
    WinHttpHandle request(connect.h ? WinHttpOpenRequest(connect.h, L"GET", object.c_str(), nullptr,
                                                         WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                                         WINHTTP_FLAG_SECURE)
                                    : nullptr);
    if (!request.h) {
        *error = "couldn't open the request (" + std::to_string(GetLastError()) + ")";
        return false;
    }
    const std::wstring headers = std::wstring(L"Accept: ") + accept;
    if (!WinHttpSendRequest(request.h, headers.c_str(), static_cast<DWORD>(-1), WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
        !WinHttpReceiveResponse(request.h, nullptr)) {
        *error = DescribeWinHttpError(GetLastError());
        return false;
    }
    DWORD status = 0, size = sizeof(status);
    WinHttpQueryHeaders(request.h, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                        WINHTTP_HEADER_NAME_BY_INDEX, &status, &size, WINHTTP_NO_HEADER_INDEX);
    if (status_out) *status_out = status;
    if (status != 200) {
        *error = "HTTP " + std::to_string(status);
        return false;
    }
    std::vector<char> buf(1 << 16);
    uint64_t          total = 0;
    for (;;) {
        DWORD got = 0;
        if (!WinHttpReadData(request.h, buf.data(), static_cast<DWORD>(buf.size()), &got)) {
            *error = "read failed: " + DescribeWinHttpError(GetLastError());
            return false;
        }
        if (got == 0) return true;
        total += got;
        if (total > max_bytes) {
            *error = "response larger than expected";
            return false;
        }
        if (!sink(buf.data(), got)) {
            *error = "write failed";
            return false;
        }
    }
}

std::string RunOmbraChild(const std::wstring& args, HANDLE stop, DWORD timeout_ms, std::string* error) {
    wchar_t exe[MAX_PATH]{};
    if (!GetModuleFileNameW(nullptr, exe, MAX_PATH)) {
        *error = "GetModuleFileNameW failed";
        return {};
    }
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE              read_end = nullptr, write_end = nullptr;
    if (!CreatePipe(&read_end, &write_end, &sa, 1 << 16)) {
        *error = "CreatePipe failed";
        return {};
    }
    SetHandleInformation(read_end, HANDLE_FLAG_INHERIT, 0);
    SIZE_T attr_size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attr_size);
    std::vector<uint8_t> attr_buf(attr_size);
    auto* attrs = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attr_buf.data());
    InitializeProcThreadAttributeList(attrs, 1, 0, &attr_size);
    UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, &write_end, sizeof(write_end),
                              nullptr, nullptr);
    STARTUPINFOEXW si{};
    si.StartupInfo.cb         = sizeof(si);
    si.StartupInfo.dwFlags    = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdOutput = write_end;
    si.StartupInfo.hStdError  = write_end;
    si.lpAttributeList        = attrs;
    std::wstring        cmd   = L"\"" + std::wstring(exe) + L"\" " + args;
    PROCESS_INFORMATION pi{};
    const BOOL created = CreateProcessW(exe, cmd.data(), nullptr, nullptr, TRUE,
                                        CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT | BELOW_NORMAL_PRIORITY_CLASS,
                                        nullptr, nullptr, &si.StartupInfo, &pi);
    DeleteProcThreadAttributeList(attrs);
    CloseHandle(write_end);
    if (!created) {
        CloseHandle(read_end);
        *error = "couldn't start ombra.exe " + NarrowUtf8(args.substr(0, args.find(L' ')));
        return {};
    }
    // Read while the child runs: its output can pass the pipe's buffer, and a child blocked on a
    // full pipe would never exit. The read ends when the child's end closes (it exited or was
    // terminated); the output is capped, past which the rest is drained and dropped.
    std::string output;
    std::thread reader([&] {
        for (;;) {
            char  buf[4096];
            DWORD got = 0;
            if (!ReadFile(read_end, buf, sizeof(buf), &got, nullptr) || got == 0) break;
            if (output.size() < (256u << 10)) output.append(buf, got);
        }
    });
    HANDLE      waits[2] = {pi.hProcess, stop};
    const DWORD w        = WaitForMultipleObjects(stop ? 2 : 1, waits, FALSE, timeout_ms);
    if (w != WAIT_OBJECT_0) {
        TerminateProcess(pi.hProcess, 1);
        WaitForSingleObject(pi.hProcess, 5000);
        *error = w == WAIT_OBJECT_0 + 1 ? "stopped" : "timed out";
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    reader.join();
    CloseHandle(read_end);
    return error->empty() ? output : std::string();
}

std::string OneLine(std::string s) {
    for (char& c : s)
        if (c == '\r' || c == '\n') c = ' ';
    return s;
}

}  // namespace ombra
