#include "ombra-ui/clip_export.h"

#include <charconv>
#include <iterator>
#include <system_error>

namespace ombra_ui {

namespace {

// Numbers with a point in every locale: GTK takes the user's, where swprintf may write a comma.
std::wstring Fixed(double value, int decimals) {
    char       buf[400];  // the longest double takes 309 digits
    const auto end = std::to_chars(buf, std::end(buf), value, std::chars_format::fixed, decimals).ptr;
    return std::wstring(buf, end);
}

// The number after the spaces `text` starts with, taken off it.
template <class T>
bool TakeNumber(std::string_view& text, T& out) {
    while (text.starts_with(' ')) text.remove_prefix(1);
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), out);
    if (error != std::errc()) return false;
    text.remove_prefix(static_cast<size_t>(end - text.data()));
    return true;
}

bool TakeWord(std::string_view& text, std::string_view word) {
    if (!text.starts_with(word)) return false;
    text.remove_prefix(word.size());
    return true;
}

}  // namespace

std::vector<std::wstring> ExportArguments(const ClipExportJob& job) {
    std::vector<std::wstring> args{L"export", job.src, job.dst, Fixed(job.parts.front().start_s, 6),
                                   Fixed(job.to_end ? 1e9 : job.parts.back().end_s, 6)};
    const auto add = [&args](const wchar_t* name, std::wstring value) {
        args.push_back(name);
        args.push_back(std::move(value));
    };
    if (job.parts.size() > 1) {
        std::wstring parts;
        for (const ombra::ClipRange& r : job.parts)
            parts += (parts.empty() ? L"" : L",") + Fixed(r.start_s, 6) + L":" + Fixed(r.end_s, 6);
        add(L"--parts", parts);
    }
    if (!job.tracks.empty()) {
        std::wstring tracks;
        for (const bool on : job.tracks) tracks += on ? L'1' : L'0';
        add(L"--tracks", tracks);
    }
    if (!job.gains.empty()) {
        std::wstring gains;
        for (const float gain : job.gains) gains += (gains.empty() ? L"" : L",") + Fixed(gain, 2);
        add(L"--gains", gains);
    }
    if (const auto& c = job.crop)
        add(L"--crop", std::to_wstring(c->x) + L"," + std::to_wstring(c->y) + L"," + std::to_wstring(c->w) + L"," +
                           std::to_wstring(c->h));
    if (job.max_bytes) add(L"--max-bytes", std::to_wstring(job.max_bytes));
    if (job.codec) add(L"--codec", *job.codec == ombra::VideoCodec::AV1 ? L"av1" : L"h264");
    if (job.copy_video) args.push_back(L"--copy-video");
    if (job.replace) args.push_back(L"--replace");
    return args;
}

ClipExportNews ReadExportLine(std::string_view line) {
    using Kind = ClipExportNews::Kind;
    if (line.ends_with('\r')) line.remove_suffix(1);
    ClipExportNews news;
    if (line == "phase finish") {
        news.kind = Kind::kFinishing;
    } else if (TakeWord(line, "progress ")) {
        if (TakeNumber(line, news.done) && TakeNumber(line, news.total)) news.kind = Kind::kProgress;
    } else if (TakeWord(line, "done ")) {
        if (TakeNumber(line, news.start_s) && TakeNumber(line, news.end_s)) {
            news.kind = Kind::kDone;
            while (line.starts_with(' ')) line.remove_prefix(1);
            news.text = line;
        }
    } else if (TakeWord(line, "error ")) {
        news.kind = Kind::kFailed;
        news.text = line;
    }
    return news;
}

void FollowExport(ClipExportOutput& output, const std::function<void(const ClipExportNews&)>& news) {
    using Kind = ClipExportNews::Kind;
    ClipExportNews result;
    std::string    pending;
    char           buf[512];
    while (const size_t got = output.Read(buf, sizeof(buf))) {
        pending.append(buf, got);
        for (size_t nl; (nl = pending.find('\n')) != std::string::npos; pending.erase(0, nl + 1)) {
            const ClipExportNews said = ReadExportLine(std::string_view(pending).substr(0, nl));
            if (said.kind == Kind::kDone || said.kind == Kind::kFailed) result = said;
            else if (said.kind != Kind::kNone) news(said);
        }
    }
    if (result.kind == Kind::kNone) {
        result.kind = Kind::kFailed;
        result.text = "the export stopped (" + output.HowItEnded() + ")";
    }
    news(result);
}

}  // namespace ombra_ui
