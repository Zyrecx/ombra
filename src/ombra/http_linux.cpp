#include "ombra/http.h"

#include "ombra/util.h"
#include "ombra/version.h"

#include <memory>
#include <type_traits>

#include <curl/curl.h>
#include <dlfcn.h>
#include <strings.h>

namespace ombra {

namespace {

// Opened at the first download and not linked: only the child that downloads carries it.
struct Curl {
    decltype(&::curl_global_init)       global_init  = nullptr;
    decltype(&::curl_easy_init)         create       = nullptr;
    decltype(&::curl_easy_cleanup)      cleanup      = nullptr;
    decltype(&::curl_easy_setopt)       set          = nullptr;
    decltype(&::curl_easy_perform)      perform      = nullptr;
    decltype(&::curl_easy_getinfo)      info         = nullptr;
    decltype(&::curl_slist_append)      list_append  = nullptr;
    decltype(&::curl_slist_free_all)    list_free    = nullptr;
    bool                                ready        = false;

    Curl() {
        void* library = dlopen("libcurl.so.4", RTLD_NOW | RTLD_LOCAL);
        if (!library) return;
        const auto find = [&](auto& function, const char* name) {
            function = reinterpret_cast<std::remove_reference_t<decltype(function)>>(dlsym(library, name));
            return function != nullptr;
        };
        ready = find(global_init, "curl_global_init") && find(create, "curl_easy_init") &&
                find(cleanup, "curl_easy_cleanup") && find(set, "curl_easy_setopt") &&
                find(perform, "curl_easy_perform") && find(info, "curl_easy_getinfo") &&
                find(list_append, "curl_slist_append") && find(list_free, "curl_slist_free_all") &&
                global_init(CURL_GLOBAL_DEFAULT) == CURLE_OK;
    }
};

const Curl& Library() {
    static const Curl curl;
    return curl;
}

std::string DescribeCurlError(CURLcode code) {
    const std::string number = std::to_string(static_cast<int>(code));
    switch (code) {
        case CURLE_COULDNT_RESOLVE_PROXY:
        case CURLE_COULDNT_RESOLVE_HOST:
        case CURLE_COULDNT_CONNECT:
        case CURLE_SEND_ERROR:
        case CURLE_RECV_ERROR:           return "no connection (" + number + ")";
        case CURLE_OPERATION_TIMEDOUT:   return "timed out";
        case CURLE_SSL_CONNECT_ERROR:
        case CURLE_PEER_FAILED_VERIFICATION:
        case CURLE_SSL_CACERT_BADFILE:   return "the secure connection failed (" + number + ")";
        default:                         return "error " + number;
    }
}

struct Transfer {
    const Curl&                                     curl;
    CURL*                                           handle;
    uint64_t                                        max_bytes;
    const std::function<bool(const char*, size_t)>& sink;
    uint64_t                                        total   = 0;
    const char*                                     refused = nullptr;  // why Receive ended it
};

long StatusOf(const Curl& curl, CURL* handle) {
    long status = 0;
    curl.info(handle, CURLINFO_RESPONSE_CODE, &status);
    return status;
}

// Anything but `size` ends the transfer.
size_t Receive(char* data, size_t, size_t size, void* user) {
    auto& t = *static_cast<Transfer*>(user);
    if (StatusOf(t.curl, t.handle) != 200) return size + 1;  // an error's page, never the sink's
    t.total += size;
    if (t.total > t.max_bytes) t.refused = "response larger than expected";
    else if (!t.sink(data, size)) t.refused = "write failed";
    return t.refused ? size + 1 : size;
}

}  // namespace

bool HttpGet(const std::wstring& url, const wchar_t* accept, uint64_t max_bytes,
             const std::function<bool(const char*, size_t)>& sink, std::string* error, uint32_t* status_out) {
    if (status_out) *status_out = 0;
    const std::string address = NarrowUtf8(url);
    if (strncasecmp(address.c_str(), "https://", 8) != 0) {
        *error = "not an https URL";
        return false;
    }
    const Curl& curl = Library();
    if (!curl.ready) {
        *error = "libcurl.so.4 can't be used";
        return false;
    }
    const std::unique_ptr<CURL, decltype(curl.cleanup)> handle(curl.create(), curl.cleanup);
    const std::unique_ptr<curl_slist, decltype(curl.list_free)> headers(
        curl.list_append(nullptr, ("Accept: " + NarrowUtf8(accept)).c_str()), curl.list_free);
    if (!handle || !headers) {
        *error = "couldn't open the request";
        return false;
    }
    CURL* const       h = handle.get();
    // The User-Agent GitHub requires: the product and version only.
    const std::string agent = "Ombra/" + std::string(AppVersion());
    Transfer          transfer{curl, h, max_bytes, sink};
    bool              set = true;
    const auto        option = [&](CURLoption name, auto value) { set = curl.set(h, name, value) == CURLE_OK && set; };
    option(CURLOPT_URL, address.c_str());
    option(CURLOPT_PROTOCOLS_STR, "https");
    option(CURLOPT_REDIR_PROTOCOLS_STR, "https");
    option(CURLOPT_FOLLOWLOCATION, 1L);
    option(CURLOPT_MAXREDIRS, 10L);
    option(CURLOPT_USERAGENT, agent.c_str());
    option(CURLOPT_HTTPHEADER, headers.get());
    option(CURLOPT_CONNECTTIMEOUT_MS, 30000L);
    option(CURLOPT_LOW_SPEED_LIMIT, 1L);  // no byte for a minute: a limit on a stall, not on a slow download
    option(CURLOPT_LOW_SPEED_TIME, 60L);
    option(CURLOPT_WRITEFUNCTION, &Receive);
    option(CURLOPT_WRITEDATA, static_cast<void*>(&transfer));
    if (!set) {
        *error = "couldn't set up the request";
        return false;
    }
    const CURLcode result = curl.perform(h);
    long           status = StatusOf(curl, h);
    // curl keeps the redirect's own status when the server it names doesn't answer.
    if (result != CURLE_OK && status >= 300 && status < 400 && result != CURLE_WRITE_ERROR) status = 0;
    if (transfer.refused) {
        *error = transfer.refused;
    } else if (result != CURLE_OK && (status == 0 || status == 200 || result != CURLE_WRITE_ERROR)) {
        *error = (status == 200 ? "read failed: " : "") + DescribeCurlError(result);
    } else if (status != 200) {
        *error = "HTTP " + std::to_string(status);
    } else {
        if (status_out) *status_out = 200;
        return true;
    }
    if (status_out) *status_out = static_cast<uint32_t>(status);
    return false;
}

}  // namespace ombra
