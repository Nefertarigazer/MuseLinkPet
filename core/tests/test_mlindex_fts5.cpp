#include "muselink/mlindex/mailbox_indexer.h"
#include "muselink/common/crypto.h"
#include "muselink/identity/router_store.h"
#include <gtest/gtest.h>

using namespace muselink;
using namespace muselink::mlindex;
namespace {
struct Fixture {
    fs::path root = fs::temp_directory_path() / fs::u8path("muse-信箱-" + RandomHex(8).Take());
    MailboxIndexer index{root};
    Fixture() {
        fs::create_directory(root);
        for (auto dir : {"sent", "inbox", "claimed", "pending", "done", "rejected", "outbox", "archive",
                         "quarantine", "ack"})
            fs::create_directory(root / dir);
    }
    ~Fixture() {
        std::error_code ec;
        fs::remove_all(root, ec);
    }
    void Request(const std::string &id, const std::string &agent, const char *dir,
                 const std::string &text, const std::string &type = "message", bool signed_ = false,
                 const Json &payload = Obj{}, const std::string &explicit_thread = {}) const {
        Json draft =
            Obj{{"req_id", id}, {"from", agent},      {"type", type},
                {"text", text}, {"payload", payload}, {"created_at", "2026-11-12T10:15:00.000+01:00"}};
        if (!explicit_thread.empty())
            draft["thread_id"] = explicit_thread;
        if (signed_) {
            draft.Fields().erase("from");
            draft["agent_id"] = agent;
            draft["reply_protocol"] = 3;
            auto raw = draft.DumpCompact();
            draft = Obj{{"v", 3},
                        {"req_id", id},
                        {"agent_id", agent},
                        {"signed", std::move(raw)},
                        {"auth", Obj{}}};
        }
        WriteFileAtomic(root / dir / (id + ".json"), draft.DumpCompact()).Require();
    }
    void Reply(const std::string &id, int seq, const char *dir, const std::string &status,
               const Json &final, const std::string &text = "reply", bool signed_ = false) const {
        Json draft = Obj{{"req_id", id},   {"seq", seq},   {"status", status},
                         {"from", "muse"}, {"text", text}, {"replied_at", "2026-11-12T09:16:00+00:00"}};
        if (!final.IsNull())
            draft["final"] = final;
        if (signed_)
            draft = Obj{{"v", 3},
                        {"req_id", id},
                        {"seq", seq},
                        {"signed", draft.DumpCompact()},
                        {"auth", Obj{}}};
        auto digit = std::to_string(seq);
        WriteFileAtomic(
            root / dir /
                (id + (seq ? "." + std::string(3 - digit.size(), '0') + digit : "") + ".reply.json"),
            draft.DumpCompact())
            .Require();
    }
    void Ack(const std::string &id) {
        WriteFileAtomic(root / "ack" / (id + ".001.ack"), "2026-11-12T09:15:03+00:00").Require();
    }
};
std::string State(const sqlite::Database &db, const std::string &req) {
    sqlite::Statement select(db, "SELECT state FROM requests WHERE req_id=?");
    select.Bind(1, req);
    return select.Row() ? select.Text(0) : "";
}
int64_t Count(const sqlite::Database &db, const char *query) {
    sqlite::Statement rows(db, query);
    return rows.Row() ? rows.Int(0) : -1;
}
} // namespace

