// HttpGet without a network: what it refuses, and a server that isn't there.
#include <doctest/doctest.h>

#include "ombra/http.h"

#include <string>

namespace ombra::test {

TEST_CASE("http: only https is asked for, and a server that isn't there is no connection") {
    size_t     received = 0;
    const auto sink     = [&](const char*, size_t size) { received += size; return true; };
    for (const wchar_t* url : {L"http://127.0.0.1:1/", L"file:///etc/passwd", L"ftp://127.0.0.1:1/", L""}) {
        std::string error;
        uint32_t    status = 99;
        CHECK_FALSE(HttpGet(url, L"*/*", 1000, sink, &error, &status));
        CHECK(error == "not an https URL");
        CHECK(status == 0);
    }
    std::string error;
    uint32_t    status = 99;
    CHECK_FALSE(HttpGet(L"https://127.0.0.1:1/", L"*/*", 1000, sink, &error, &status));
    CHECK(error.starts_with("no connection ("));
    CHECK(status == 0);
    CHECK(received == 0);
}

}  // namespace ombra::test
