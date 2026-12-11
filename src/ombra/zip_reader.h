// A .zip reader for add-on packages: stored and deflated entries (zlib's puff inflates), no ZIP64,
// no encryption. Hostile input is the case it is built for: every name is checked against the
// rules below before a byte is written, sizes and CRCs must match what the archive declares, and
// the whole archive is held to limits, so a package can't write outside its folder, plant a link
// or fill the disk.
#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>

namespace ombra {

struct ZipLimits {
    uint32_t max_entries = 10000;
    uint64_t max_total   = 256ull << 20;  // bytes unpacked, all entries together
};

struct ZipEntry {
    std::string name;  // forward slashes, no trailing slash
    bool        dir  = false;
    uint64_t    size = 0;
};

// Whether `name` (an entry name, '/'-separated, a directory's without its trailing '/') is safe to
// create under a folder on Windows: UTF-8, each part non-empty, not "." or "..", no character
// Windows refuses or reads specially (< > : " | ? * \ and controls), no trailing dot or space, no
// device name (CON, NUL, COM1...). At most 200 bytes.
bool ZipNameIsSafe(std::string_view name);

// Checks the whole archive, then hands each entry in archive order to `sink` with its data (empty
// for a directory). Refused with *error (one sentence) when it isn't a zip this reader takes: an
// unsafe or repeated name (case-insensitively, as Windows compares them), a link, encryption, a
// method other than stored or deflate, sizes or a CRC that don't match, data outside the archive,
// or more than `limits` allows. `sink` returning false stops with *error unchanged.
bool ReadZip(std::string_view zip, const ZipLimits& limits,
             const std::function<bool(const ZipEntry&, std::string_view data)>& sink, std::string* error);

// ReadZip into `dest`, an existing empty folder: directories made, files created new (never one
// that exists). A failure leaves what was written; the caller removes `dest`.
bool UnpackZip(std::string_view zip, const std::wstring& dest, const ZipLimits& limits, std::string* error);

}  // namespace ombra
