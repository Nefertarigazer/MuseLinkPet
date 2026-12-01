#pragma once
#include "muselink/common/fs_atomic.h"
#include <vector>

namespace muselink {
struct ProcessSpec {
    std::vector<std::string> argv;
    fs::path working_dir;
    int64_t timeout_ms = 60000;
    size_t max_output_bytes = 8 * 1024 * 1024;
};
struct ProcessResult {
    TriState state = TriState::kUnknown;
    int exit_code = -1;
    bool timed_out = false;
    bool launch_failed = false;
    bool output_truncated = false;
    int64_t elapsed_ms = 0;
    std::string stdout_text, stderr_text, host_error;
};
ProcessResult RunProcess(const ProcessSpec &spec);
std::string RepairUtf8(std::string_view input);
} // namespace muselink
