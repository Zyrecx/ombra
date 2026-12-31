#include "ombra/save_context.h"

#include "ombra/util.h"

#include <chrono>
#include <cwchar>
#include <iterator>

namespace ombra {

std::mutex& LiveConfigMutex() {
    static std::mutex m;
    return m;
}

std::wstring FormatFilename(const std::string& template_str, const std::wstring& game_name,
                            const std::wstring& monitor_suffix, const std::tm* at) {
    const std::tm t = at ? *at : LocalTimeOf(std::chrono::system_clock::now());
    wchar_t date_buf[32], time_buf[32];
    std::swprintf(date_buf, std::size(date_buf), L"%04d-%02d-%02d", t.tm_year + 1900, t.tm_mon + 1, t.tm_mday);
    std::swprintf(time_buf, std::size(time_buf), L"%02d-%02d-%02d", t.tm_hour, t.tm_min, t.tm_sec);

    std::wstring result = WideFromUtf8(template_str);
    auto replace_all = [](std::wstring& str, const std::wstring& from, const std::wstring& to) {
        size_t start_pos = 0;
        while ((start_pos = str.find(from, start_pos)) != std::wstring::npos) {
            str.replace(start_pos, from.length(), to);
            start_pos += to.length();
        }
    };

    std::wstring clean_game = game_name.empty() ? L"Desktop" : game_name;
    replace_all(result, L"{game}", clean_game);
    replace_all(result, L"{date}", date_buf);
    replace_all(result, L"{time}", time_buf);
    replace_all(result, L"{monitor_suffix}", monitor_suffix);
    return result;
}

std::tm LocalTimeAtQpc(int64_t qpc) {
    const int64_t freq = QpcFrequency();
    const int64_t ago  = QpcNow() - qpc;
    auto          at   = std::chrono::system_clock::now();
    if (ago >= 0 && ago <= 600 * freq) at -= std::chrono::milliseconds(ago * 1000 / freq);
    return LocalTimeOf(at);
}

int64_t RingMaxAgeQpc(double buffer_seconds) {
    return static_cast<int64_t>((buffer_seconds + 2.0) * static_cast<double>(QpcFrequency()));
}

int64_t AudioRingMaxAgeQpc(double buffer_seconds) {
    constexpr double kMaxKeyframeSeconds = 10.0;  // encode.keyframe_sec's upper bound (config.h)
    return RingMaxAgeQpc(buffer_seconds + kMaxKeyframeSeconds);
}

}  // namespace ombra
