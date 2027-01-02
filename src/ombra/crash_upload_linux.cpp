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

// Nothing is sent from Linux so far, so nothing is kept to send either.
void           UploadSoon() {}
bool           RunMarkerPresent() { return false; }
void           BeginRun() {}
void           EndRun() {}
void           RecordGameSession(const GameSession&) {}
std::string    GameSessionGroup(const std::wstring&) { return {}; }
JsonValue      UsageSettings(const JsonValue&) { return JsonValue::MakeObject(); }
int            RunUploadChild() { return 0; }
SendLogsResult RunSendLogs(const std::wstring&, const std::string&) { return SendLogsResult::NoDsn; }

Worker::~Worker() = default;
void Worker::Start() {}
void Worker::Stop() {}

}  // namespace ombra::crash_upload
