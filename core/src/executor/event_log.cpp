#include "muselink/executor/event_log.h"
#include <fstream>

namespace muselink {
std::string CleanEventText(std::string_view text, size_t chars, size_t bytes) {
    std::string clean;
    bool space = false;
    for (size_t i = 0; i < text.size();) {
        const auto c = static_cast<unsigned char>(text[i]);
        const auto n = c < 0x80 ? 1U : c < 0xe0 ? 2U : c < 0xf0 ? 3U : 4U;
        const auto cp = text.substr(i, n);
        if (c <= 32 || c == 127 ||
            (cp.size() == 2 && c == 0xc2 && static_cast<unsigned char>(cp[1]) <= 0xa0) ||
            cp == "\xe2\x80\xa8" || cp == "\xe2\x80\xa9" || cp == "\xe3\x80\x80") {
            space = !clean.empty();
        } else {
            if (space)
                clean += ' ';
            clean.append(cp);
            space = false;
        }
        i += cp.size();
        if (clean.size() >= bytes + 4)
            break;
    }
    auto clipped = Utf8Clip(clean, chars, bytes);
    if (!clipped.empty() && clipped.back() == ' ')
        clipped.pop_back();
    return clipped;
}
void EventLog::Emit(std::string_view type, std::string_view job, std::string_view detail,
                    Obj extra) noexcept {
    try {
        Obj line{{"ts", FormatNowIsoLocal()},
                 {"type", std::string(type)},
                 {"job", CleanEventText(job, 80, 160)},
                 {"detail", CleanEventText(detail, 160, 160)}};
        for (const auto &field : extra) {
            if (field.first == "text" && type == "phase")
                line.emplace("text", CleanEventText(field.second.String(), 60, 240));
        }
        auto record = Json(std::move(line)).DumpCompact();
        std::lock_guard<std::mutex> hold(mutex_);
        std::error_code e;
        const auto size = fs::file_size(path_, e);
        if (!e && size + record.size() + 1 > max_bytes_) {
            auto prior = path_;
            prior += ".1";
            MoveDurable(path_, prior).Require();
        }
        std::ofstream stream(path_, std::ios::binary | std::ios::app);
        stream << record << '\n' << std::flush;
    } catch (const std::exception &) {
    }
}
} // namespace muselink
