#include "muselink/identity/router_store.h"
#include "muselink/common/crypto.h"
#include "muselink/executor/process_runner.h"
#include <gtest/gtest.h>
#include <cstdlib>

using namespace muselink;
using namespace muselink::identity;
namespace {
constexpr int64_t now = 1794564900;
const auto repo = fs::u8path(MUSELINK_REPO_ROOT);
const auto key = std::string(32, 'K');
const auto seal_key = std::string(32, 'S');
std::string self;
Json Schema() {
    return ParseJsonStrict(ReadFile(repo / "config/muselink.site.example.json")).Take().Get("policy");
}
Json Parse(const fs::path &path) { return ParseJsonStrict(ReadFile(path)).Take(); }
Json Inner(const std::string &req, const std::string &agent, const char *type = "message") {
    return Obj{{"req_id", req},
               {"agent_id", agent},
               {"ts", now},
               {"type", type},
               {"text", "private body marker"},
               {"payload", Obj{}},
               {"reply_protocol", 3},
               {"client", Obj{{"display_name", "untrusted-display"}}}};
}
Json Pack(std::string raw, const std::string &req, const std::string &agent,
          const char *key_id = "codex#1") {
    return Obj{{"v", 3},
               {"req_id", req},
               {"agent_id", agent},
               {"signed", raw},
               {"auth", Obj{{"alg", "HMAC-SHA256"},
                            {"key_id", key_id},
                            {"sig", HmacSha256Base64(key, kReqDomain, raw)}}}};
}
Json Pack(const Json &inner, const char *key_id = "codex#1") {
    return Pack(inner.DumpCanonical(), inner.Get("req_id").String(), inner.Get("agent_id").String(),
                key_id);
}
struct Env {
    fs::path root = fs::temp_directory_path() / fs::u8path("muse-身份-" + RandomHex(8).Take());
    fs::path id = root / "identity", bridge = root / "bridge";
    Policy policy = Policy::FromJson(Schema());
    Env() {
        fs::create_directory(root);
        auto store = Store();
        WriteFileAtomic(id / "seal.key", seal_key, true).Require();
        SetAgent();
    }
    ~Env() {
        std::error_code ignored;
        fs::remove_all(root, ignored);
    }
    IdentityStore Store() const { return IdentityStore(id, bridge, policy); }
    void SetAgent(bool retired = false) const {
        Json row = Obj{{"agent_id", "codex"},
                       {"status", "active"},
                       {"tier", "whitelist"},
                       {"keys", Arr{Obj{{"key_id", "codex#1"},
                                        {"key", Sha256Hex(key)},
                                        {"retired_at", retired ? Json(now) : Json()}}}}};
        const auto sealed = HmacSha256Base64(seal_key, kSealDomain, row.DumpCanonical());
        auto keys = row.Get("keys").Items();
        keys.front()["key"] = Base64Encode(key);
        row["keys"] = std::move(keys);
        row["seal"] = sealed;
        WriteFileAtomic(id / "agents.json",
                        Json(Obj{{"v", 1}, {"agents", Obj{{"codex", row}}}}).DumpCompact(), true)
            .Require();
    }
    fs::path Input(const Json &obj) const {
        auto p = root / "incoming.json";
        WriteFileAtomic(p, obj.DumpCanonical(), true).Require();
        return p;
    }
    Json Route(const std::string &req, const Json &obj) const {
        return Store().RouteRequest(Input(obj), req, now);
    }
    fs::path Out(const std::string &dir, const std::string &req) const {
        return bridge / dir / (req + ".json");
    }
};

std::string IntentState(const Env &env, const std::string &req) {
    sqlite::Database db(env.id / "state.sqlite", SQLITE_OPEN_READONLY);
    sqlite::Statement q(db, "SELECT state FROM delivery_intents WHERE req_id=?");
    q.Bind(1, req);
    return q.Row() ? q.Text(0) : "";
}
} // namespace