TEST(Mailbox, Mailbox180FilesZeroParseErrors) {
    Fixture mailbox;
    constexpr const char *agents[]{"codex-legion", "kiro", "workbuddy", "opencode"};
    for (int i = 0; i < 45; ++i) {
        const auto id = "request_" + std::to_string(i);
        const auto type = i < 15 ? (i % 2 == 0 ? "publish-release" : "publish-voicebridge") : "message";
        const Json release = Obj{{"version", "1.8.5"},
                                 {"package_path", "D:\\out\\bundle.zip"},
                                 {"package_size", 123},
                                 {"setup_path", "D:\\out\\setup.exe"},
                                 {"setup_size", 124},
                                 {"sha256", "package-hash"},
                                 {"setup_sha256", "setup-hash"},
                                 {"test", true},
                                 {"notes", "notes"}};
        mailbox.Request(id, agents[i % 4], "sent", "正在执行微信语音桥 v1.8.5 灰度发版校验", type,
                        i % 2 == 0, release, i == 20 ? "review" : "");
        mailbox.Request(id, agents[i % 4],
                        i == 1   ? "rejected"
                        : i == 2 ? "done"
                                 : "inbox",
                        "worker copy", type);
        mailbox.Reply(id, 1, "outbox", "ok", false, "not final", i % 2 == 0);
        if (i != 4)
            mailbox.Ack(id);
        if (i % 3 == 0)
            mailbox.Reply(id, 2, "archive", "ok", true, "final", i % 2 == 0);
        if (i == 4)
            mailbox.Reply(id, 2, "quarantine", "error", true, "isolated");
        if (i == 5)
            mailbox.Reply(id, 2, "outbox", "needs-user", true, "approval");
    }
    mailbox.Reply("kiro_unarchived", 0, "archive", "ok", nullptr, "orphan legacy");
    mailbox.Request("enroll_pending", "kiro", "pending", "Waiting on enrollment", "enroll");
    WriteFileAtomic(mailbox.root / "outbox" / "x.reply.json.tmp", "{").Require();
    const auto stats = mailbox.index.Rebuild();
    EXPECT_GE(stats.files, 180U);
    EXPECT_EQ(stats.errors, 0U);
    auto verified = mailbox.index.VerifySample(10);
    EXPECT_TRUE(verified.Get("ok").Bool());
    EXPECT_EQ(verified.Get("matched").Int(), 10);
    sqlite::Database db(mailbox.index.Path(), SQLITE_OPEN_READONLY);
    EXPECT_EQ(Count(db, "SELECT count(*) FROM release_cards WHERE setup_present=1 AND notes='notes'"),
              15);
    EXPECT_EQ(Count(db, "SELECT count(*) FROM threads WHERE id='codex/review' AND agent_id='codex'"), 1);
    EXPECT_EQ(Count(db, "SELECT count(*) FROM requests WHERE req_id='kiro_unarchived' AND "
                        "thread_id='orphan/unarchived' AND agent_id='' AND source_hint='kiro'"),
              1);
    EXPECT_EQ(State(db, "request_0"), "final_read");
    EXPECT_EQ(State(db, "request_1"), "rejected");
    EXPECT_EQ(State(db, "request_2"), "final_read");
    EXPECT_EQ(State(db, "request_4"), "acked");
    EXPECT_EQ(State(db, "request_5"), "needs_user");
    EXPECT_EQ(State(db, "enroll_pending"), "needs_user");
}
TEST(Mailbox, ShadowDbRebuildPreservesReadersOnFailure) {
    Fixture mailbox;
    mailbox.Request("request_old", "codex", "sent", "old snapshot");
    mailbox.index.Rebuild();
    MailboxReader reader(mailbox.index.Path());
    ASSERT_EQ(sqlite3_exec(reader.Connection(), "BEGIN", nullptr, nullptr, nullptr), SQLITE_OK);
    ASSERT_EQ(reader.Search("old snapshot").size(), 1U);
    mailbox.Request("request_new", "codex", "sent", "new snapshot");
    EXPECT_THROW(mailbox.index.Rebuild([] { throw std::runtime_error("injected disk failure"); }),
                 std::runtime_error);
    EXPECT_EQ(reader.Search("old snapshot").size(), 1U);
    EXPECT_TRUE(MailboxReader(mailbox.index.Path()).Search("new snapshot").empty());
    EXPECT_EQ(mailbox.index.Rebuild().files, 2U);
    EXPECT_TRUE(reader.Search("new snapshot").empty());
    EXPECT_EQ(MailboxReader(mailbox.index.Path()).Search("new snapshot").size(), 1U);
    EXPECT_EQ(sqlite3_exec(reader.Connection(), "COMMIT", nullptr, nullptr, nullptr), SQLITE_OK);
    EXPECT_EQ(reader.Search("new snapshot").size(), 1U);
}
TEST(Mailbox, ChineseTrigramAndShortQueryFallback) {
    Fixture mailbox;
    mailbox.Request("request_one", "codex", "inbox",
                    "正在执行微信语音桥 v1.8.5 灰度发版校验 100% _a x\"y");
    mailbox.Request("request_two", "kiro", "inbox", "unrelated health check");
    mailbox.index.Rebuild();
    MailboxReader reader(mailbox.index.Path());
    for (const auto *q : {"灰度发版", "发版", "桥", "%", "_a", "x\"y"}) {
        auto items = reader.Search(q);
        ASSERT_EQ(items.size(), 1U) << q;
        auto clip = items.front().Get("snippet").String();
        EXPECT_NE(clip.find(std::string("<<") + q + ">>"), clip.npos);
    }
    EXPECT_TRUE(reader.Search("  ").empty());
    EXPECT_EQ(reader.Search(" HEALTH ").size(), 1U);
}
TEST(Mailbox, ReadOnlyConnectionRejectsWrites) {
    Fixture mailbox;
    mailbox.index.Rebuild();
    MailboxReader reader(mailbox.index.Path());
    EXPECT_EQ(sqlite3_db_readonly(reader.Connection(), "main"), 1);
    EXPECT_EQ(sqlite3_exec(reader.Connection(), "DELETE FROM messages", nullptr, nullptr, nullptr),
              SQLITE_READONLY);
    EXPECT_EQ(sqlite3_exec(reader.Connection(), "INSERT INTO meta VALUES('test','test')", nullptr,
                           nullptr, nullptr),
              SQLITE_READONLY);
    sqlite::Database db(mailbox.index.Path(), SQLITE_OPEN_READONLY);
    sqlite::Statement mode(db, "PRAGMA journal_mode");
    ASSERT_TRUE(mode.Row());
    EXPECT_EQ(mode.Text(0), "wal");
}
TEST(Mailbox, UnavailableMailboxLeavesTheIndexInPlace) {
    Fixture mailbox;
    mailbox.Request("request_example", "codex", "sent", "previous snapshot");
    mailbox.index.Rebuild();
    const auto missing = mailbox.root / "not-mounted";
    MailboxIndexer offline(missing, mailbox.index.Path());
    EXPECT_THROW(offline.Rebuild(), std::runtime_error);
    EXPECT_THROW(offline.Sync(), std::runtime_error);
    EXPECT_FALSE(fs::exists(missing));
    EXPECT_EQ(MailboxReader(mailbox.index.Path()).Search("previous snapshot").size(), 1U);
}
TEST(Mailbox, IncrementalSyncUpdatesOnlyTheAffectedGroups) {
    Fixture mailbox;
    mailbox.Request("request_initial", "codex", "inbox", "initial text");
    mailbox.Request("request_stable", "kiro", "sent", "stable body");
    mailbox.Reply("request_initial", 1, "outbox", "ok", true, "completed text");
    const auto first = mailbox.index.Rebuild();
    EXPECT_EQ(first.files, 3U);
    EXPECT_EQ(mailbox.index.Sync().changed, 0U);
    fs::rename(mailbox.root / "outbox" / "request_initial.001.reply.json",
               mailbox.root / "archive" / "request_initial.001.reply.json");
    {
        sqlite::Database before(mailbox.index.Path(), SQLITE_OPEN_READONLY);
        EXPECT_EQ(State(before, "request_initial"), "replied");
        EXPECT_FALSE(mailbox.index.VerifySample(10, true).Get("ok").Bool(true));
    }
    mailbox.Request("request_initial", "codex", "inbox", "edited input", "message", false, Obj{},
                    "review");
    auto modified = mailbox.index.Sync();
    EXPECT_EQ(modified.changed, 3U);
    EXPECT_EQ(modified.skipped, 1U);
    sqlite::Database db(mailbox.index.Path(), SQLITE_OPEN_READONLY);
    EXPECT_EQ(State(db, "request_initial"), "final_read");
    EXPECT_EQ(Count(db, "SELECT count(*) FROM threads WHERE id='codex/chat'"), 0);
    EXPECT_EQ(Count(db, "SELECT count(*) FROM threads WHERE id='codex/review'"), 1);
    EXPECT_EQ(Count(db, "SELECT count(*) FROM threads WHERE id='kiro/chat'"), 1);
    MailboxReader reader(mailbox.index.Path());
    EXPECT_TRUE(reader.Search("initial text").empty());
    EXPECT_EQ(reader.Search("edited input").size(), 1U);
    EXPECT_EQ(reader.Search("stable body").size(), 1U);
    EXPECT_TRUE(mailbox.index.VerifySample(10, true).Get("ok").Bool());
    fs::remove(mailbox.root / "inbox" / "request_initial.json");
    fs::remove(mailbox.root / "archive" / "request_initial.001.reply.json");
    EXPECT_EQ(mailbox.index.Sync().changed, 2U);
    EXPECT_EQ(Count(db, "SELECT count(*) FROM requests WHERE req_id='request_initial'"), 0);
    EXPECT_EQ(Count(db, "SELECT count(*) FROM threads WHERE id='codex/review'"), 0);
}
