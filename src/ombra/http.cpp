#include "ombra/http.h"

#include "ombra/child_process.h"
#include "ombra/util.h"
#include "ombra/version.h"

#include <windows.h>
#include <winhttp.h>

#include <utility>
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
             const std::function<bool(const char*, size_t)>& sink, std::string* error, uint32_t* status_out) {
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

std::string RunOmbraChild(const std::wstring& args, WakeEvent::NativeHandle stop, uint32_t timeout_ms, std::string* error) {
    ChildRun run = RunThisExe(args, stop, timeout_ms, /*below_normal=*/true);
    if (run.stopped) *error = "stopped";
    else if (run.timed_out) *error = "timed out";
    else if (!run.error.empty()) *error = run.error;
    return error->empty() ? std::move(run.output) : std::string();
}

std::string OneLine(std::string s) {
    for (char& c : s)
        if (c == '\r' || c == '\n') c = ' ';
    return s;
}

}  // namespace ombra
