#pragma once
#include "muselink/common/fs_atomic.h"
#include "muselink/common/json.h"
#include <functional>

struct sqlite3;

namespace muselink::mlindex {
struct IndexStats {
    size_t files = 0, messages = 0, threads = 0, errors = 0, changed = 0, skipped = 0;
    Json ToJson() const;
};
class MailboxIndexer {
  public:
    explicit MailboxIndexer(fs::path bridge_root, fs::path db_path = {});
    const fs::path &Path() const { return db_; }
    IndexStats Rebuild(const std::function<void()> &before_publish = {}) const;
    IndexStats Sync() const;
    Json VerifySample(int64_t sample_count = 5, bool all = false) const;

  private:
    IndexStats RebuildLocked(const std::function<void()> &before_publish) const;
    fs::path root_, db_;
};
class MailboxReader {
  public:
    explicit MailboxReader(const fs::path &database);
    ~MailboxReader();
    MailboxReader(const MailboxReader &) = delete;
    MailboxReader &operator=(const MailboxReader &) = delete;
    Arr Search(std::string query, int64_t limit = 50) const;
    sqlite3 *Connection() const;

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
} // namespace muselink::mlindex
