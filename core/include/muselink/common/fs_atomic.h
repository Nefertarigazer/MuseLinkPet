#pragma once
#include "muselink/common/status.h"
#include <filesystem>
#include <memory>
#include <string_view>
#include <vector>

namespace muselink {
namespace fs = std::filesystem;
class FileLock {
  public:
    explicit FileLock(fs::path path);
    ~FileLock();
    FileLock(const FileLock &) = delete;
    FileLock &operator=(const FileLock &) = delete;
    bool TryLock(int64_t timeout_ms = 0);

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
Status WriteFileAtomic(const fs::path &target, std::string_view data, bool private_mode = false);
Status EnsurePrivateFile(const fs::path &target);
Status MoveDurable(const fs::path &src, const fs::path &dst);
Status SyncDir(const fs::path &dir);
Status RestrictFileToCurrentUserWin32(const fs::path &path);
Status EnforcePosixPrivateStore(const fs::path &path);
std::string ReadFile(const fs::path &path, size_t limit = 64 * 1024 * 1024);
std::string FormatNowIsoLocal();
bool PathUnder(std::string path, std::string base);
double EpochNow();
int ProcessId();
std::vector<std::string> NativeArgs(int argc, char **argv);
fs::path DefaultToolDir(const std::string &argv0);
std::string Environment(const char *name);
#ifdef _WIN32
std::wstring Wide(std::string_view utf8);
std::string Utf8(const wchar_t *text);
#endif
} // namespace muselink
