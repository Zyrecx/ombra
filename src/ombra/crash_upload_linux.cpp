#include "ombra/crash_upload.h"

#include "ombra/log.h"

namespace ombra::crash_upload {

const char* ErrorKindName(ErrorKind kind) {
    switch (kind) {
        case ErrorKind::Save:    return "save";
        case ErrorKind::Encoder: return "encoder";
        case ErrorKind::Capture: return "capture";
        case ErrorKind::Audio:   return "audio";
        case ErrorKind::Update:  return "update";
        case ErrorKind::Exit:    return "exit";
    }
    return "unknown";
}

void ReportError(ErrorKind kind, const std::string& code, const std::string& vendor, const std::string& detail,
                 const std::optional<std::string>&, const ErrorContext& context) {
    std::string facts;
    for (const auto& [name, value] : context) facts += " " + name + "=" + value;
    Log::Info("error %s/%s vendor=%s: %s%s", ErrorKindName(kind), code.c_str(), vendor.c_str(), detail.c_str(), facts.c_str());
}

// Nothing is sent from Linux so far.
void UploadSoon() {}

}  // namespace ombra::crash_upload
