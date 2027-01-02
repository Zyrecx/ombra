// HTTPS downloads and the short-lived `ombra.exe <verb>` children that make them.
//
// The network runs only in a child (the update check, the add-on catalog), so WinHTTP or libcurl,
// with the certificate stack behind it, never stays loaded in the resident engine (the AMF probe's
// pattern, amf_probe.h). The child prints key=value lines on stdout; the engine reads them.
#pragma once

#include "ombra/wake_event.h"

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace ombra {

// GETs `url` (https only, following GitHub's redirect to its download host) and hands each
// chunk to `sink`. `sink` returning false stops the transfer. More than `max_bytes` fails. false +
// *error on any failure; *status (when given) gets the HTTP status, 0 when none came back.
bool HttpGet(const std::wstring& url, const wchar_t* accept, uint64_t max_bytes,
             const std::function<bool(const char*, size_t)>& sink, std::string* error, uint32_t* status = nullptr);

// Runs `ombra.exe <args>` (this exe) hidden at below-normal priority and returns its stdout and
// stderr, capped at 256 KB. Gives up after `timeout_ms` or when `stop` is signalled (an
// event's Native(), or null (-1) for none), ending the child; then "" with *error set.
std::string RunOmbraChild(const std::vector<std::wstring>& args, WakeEvent::NativeHandle stop, uint32_t timeout_ms, std::string* error);

// Values go one per line in a child's output; a stray newline would forge a key.
std::string OneLine(std::string s);

}  // namespace ombra