TEST(Identity, V3LegacyAndEnrollRoutingParity) {
    Env env;
    auto req = std::string("codex_valid");
    auto packet = Pack(Inner(req, "codex"));
    auto result = env.Route(req, packet);
    EXPECT_EQ(result.Get("route").String(), "inbox");
    EXPECT_EQ(result.Get("decision").String(), "allow");
    EXPECT_EQ(result.Fields().size(), 11U);
    EXPECT_EQ(ReadFile(env.Out("envelopes", req)), packet.DumpCanonical());
    EXPECT_EQ(Parse(env.Out("inbox", req)).Get("from").String(), "codex");
    EXPECT_EQ(Parse(env.Out("verdicts", req)), result);

    auto tamper = Pack(Inner("codex_tamper", "codex"));
    tamper["signed"] = "{}";
    EXPECT_EQ(env.Route("codex_tamper", tamper).Get("code").String(), "bad_signature");
    EXPECT_TRUE(fs::exists(env.bridge / "alerts" / "codex_tamper.txt"));
    auto legacy = Obj{{"req_id", "downgrade"},
                      {"from", " \xc2\xa0"
                               "CoDeX "},
                      {"type", "message"}};
    EXPECT_EQ(env.Route("downgrade", legacy).Get("code").String(), "downgrade");
    legacy["req_id"] = "legacy_ok";
    legacy["from"] = "old-agent";
    EXPECT_EQ(env.Route("legacy_ok", legacy).Get("route").String(), "inbox");
    EXPECT_FALSE(Parse(env.Out("inbox", "legacy_ok")).Get("auth").Get("verified").Bool(true));

    env.SetAgent(true);
    EXPECT_EQ(env.Route("codex_retired", Pack(Inner("codex_retired", "codex"))).Get("code").String(),
              "retired_key");
    for (int i = 0; i < 4; ++i) {
        const auto id = "enroll_" + std::to_string(i);
        auto unsigned_request = Pack(Inner(id, "new-agent", "enroll"));
        unsigned_request["auth"] = nullptr;
        const auto row = env.Route(id, unsigned_request);
        if (i < 3)
            EXPECT_EQ(row.Get("route").String(), "pending");
        else
            EXPECT_EQ(row.Get("code").String(), "enroll_rate_limited");
    }
}
TEST(Identity, TamperedSealAndCopiedRecordRejected) {
    Env env;
    auto registry = Parse(env.id / "agents.json");
    registry["agents"]["codex"]["tier"] = "ask-first";
    WriteFileAtomic(env.id / "agents.json", registry.DumpCompact(), true).Require();
    EXPECT_EQ(env.Route("codex_c1", Pack(Inner("codex_c1", "codex"))).Get("code").String(),
              "registry_tampered");
    EXPECT_TRUE(fs::exists(env.bridge / "alerts" / "registry-codex.txt"));
    env.SetAgent();
    const auto grant_id = "g-00000000000a";
    const auto copied_id = "g-00000000000b";
    Json grant = Obj{{"grant_id", grant_id},    {"agent_id", "codex"},
                     {"status", "active"},      {"action", "publish-release"},
                     {"expires_at", now + 120}, {"not_before", now - 1},
                     {"max_uses", 2},           {"conditions", Arr{}},
                     {"mode", "delay"}};
    grant["seal"] = HmacSha256Base64(seal_key, kSealDomain, grant.DumpCanonical());
    WriteFileAtomic(
        env.id / "grants.json",
        Json(Obj{{"v", 1}, {"grants", Obj{{grant_id, grant}, {copied_id, grant}}}}).DumpCompact(), true)
        .Require();
    auto ingest = Inner("codex_grant", "codex", "publish-voicebridge");
    ingest["grant_id"] = copied_id;
    const auto tampered = env.Route("codex_grant", Pack(ingest));
    EXPECT_EQ(tampered.Get("decision").String(), "ask_user");
    EXPECT_EQ(tampered.Get("reason").String(), "grant_tampered");
    ingest["req_id"] = "codex_grant2";
    ingest["grant_id"] = grant_id;
    const auto valid = env.Route("codex_grant2", Pack(ingest));
    EXPECT_EQ(valid.Get("decision").String(), "delay");
    EXPECT_EQ(valid.Get("type").String(), "publish-release");
    EXPECT_EQ(valid.Get("grant_id").String(), grant_id);
}
TEST(Identity, ReplayDuplicateVsConflict) {
    Env env;
    const auto req = std::string("codex_r1");
    auto original = Inner(req, "codex");
    const auto good = Pack(original);
    EXPECT_EQ(env.Route(req, good).Get("route").String(), "inbox");
    EXPECT_EQ(env.Route(req, good).Get("route").String(), "duplicate");
    original["text"] = "replacement";
    const auto rejected = env.Route(req, Pack(original));
    EXPECT_EQ(rejected.Get("route").String(), "rejected");
    EXPECT_EQ(rejected.Get("code").String(), "conflict");
    EXPECT_TRUE(fs::exists(env.bridge / "alerts" / (req + ".txt")));
    EXPECT_EQ(Parse(env.Out("inbox", req)).Get("text").String(), "private body marker");
    EXPECT_EQ(Parse(env.Out("verdicts", req)).Get("route").String(), "inbox");
    const auto audit = ReadFile(env.id / "audit.jsonl");
    EXPECT_EQ(audit.find("private body marker"), audit.npos);
    EXPECT_EQ(audit.find("replacement"), audit.npos);
}
TEST(Identity, CrashWindowBetweenSeenCommitAndInboxRename) {
    Env env;
    const auto req = std::string("codex_crash");
    const auto original = env.Input(Pack(Inner(req, "codex")));
    const auto fault = RunProcess({{self, "--crash-after-commit", env.id.u8string(),
                                    env.bridge.u8string(), original.u8string(), req},
                                   {},
                                   10000,
                                   65536});
    ASSERT_EQ(fault.exit_code, 72) << fault.host_error << fault.stderr_text;
    EXPECT_FALSE(fs::exists(env.Out("inbox", req)));
    {
        sqlite::Database db(env.id / "state.sqlite", SQLITE_OPEN_READONLY);
        sqlite::Statement seen(db, "SELECT route FROM seen WHERE req_id=?");
        seen.Bind(1, req);
        ASSERT_TRUE(seen.Row());
        EXPECT_EQ(seen.Text(0), "staged:inbox");
    }
    EXPECT_EQ(IntentState(env, req), "staged");
    auto restarted = env.Store();
    EXPECT_EQ(restarted.RouteRequest(original, req, now).Get("route").String(), "inbox");
    EXPECT_TRUE(fs::exists(env.Out("inbox", req)));
    EXPECT_TRUE(fs::exists(env.Out("verdicts", req)));
    EXPECT_TRUE(fs::exists(env.Out("envelopes", req)));
    EXPECT_EQ(IntentState(env, req), "committed");
    EXPECT_EQ(restarted.RouteRequest(original, req, now).Get("route").String(), "duplicate");
}
TEST(Identity, RecoveryDoesNotRequeueWorkAlreadyClaimed) {
    Env env;
    const auto req = std::string("codex_handled");
    auto p = env.Input(Pack(Inner(req, "codex")));
    auto s = env.Store();
    EXPECT_EQ(
        s.RouteRequest(p, req, now, [] { throw std::runtime_error("fault"); }).Get("code").String(),
        "internal");
    ASSERT_EQ(IntentState(env, req), "staged");
    // Simulate a crash after the atomic rename and after a worker claims it.
    MoveDurable(env.bridge / "inbox" / ("." + req + ".route"), env.Out("processed", req)).Require();
    auto reopened = env.Store();
    auto report = reopened.RecoverPendingDeliveries(now);
    EXPECT_EQ(report.recovered, 1U);
    EXPECT_EQ(report.blocked, 0U);
    EXPECT_EQ(IntentState(env, req), "committed");
    EXPECT_FALSE(fs::exists(env.Out("inbox", req)));
    EXPECT_EQ(reopened.RouteRequest(p, req, now).Get("route").String(), "duplicate");
}
TEST(Identity, RecoveryScanPreservesPostmanWakeUntilTheOriginalReturns) {
    Env env;
    const auto req = std::string("codex_other");
    auto packet = Pack(Inner(req, "codex"));
    auto s = env.Store();
    EXPECT_EQ(s.RouteRequest(env.Input(packet), req, now, [] { throw std::runtime_error("fault"); })
                  .Get("code")
                  .String(),
              "internal");
    // Another request starts the process and publishes this one. The postman
    // still needs the original route and metadata when it retries this file.
    EXPECT_EQ(env.Route("codex_new", Pack(Inner("codex_new", "codex"))).Get("route").String(), "inbox");
    EXPECT_EQ(IntentState(env, req), "committed");
    EXPECT_EQ(env.Route(req, packet).Get("route").String(), "inbox");
    EXPECT_EQ(env.Route(req, packet).Get("route").String(), "duplicate");
}
TEST(Identity, StartupScanKeepsDamagedIntentAndContinues) {
    Env env;
    for (const auto *id : {"codex_damaged", "codex_intact"}) {
        auto p = env.Input(Pack(Inner(id, "codex")));
        EXPECT_EQ(env.Store()
                      .RouteRequest(p, id, now, [] { throw std::runtime_error("fault"); })
                      .Get("code")
                      .String(),
                  "internal");
        // The next RouteRequest scans all outstanding work, so damage the
        // first stage before staging the second one.
        if (id == std::string("codex_damaged"))
            WriteFileAtomic(env.bridge / ".staging" / "codex_damaged.target", "changed", true).Require();
    }
    const auto report = env.Store().RecoverPendingDeliveries(now);
    EXPECT_EQ(report.recovered, 1U);
    EXPECT_EQ(report.blocked, 1U);
    EXPECT_FALSE(fs::exists(env.Out("inbox", "codex_damaged")));
    EXPECT_TRUE(fs::exists(env.Out("inbox", "codex_intact")));
    EXPECT_EQ(IntentState(env, "codex_damaged"), "staged");
}
TEST(Identity, SignatureOrderAndReplyRecipient) {
    Env env;
    const auto req = std::string("codex_rpl");
    auto boolean = Inner(req, "codex");
    boolean["ts"] = true;
    const auto default_packet = Pack(boolean);
    auto wrong = default_packet;
    wrong["auth"]["sig"] = Base64Encode(std::string(32, '!'));
    EXPECT_EQ(env.Route(req, wrong).Get("code").String(), "bad_signature");
    EXPECT_EQ(env.Route(req, default_packet).Get("code").String(), "bad_inner");
    EXPECT_EQ(env.Route(req, Pack(Inner(req, "codex"))).Get("route").String(), "inbox");
    const auto draft = env.Input(Obj{{"req_id", req},
                                     {"agent_id", "wrong-agent"},
                                     {"seq", 1},
                                     {"final", true},
                                     {"status", "ok"},
                                     {"replied_at", "2026-11-12T09:17:00+00:00"},
                                     {"from", "muse"},
                                     {"text", "已完成 😀"},
                                     {"reply_protocol", 2}});
    const auto output = env.root / "reply.json";
    ASSERT_TRUE(env.Store().SignReply(draft, output).Get("ok").Bool());
    const auto envelope = Parse(output);
    EXPECT_EQ(envelope.Get("agent_id").String(), "codex");
    EXPECT_EQ(VerifyReplyEnvelope(envelope, key, req, "codex", 1).Get("text").String(), "已完成 😀");
    EXPECT_FALSE(ConstantTimeEquals(envelope.Get("auth").Get("sig").String(),
                                    HmacSha256Base64(key, kReqDomain, envelope.Get("signed").String())));
    EXPECT_EQ(VerifyVectors(repo / "spec/test-vectors/identity.json"), 5U);
}
int main(int argc, char **argv) {
    const auto args = NativeArgs(argc, argv);
    self = (DefaultToolDir(args.front()) / fs::u8path(args.front()).filename()).u8string();
    if (args.size() == 6 && args[1] == "--crash-after-commit") {
        IdentityStore store(fs::u8path(args[2]), fs::u8path(args[3]), Policy::FromJson(Schema()));
        store.RouteRequest(fs::u8path(args[4]), args[5], now, [] { std::_Exit(72); });
        return 1;
    }
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
