#pragma once
#include "muselink/identity/envelope_v3.h"
#include <sqlite3.h>

namespace muselink::sqlite {
struct DbTraits {
    using Type = sqlite3 *;
    static Type invalid() { return nullptr; }
    static void close(Type db) { sqlite3_close_v2(db); }
};
struct StmtTraits {
    using Type = sqlite3_stmt *;
    static Type invalid() { return nullptr; }
    static void close(Type statement) { sqlite3_finalize(statement); }
};
// Both stores use the same owning SQLite C API wrappers.
class Database {
  public:
    explicit Database(const fs::path &path,
                      int flags = SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_NOMUTEX) {
        sqlite3 *handle = nullptr;
        const auto rc = sqlite3_open_v2(path.u8string().c_str(), &handle, flags, nullptr);
        db_.reset(handle);
        Check(rc);
        Check(sqlite3_busy_timeout(handle, 5000));
    }
    sqlite3 *Get() const { return db_.get(); }
    void Check(int code) const {
        if (code != SQLITE_OK)
            throw std::runtime_error(db_ ? sqlite3_errmsg(Get()) : sqlite3_errstr(code));
    }
    void Exec(const char *sql) const { Check(sqlite3_exec(Get(), sql, nullptr, nullptr, nullptr)); }

  private:
    UniqueResource<DbTraits> db_;
};
class Statement {
  public:
    Statement(const Database &db, const char *sql) : db_(db) {
        sqlite3_stmt *statement = nullptr;
        const auto rc = sqlite3_prepare_v2(db.Get(), sql, -1, &statement, nullptr);
        stmt_.reset(statement);
        db_.Check(rc);
    }
    void Bind(int col, std::string_view text) {
        db_.Check(sqlite3_bind_text64(stmt_.get(), col, text.empty() ? "" : text.data(), text.size(),
                                      SQLITE_TRANSIENT, SQLITE_UTF8));
    }
    void Bind(int col, int64_t n) { db_.Check(sqlite3_bind_int64(stmt_.get(), col, n)); }
    void BindDouble(int col, double n) { db_.Check(sqlite3_bind_double(stmt_.get(), col, n)); }
    void Null(int col) { db_.Check(sqlite3_bind_null(stmt_.get(), col)); }
    bool Row() {
        auto rc = sqlite3_step(stmt_.get());
        if (rc == SQLITE_ROW)
            return true;
        if (rc != SQLITE_DONE)
            db_.Check(rc);
        return false;
    }
    void Run() {
        while (Row()) {
        }
    }
    bool IsNull(int col) const { return sqlite3_column_type(stmt_.get(), col) == SQLITE_NULL; }
    int64_t Int(int col) const { return sqlite3_column_int64(stmt_.get(), col); }
    double Number(int col) const { return sqlite3_column_double(stmt_.get(), col); }
    std::string Text(int col) const {
        const auto *s = sqlite3_column_text(stmt_.get(), col);
        return s ? std::string(reinterpret_cast<const char *>(s),
                               static_cast<size_t>(sqlite3_column_bytes(stmt_.get(), col)))
                 : std::string{};
    }
    void Reset() {
        db_.Check(sqlite3_reset(stmt_.get()));
        db_.Check(sqlite3_clear_bindings(stmt_.get()));
    }

  private:
    const Database &db_;
    UniqueResource<StmtTraits> stmt_;
};
class Transaction {
  public:
    explicit Transaction(const Database &db) : db_(db) { db_.Exec("BEGIN IMMEDIATE"); }
    ~Transaction() {
        if (!committed_)
            sqlite3_exec(db_.Get(), "ROLLBACK", nullptr, nullptr, nullptr);
    }
    Transaction(const Transaction &) = delete;
    Transaction &operator=(const Transaction &) = delete;
    void Commit() {
        db_.Exec("COMMIT");
        committed_ = true;
    }

  private:
    const Database &db_;
    bool committed_ = false;
};
} // namespace muselink::sqlite

namespace muselink::identity {
struct Policy {
    static Policy Load(const fs::path &path);
    static Policy FromJson(Json raw);
    std::string Canonical(std::string action) const;
    std::string Classify(const std::string &action) const;
    Freshness freshness{};
    int64_t seen_retention_s = 0, per_hour = 0, delay_s = 0;
    size_t max_envelope_bytes = 0;
    std::string legacy_unsigned, unknown_type, hash;
    Json tiers, aliases;
    std::map<std::string, std::string> classes;
};
struct Decision {
    std::string decision, reason;
    Json grant_id, window_s;
    std::string policy_hash;
};
struct GrantCheck {
    std::string reason, mode;
};
using GrantInspector = std::function<GrantCheck(const std::string &)>;
using AutoGrant = std::function<std::string()>;
Decision Decide(const Policy &policy, std::string_view auth, const Json &agent,
                const std::string &action, const Json &grant_id, const GrantInspector &check = {},
                const AutoGrant &automatic = {});

struct RecoveryReport {
    size_t recovered = 0, blocked = 0;
};
class IdentityStore {
  public:
    IdentityStore(fs::path id_home, fs::path bridge_home, Policy policy);
    static IdentityStore OpenEnvironment();
    Json RouteRequest(const fs::path &file, const std::string &req_id, double now,
                      const std::function<void()> &after_commit = {});
    RecoveryReport RecoverPendingDeliveries(double now);
    Json SignReply(const fs::path &draft, const fs::path &output);

  private:
    fs::path id_, bridge_;
    Policy policy_;
};
} // namespace muselink::identity
