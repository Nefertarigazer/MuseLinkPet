#pragma once
#include "muselink/common/fs_atomic.h"
#include "muselink/common/json.h"
#include <mutex>

namespace muselink {
std::string CleanEventText(std::string_view text, size_t chars, size_t bytes);
class EventLog {
  public:
    explicit EventLog(fs::path path, size_t max_bytes = 5 * 1024 * 1024)
        : path_(std::move(path)), max_bytes_(max_bytes) {}
    void Emit(std::string_view type, std::string_view job = {}, std::string_view detail = {},
              Obj extra = {}) noexcept;

  private:
    fs::path path_;
    size_t max_bytes_;
    std::mutex mutex_;
};
} // namespace muselink
