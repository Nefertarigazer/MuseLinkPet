#include "muselink/identity/router_store.h"
#include "muselink/common/crypto.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <fstream>
#include <limits>
#include <set>
#ifndef _WIN32
#include <cerrno>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace muselink::identity {
namespace {
using sqlite::Database;
using sqlite::Statement;
using sqlite::Transaction;
using Names = std::set<std::string, std::less<>>;
constexpr auto kWaitMs = 10000;
constexpr auto kRegistryLimit = 32 * 1024 * 1024;
constexpr auto kAuditLimit = 5 * 1024 * 1024;
const Names policy_classes{"conversation", "task", "privileged", "red_line"};
const Names rules{"allow", "ask", "grant_or_ask", "reject"};
const Names impersonation{"bad_alg",     "bad_key_id",    "bad_encoding",     "unknown_key",
                          "retired_key", "bad_signature", "registry_tampered"};
const Names post_auth{"bad_inner", "stale", "future", "id_mismatch"};

bool Comment(const std::string &key) { return !key.empty() && key.front() == '_'; }
void CheckKeys(const Json &value, const Names &allowed, const char *field) {
    if (!value.IsObject())
        throw IdentityError(field);
    for (const auto &item : value.Fields()) {
        if (!Comment(item.first) && !allowed.count(item.first))
            throw IdentityError(field);
    }
}
int64_t Positive(const Json &value, const char *field) {
    const auto n = value.Int();
    if (n <= 0)
        throw IdentityError(field);
    return n;
}
bool RestrictedRule(const std::string &rule) { return rule == "ask" || rule == "reject"; }
std::string Lower(std::string value) {
    for (auto &c : value)
        if (c >= 'A' && c <= 'Z')
            c = static_cast<char>(c + 32);
    return value;
}
std::string TrimLegacy(std::string_view value) {
    // Python's str.strip includes Unicode spaces around self-declared v1 names.
    static const std::vector<std::string_view> spaces{" ",
                                                      "\t",
                                                      "\n",
                                                      "\v",
                                                      "\f",
                                                      "\r",
                                                      "\x1c",
                                                      "\x1d",
                                                      "\x1e",
                                                      "\x1f",
                                                      "\xc2\x85",
                                                      "\xc2\xa0",
                                                      "\xe1\x9a\x80",
                                                      "\xe2\x80\x80",
                                                      "\xe2\x80\x81",
                                                      "\xe2\x80\x82",
                                                      "\xe2\x80\x83",
                                                      "\xe2\x80\x84",
                                                      "\xe2\x80\x85",
                                                      "\xe2\x80\x86",
                                                      "\xe2\x80\x87",
                                                      "\xe2\x80\x88",
                                                      "\xe2\x80\x89",
                                                      "\xe2\x80\x8a",
                                                      "\xe2\x80\xa8",
                                                      "\xe2\x80\xa9",
                                                      "\xe2\x80\xaf",
                                                      "\xe2\x81\x9f",
                                                      "\xe3\x80\x80"};
    bool found;
    do {
        found = false;
        for (const auto space : spaces) {
            if (value.substr(0, space.size()) == space) {
                value.remove_prefix(space.size());
                found = true;
            }
            if (value.size() >= space.size() && value.substr(value.size() - space.size()) == space) {
                value.remove_suffix(space.size());
                found = true;
            }
        }
    } while (found);
    return std::string(value);
}
std::string InertText(const Json &value, std::string_view alphabet) {
    auto text = value.IsString()                                             ? value.String()
                : value.IsNull() || value == Json(false) || value == Json(0) ? ""
                                                                             : value.DumpCompact();
    std::string out;
    for (char c : text) {
        if (alphabet.find(c) != alphabet.npos)
            out += c;
        if (out.size() == 40)
            break;
    }
    return out;
}
std::string Label(const Json &value) {
    return InertText(value, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.-");
}
std::string LegacyType(const Json &value) {
    auto text = value.IsString() ? value.String() : value.IsNull() ? "" : value.DumpCompact();
    return CurrentType(InertText(Lower(std::move(text)), "abcdefghijklmnopqrstuvwxyz0123456789_-"));
}
Json ResultRow(std::string route, const std::string &req, std::string agent = {},
               std::string auth = "failed", std::string code = {}, std::string type = {},
               const Decision *choice = nullptr, bool alert = false, std::string reply = "none") {
    return Obj{{"route", std::move(route)},
               {"req_id", req},
               {"agent_id", std::move(agent)},
               {"auth", std::move(auth)},
               {"code", std::move(code)},
               {"type", std::move(type)},
               {"decision", choice ? Json(choice->decision) : Json()},
               {"reason", choice ? Json(choice->reason) : Json()},
               {"grant_id", choice ? choice->grant_id : Json()},
               {"alert", alert},
               {"reply_hint", std::move(reply)}};
}
void RequirePrivateDir(const fs::path &p) {
    if (p.empty())
        throw IdentityError("insecure_store");
    if (!fs::exists(p)) {
        if (const auto parent = p.parent_path(); !parent.empty())
            fs::create_directories(parent);
#ifdef _WIN32
        fs::create_directory(p);
#else
        if (mkdir(p.c_str(), 0700) != 0 && errno != EEXIST)
            throw IdentityError("insecure_store");
#endif
        SyncDir(p.parent_path()).Require();
    }
    if (!fs::is_directory(fs::symlink_status(p)))
        throw IdentityError("insecure_store");
}
void RequireLock(FileLock &lock) {
    if (!lock.TryLock(kWaitMs))
        throw IdentityError("store_busy");
}
bool HasColumn(const Database &db, const char *table_info, const char *name) {
    Statement columns(db, table_info);
    while (columns.Row())
        if (columns.Text(1) == name)
            return true;
    return false;
}
Database OpenState(const fs::path &id_home) {
    const auto p = id_home / "state.sqlite";
    EnsurePrivateFile(p).Require();
    Database db(p);
    db.Check(sqlite3_busy_timeout(db.Get(), kWaitMs));
    db.Exec(R"SQL(
        PRAGMA synchronous=FULL;
        CREATE TABLE IF NOT EXISTS seen(req_id TEXT PRIMARY KEY,agent_id TEXT,digest TEXT,first_seen INTEGER,route TEXT);
        CREATE TABLE IF NOT EXISTS grant_uses(grant_id TEXT,req_id TEXT,state TEXT,at INTEGER,expires_at INTEGER,
                    facts_digest TEXT DEFAULT '',PRIMARY KEY(grant_id,req_id));
        CREATE TABLE IF NOT EXISTS revocations(grant_id TEXT PRIMARY KEY,at INTEGER,reason TEXT);
        CREATE TABLE IF NOT EXISTS enroll_log(req_id TEXT PRIMARY KEY,agent_id TEXT,at INTEGER);
        CREATE TABLE IF NOT EXISTS delivery_intents(
            req_id TEXT PRIMARY KEY,agent_id TEXT NOT NULL,digest TEXT NOT NULL,route TEXT NOT NULL,
            result_json TEXT NOT NULL,target_dir TEXT NOT NULL,has_envelope INTEGER NOT NULL,
            created_at INTEGER NOT NULL,state TEXT NOT NULL,
            envelope_sha256 TEXT NOT NULL,verdict_sha256 TEXT NOT NULL,target_sha256 TEXT NOT NULL,
            notice_pending INTEGER NOT NULL DEFAULT 0);
        CREATE INDEX IF NOT EXISTS delivery_intents_state ON delivery_intents(state);
        PRAGMA user_version=2;
    )SQL");
    constexpr auto grant_info = "PRAGMA table_info(grant_uses)";
    if (!HasColumn(db, grant_info, "facts_digest")) {
        try {
            db.Exec("ALTER TABLE grant_uses ADD COLUMN facts_digest TEXT DEFAULT ''");
        } catch (const std::runtime_error &) {
            if (!HasColumn(db, grant_info, "facts_digest"))
                throw;
        }
    }
    if (!HasColumn(db, "PRAGMA table_info(delivery_intents)", "notice_pending"))
        db.Exec("ALTER TABLE delivery_intents ADD COLUMN notice_pending INTEGER NOT NULL DEFAULT 0");
    return db;
}
void TryAlert(const fs::path &bridge, const std::string &req, const std::string &body) noexcept {
    if (!IsValidReqId(req))
        return;
    try {
        FileLock alert_lock(bridge / "alerts" / ".write.lock");
        RequireLock(alert_lock);
        const auto p = bridge / "alerts" / (req + ".txt");
        if (!fs::exists(p))
            WriteFileAtomic(p, body + "\n", true).Require();
    } catch (const std::exception &) {
    }
}
void Audit(const fs::path &id, const Json &row, double now, const std::string &digest = {}) noexcept {
    try {
        FileLock audit_lock(id / "audit.lock");
        RequireLock(audit_lock);
        const auto p = id / "audit.jsonl";
        auto record = Obj{{"event", "route"}, {"ts", static_cast<int64_t>(now)}, {"digest", digest}};
        for (auto key : {"req_id", "agent_id", "route", "code", "decision", "reason"})
            record.emplace(key, row.Get(key));
        if (fs::exists(p) && fs::file_size(p) > kAuditLimit)
            MoveDurable(p, id / "audit.jsonl.1").Require();
        if (!fs::exists(p))
            WriteFileAtomic(p, "", true).Require();
        std::ofstream stream(p, std::ios::app | std::ios::binary);
        stream << Json(std::move(record)).DumpCanonical() << '\n' << std::flush;
    } catch (const std::exception &) {
    }
}
Json RegistryFile(const fs::path &id, const char *basename, const char *section) {
    try {
        const auto path = id / basename;
        if (!fs::exists(path))
            return Obj{};
        auto file = ParseJsonStrict(ReadFile(path, kRegistryLimit)).Take();
        if (!file.Get("v").IsInt() || file.Get("v").Int() != 1 || !file.Get(section).IsObject())
            throw IdentityError("store_corrupt");
        return file.Get(section);
    } catch (const std::exception &) {
        throw IdentityError("store_corrupt");
    }
}
std::string SealKey(const fs::path &id) {
    FileLock lock(id / "seal.lock");
    RequireLock(lock);
    const auto path = id / "seal.key";
    // A seal is meaningful only with the key that created the stored record.
    try {
        auto bytes = ReadFile(path, 32);
        if (bytes.size() != 32)
            throw IdentityError("store_corrupt");
        return bytes;
    } catch (const std::exception &) {
        throw IdentityError("store_corrupt");
    }
}
bool CheckSeal(const fs::path &id, const Json &draft, const Json &seal) {
    return seal.IsString() &&
           ConstantTimeEquals(seal.String(),
                              HmacSha256Base64(SealKey(id), kSealDomain, draft.DumpCanonical()));
}
Json Agent(const fs::path &id, const fs::path &bridge, const std::string &name) {
    auto file = RegistryFile(id, "agents.json", "agents");
    if (!file.Has(name))
        return {};
    auto entry = file.Get(name);
    if (entry.IsObject() && entry.Get("agent_id").String() == name && entry.Get("keys").IsArray()) {
        auto sealed = entry;
        sealed.Fields().erase("seal");
        Arr keys;
        bool valid_keys = true;
        for (auto item : sealed.Get("keys").Items()) {
            auto bytes = Base64DecodeStrict(item.Get("key").String(), 32);
            if (!item.IsObject() || !bytes) {
                valid_keys = false;
                break;
            }
            item["key"] = Sha256Hex(bytes.Take());
            keys.push_back(std::move(item));
        }
        sealed["keys"] = std::move(keys);
        if (valid_keys && CheckSeal(id, sealed, entry.Get("seal")))
            return entry;
    }
    if (IsValidAgentId(name))
        TryAlert(bridge, "registry-" + name, "possible registry tampering for " + name);
    throw IdentityError("registry_tampered");
}
bool Registered(const fs::path &id, const fs::path &bridge, const std::string &name) {
    if (name.empty())
        return false;
    try {
        return !Agent(id, bridge, name).IsNull();
    } catch (const IdentityError &e) {
        if (e.Code() == "registry_tampered")
            return true;
        throw;
    }
}
std::pair<std::string, std::string> Credential(const Json &entry, const std::string &name,
                                               const std::optional<std::string> &key_id) {
    if (entry.IsNull())
        throw IdentityError("unknown_agent");
    if (entry.Get("status").String() != "active")
        throw IdentityError("agent_revoked");
    for (const auto &key : entry.Get("keys").Items()) {
        const auto current = key.Get("key_id").String();
        const bool retired = !key.Get("retired_at").IsNull();
        if (key_id ? *key_id != current : retired)
            continue;
        if (retired)
            throw IdentityError("retired_key");
        const auto owner = ParseKeyId(current);
        auto decoded = Base64DecodeStrict(key.Get("key").String(), 32);
        if (!decoded || !owner || *owner != name)
            throw IdentityError("registry_tampered");
        return {current, decoded.Take()};
    }
    throw IdentityError("unknown_key");
}
bool CompareCondition(const Json &cond, const Json &facts) {
    auto field = cond.Get("field").String();
    const Json *fact = &facts;
    for (size_t start = 0;;) {
        const auto end = field.find('.', start);
        fact = &fact->Get(std::string_view(field).substr(start, end - start));
        if (fact->IsNull())
            return false;
        if (end == field.npos)
            break;
        start = end + 1;
    }
    const auto op = cond.Get("op").String();
    const auto &value = cond.Get("value");
    if (op == "equals")
        return *fact == value;
    if (op == "iequals")
        return fact->IsString() && value.IsString() && Lower(fact->String()) == Lower(value.String());
    if (op == "prefix")
        return fact->IsString() && value.IsString() &&
               fact->String().compare(0, value.String().size(), value.String()) == 0;
    if (op == "in")
        return value.IsArray() &&
               std::find(value.Items().begin(), value.Items().end(), *fact) != value.Items().end();
    if (op == "min" || op == "max") {
        if (!value.IsNumber() || !fact->IsNumber())
            return false;
        if (value.IsInt() && fact->IsInt())
            return op == "min" ? fact->Int() >= value.Int() : fact->Int() <= value.Int();
        return op == "min" ? fact->Number() >= value.Number() : fact->Number() <= value.Number();
    }
    return op == "path_under" && PathUnder(fact->String(), value.String());
}
class Routes {
  public:
    Routes(const fs::path &id, const fs::path &bridge, const Policy &policy, double now)
        : id_(id), bridge_(bridge), policy_(policy), now_(now) {}

    GrantCheck CheckGrant(const Database &db, const std::string &id, const Json &grant,
                          const std::string &agent, const std::string &action, const Json &facts) const {
        if (grant.IsNull())
            return {"unknown_grant", {}};
        auto data = grant;
        if (!data.IsObject() || data.Get("grant_id").String() != id) {
            TryAlert(bridge_, "grant-" + id, "possible grant tampering: " + id);
            return {"tampered", {}};
        }
        data.Fields().erase("seal");
        if (!CheckSeal(id_, data, grant.Get("seal"))) {
            TryAlert(bridge_, "grant-" + id, "possible grant tampering: " + id);
            return {"tampered", {}};
        }
        Statement revoked(db, "SELECT 1 FROM revocations WHERE grant_id=?");
        revoked.Bind(1, id);
        const auto status = data.Get("status").String();
        if (status == "revoked" || revoked.Row())
            return {"revoked", {}};
        if (status != "active")
            return {"not_active", {}};
        if (data.Get("agent_id").String() != agent)
            return {"wrong_agent", {}};
        if (data.Get("action").String() != policy_.Canonical(action))
            return {"wrong_action", {}};
        if (now_ < data.Get("not_before").Number())
            return {"not_yet_valid", {}};
        if (now_ >= data.Get("expires_at").Number())
            return {"expired", {}};
        const auto &conditions = data.Get("conditions");
        if (!conditions.IsArray() ||
            !std::all_of(conditions.Items().begin(), conditions.Items().end(),
                         [&](const auto &cond) { return CompareCondition(cond, facts); }))
            return {"conditions_failed", {}};
        Statement uses(db, "SELECT count(*) FROM grant_uses WHERE grant_id=? AND (state='consumed' OR "
                           "(state='reserved' AND expires_at>?))");
        uses.Bind(1, id);
        uses.BindDouble(2, now_);
        if (!uses.Row() || uses.Int(0) >= data.Get("max_uses").Int())
            return {"exhausted", {}};
        return {{}, data.Get("mode").String()};
    }
    Decision Choose(const Database &db, std::string_view auth, const Json &agent,
                    const std::string &action, const Json &grant_id) const {
        const auto who = agent.Get("agent_id").String();
        std::optional<Json> grants;
        auto all = [&]() -> const Json & {
            if (!grants)
                grants = RegistryFile(id_, "grants.json", "grants");
            return *grants;
        };
        GrantInspector check = [&](const std::string &gid) {
            return CheckGrant(db, gid, all().Get(gid), who, action, Obj{});
        };
        AutoGrant auto_match = [&] {
            std::set<std::pair<int64_t, std::string>> hits;
            for (const auto &item : all().Fields()) {
                if (!IsValidGrantId(item.first) || !item.second.Get("auto_match").Bool())
                    continue;
                const auto answer = check(item.first);
                if (answer.reason.empty())
                    hits.emplace(item.second.Get("expires_at").Int(), item.first);
            }
            return hits.empty() ? std::string{} : hits.begin()->second;
        };
        return Decide(policy_, auth, agent, action, grant_id, check, auto_match);
    }

    struct Intent {
        std::string req, route, result, env_hash, verdict_hash, target_hash, digest;
        bool has_envelope = false;
    };
    struct ScanResult {
        RecoveryReport report;
        bool blocked_current = false;
    };

    ScanResult Scan(const Database &db, const std::string &current = {}) const {
        ScanResult scan;
        std::vector<Intent> intents;
        {
            Statement rows(
                db, "SELECT req_id,target_dir,result_json,has_envelope,envelope_sha256,verdict_sha256,"
                    "target_sha256,digest FROM delivery_intents WHERE state='staged' ORDER BY "
                    "created_at,req_id");
            while (rows.Row()) {
                intents.push_back({rows.Text(0), rows.Text(1), rows.Text(2), rows.Text(4), rows.Text(5),
                                   rows.Text(6), rows.Text(7), rows.Int(3) != 0});
            }
        }
        for (const auto &item : intents) {
            try {
                Publish(db, item, true);
                ++scan.report.recovered;
            } catch (const std::exception &) {
                ++scan.report.blocked;
                scan.blocked_current |= item.req == current;
                TryAlert(bridge_, item.req, "delivery recovery blocked; staged files need inspection");
            }
        }

        // Adopt records written by the existing Python bridge before an upgrade.
        struct OldRow {
            std::string req, route, digest;
        };
        std::vector<OldRow> legacy;
        {
            Statement rows(
                db, "SELECT req_id,substr(route,8),digest FROM seen WHERE route IN "
                    "('staged:inbox','staged:pending') "
                    "AND NOT EXISTS (SELECT 1 FROM delivery_intents d WHERE d.req_id=seen.req_id)");
            while (rows.Row())
                legacy.push_back({rows.Text(0), rows.Text(1), rows.Text(2)});
        }
        for (const auto &[req, route, digest] : legacy) {
            try {
                if (!IsValidReqId(req))
                    throw IdentityError("corrupt_intent");
                const auto staged = LegacyStage(req, route);
                const auto verdict = ReadFile(Artifact(req, "verdicts"), kRegistryLimit);
                const auto raw = ReadFile(Artifact(req, "envelopes"), policy_.max_envelope_bytes);
                const auto packet = ParseEnvelope(raw, req);
                const auto raw_hash = Sha256Hex(raw);
                const auto signed_hash = packet.kind == EnvelopeKind::kV3
                                             ? Sha256Hex(packet.outer.Get("signed").String())
                                             : raw_hash;
                if (!ConstantTimeEquals(signed_hash, digest))
                    throw IdentityError("corrupt_intent");
                if (fs::exists(staged) || fs::exists(Artifact(req, route))) {
                    const auto worker =
                        ReadFile(fs::exists(staged) ? staged : Artifact(req, route), kRegistryLimit);
                    const auto row = ParseJsonStrict(verdict).Take();
                    if (row.Get("route").String() != route || row.Get("req_id").String() != req)
                        throw IdentityError("corrupt_intent");
                    Intent intent{
                        req,    route, verdict, raw_hash, Sha256Hex(verdict), Sha256Hex(worker),
                        digest, true};
                    StageCopies(intent, raw, worker);
                    InsertIntent(db, intent, row.Get("agent_id").String());
                    Publish(db, intent, true);
                } else {
                    SyncDir(bridge_ / route).Require();
                    UpdateSeen(db, req, route);
                }
                ++scan.report.recovered;
            } catch (const std::exception &) {
                ++scan.report.blocked;
                scan.blocked_current |= req == current;
                TryAlert(bridge_, req, "legacy delivery recovery blocked; staged files need inspection");
            }
        }
        CleanupOrphans(db);
        return scan;
    }

    Json Route(const Database &db, const fs::path &path, const std::string &req,
               const std::function<void()> &after_commit) const {
        const auto scan = Scan(db, req);
        if (scan.blocked_current)
            return Internal(req);
        std::string raw;
        Envelope envelope{EnvelopeKind::kLegacy, {}};
        try {
            raw = ReadEnvelopeFile(path, policy_.max_envelope_bytes);
            if (auto recovered = ConsumeNotice(db, req, raw))
                return *recovered;
            envelope = ParseEnvelope(raw, req);
        } catch (const IdentityError &e) {
            return Reject(db, ResultRow("rejected", req, "", "failed", e.Code()), raw);
        }
        const auto &outer = envelope.outer;
        if (envelope.kind == EnvelopeKind::kLegacy) {
            const auto &from = outer.Get("from");
            const auto label = Label(from);
            const auto type = LegacyType(outer.Get("type"));
            if (policy_.legacy_unsigned == "reject")
                return Reject(db,
                              ResultRow("rejected", req, label, "legacy_unsigned", "legacy_disabled",
                                        type, nullptr, false, "unsigned_error"),
                              raw);
            if (from.IsString() && Registered(id_, bridge_, Lower(TrimLegacy(from.String()))))
                return Reject(db,
                              ResultRow("rejected", req, label, "legacy_unsigned", "downgrade", type,
                                        nullptr, true, "unsigned_error"),
                              raw);
            auto worker = outer;
            if (worker.Has("type"))
                worker["type"] = type;
            worker["auth"] = Obj{{"verified", false}, {"mode", "legacy_unsigned"}};
            const auto choice = Choose(db, "legacy_unsigned", {}, type, {});
            return Deliver(db, ResultRow("inbox", req, label, "legacy_unsigned", "", type, &choice), raw,
                           worker, Sha256Hex(raw), after_commit);
        }
        if (envelope.kind == EnvelopeKind::kEnroll) {
            Json inner;
            try {
                inner = ParseEnroll(outer, now_, policy_.freshness);
            } catch (const IdentityError &e) {
                return Reject(db,
                              ResultRow("rejected", req, Label(outer.Get("agent_id")), "enroll",
                                        e.Code(), "enroll", nullptr, false, "unsigned_error"),
                              raw);
            }
            return Deliver(
                db, ResultRow("pending", req, inner.Get("agent_id").String(), "enroll", "", "enroll"),
                raw, Obj{{"inner", inner}, {"envelope", outer}}, Sha256Hex(raw), after_commit);
        }
        const auto agent_id = outer.Get("agent_id").String();
        const auto label = Label(outer.Get("agent_id"));
        VerifiedRequest verified;
        Json agent;
        try {
            verified = VerifyRequest(
                outer,
                [&](const std::string &name, const std::string &key_id) {
                    agent = Agent(id_, bridge_, name);
                    return Credential(agent, name, key_id).second;
                },
                now_, policy_.freshness);
        } catch (const IdentityError &e) {
            if (e.Code() == "store_corrupt" || e.Code() == "store_busy")
                throw;
            const bool verified_sender = post_auth.count(e.Code()) != 0;
            const bool alert = impersonation.count(e.Code()) && Registered(id_, bridge_, label);
            return Reject(db,
                          ResultRow("rejected", req, label, verified_sender ? "verified" : "failed",
                                    e.Code(), "", nullptr, alert,
                                    verified_sender ? "signed_error" : "none"),
                          raw);
        }
        const auto raw_type = verified.inner.Get("type").String();
        const auto type = CurrentType(raw_type);
        return Deliver(
            db, ResultRow("inbox", req, agent_id, "verified", "", type), raw,
            WorkerRequest(verified, agent.Get("tier")), verified.digest, after_commit, raw_type,
            [&] { return Choose(db, "verified", agent, type, verified.inner.Get("grant_id")); });
    }

    Json Internal(const std::string &req) const {
        const auto row = ResultRow("rejected", req, "", "failed", "internal", "", nullptr, true);
        TryAlert(bridge_, req, "internal error while routing a request");
        Audit(id_, row, now_);
        return row;
    }

  private:
    fs::path Artifact(const std::string &req, const std::string &dir) const {
        return bridge_ / dir / (req + ".json");
    }
    fs::path Stage(const std::string &req, const char *ext) const {
        return bridge_ / ".staging" / (req + ext);
    }
    fs::path LegacyStage(const std::string &req, const std::string &dir) const {
        return bridge_ / dir / ("." + req + ".route");
    }
    static void UpdateSeen(const Database &db, const std::string &req, const std::string &route) {
        Statement update(db, "UPDATE seen SET route=? WHERE req_id=?");
        update.Bind(1, route);
        update.Bind(2, req);
        update.Run();
    }
    std::string Checked(const fs::path &path, const std::string &digest, size_t limit) const {
        if (!fs::is_regular_file(fs::symlink_status(path)))
            throw IdentityError("corrupt_intent");
        auto raw = ReadFile(path, limit);
        if (!ConstantTimeEquals(Sha256Hex(raw), digest))
            throw IdentityError("corrupt_intent");
        return raw;
    }
    void Restore(const fs::path &to, const std::string &verified) const {
        if (fs::is_regular_file(fs::symlink_status(to)) &&
            ReadFile(to, verified.size() + 8192) == verified)
            return;
        WriteFileAtomic(to, verified, true).Require();
    }
    void StageCopies(const Intent &item, const std::string &raw, const std::string &worker) const {
        WriteFileAtomic(Stage(item.req, ".env"), raw, true).Require();
        WriteFileAtomic(Stage(item.req, ".verdict"), item.result, true).Require();
        WriteFileAtomic(Stage(item.req, ".target"), worker, true).Require();
    }
    void InsertIntent(const Database &db, const Intent &item, const std::string &agent) const {
        Statement insert(
            db, "INSERT INTO delivery_intents(req_id,agent_id,digest,route,result_json,target_dir,"
                "has_envelope,created_at,state,envelope_sha256,verdict_sha256,target_sha256)"
                " VALUES(?,?,?,?,?,?,?,?,'staged',?,?,?)");
        insert.Bind(1, item.req);
        insert.Bind(2, agent);
        insert.Bind(3, item.digest);
        insert.Bind(4, item.route);
        insert.Bind(5, item.result);
        insert.Bind(6, item.route);
        insert.Bind(7, static_cast<int64_t>(item.has_envelope));
        insert.BindDouble(8, now_);
        insert.Bind(9, item.env_hash);
        insert.Bind(10, item.verdict_hash);
        insert.Bind(11, item.target_hash);
        insert.Run();
    }
    std::optional<Json> ConsumeNotice(const Database &db, const std::string &req,
                                      const std::string &raw) const {
        std::string saved, route, digest;
        {
            Statement notice(
                db, "SELECT result_json,target_dir,envelope_sha256,digest FROM delivery_intents "
                    "WHERE req_id=? AND state='committed' AND notice_pending=1");
            notice.Bind(1, req);
            if (!notice.Row() || !ConstantTimeEquals(Sha256Hex(raw), notice.Text(2)))
                return std::nullopt;
            saved = notice.Text(0);
            route = notice.Text(1);
            digest = notice.Text(3);
        }
        if (route != "inbox" && route != "pending" && route != "rejected")
            throw IdentityError("corrupt_intent");
        auto result = ParseJsonStrict(saved).Take();
        if (result.Get("route").String() != route || result.Get("req_id").String() != req)
            throw IdentityError("corrupt_intent");
        Statement used(db, "UPDATE delivery_intents SET notice_pending=0 WHERE req_id=?");
        used.Bind(1, req);
        used.Run();
        if (!fs::is_regular_file(fs::symlink_status(Artifact(req, route))))
            return std::nullopt;
        Audit(id_, result, now_, digest);
        return result;
    }
    void Publish(const Database &db, const Intent &item, bool recovered = false) const {
        if (!IsValidReqId(item.req) ||
            (item.route != "inbox" && item.route != "pending" && item.route != "rejected") ||
            (item.route == "rejected") == item.has_envelope)
            throw IdentityError("corrupt_intent");
        std::string seen_route;
        {
            Statement seen(db, "SELECT route,digest FROM seen WHERE req_id=?");
            seen.Bind(1, item.req);
            if (!seen.Row() || !ConstantTimeEquals(item.digest, seen.Text(1)))
                throw IdentityError("corrupt_intent");
            seen_route = seen.Text(0);
        }
        if (seen_route != item.route && seen_route != "staged:" + item.route)
            throw IdentityError("corrupt_intent");
        const auto raw = Checked(Stage(item.req, ".env"), item.env_hash, policy_.max_envelope_bytes);
        const auto verdict = Checked(Stage(item.req, ".verdict"), item.verdict_hash, kRegistryLimit);
        Checked(Stage(item.req, ".target"), item.target_hash, kRegistryLimit);
        if (verdict != item.result)
            throw IdentityError("corrupt_intent");

        const auto compatible = LegacyStage(item.req, item.route);
        const auto target = Artifact(item.req, item.route);
        bool published = false;
        if (seen_route != "staged:" + item.route) {
            // A Python rollback can complete the handoff under inbound.lock.
        } else if (fs::exists(compatible)) {
            Checked(compatible, item.target_hash, kRegistryLimit);
            if (item.has_envelope)
                Restore(Artifact(item.req, "envelopes"), raw);
            Restore(Artifact(item.req, "verdicts"), verdict);
            MoveDurable(compatible, target).Require();
            published = true;
        } else {
            // The private rename source was durable before COMMIT. After it is
            // consumed, the queue file may already be in a worker's hands.
            if (fs::exists(target)) {
                Checked(target, item.target_hash, kRegistryLimit);
                published = true;
            }
            SyncDir(target.parent_path()).Require();
        }
        {
            Transaction mark(db);
            UpdateSeen(db, item.req, item.route);
            Statement update(
                db, "UPDATE delivery_intents SET state='committed',notice_pending=? WHERE req_id=?");
            update.Bind(1, static_cast<int64_t>(recovered && published));
            update.Bind(2, item.req);
            update.Run();
            mark.Commit();
        }
        for (auto ext : {".env", ".verdict", ".target"}) {
            std::error_code ignored;
            fs::remove(Stage(item.req, ext), ignored);
        }
    }
    void CleanupOrphans(const Database &db) const {
        const auto threshold = fs::file_time_type::clock::now() - std::chrono::hours(1);
        std::error_code ec;
        for (const auto &file : fs::directory_iterator(bridge_ / ".staging", ec)) {
            auto name = file.path().filename().u8string();
            auto prefix = name.substr(0, name.find('.'));
            if (!IsValidReqId(prefix) || !file.is_regular_file(ec) ||
                file.last_write_time(ec) > threshold || ec)
                continue;
            Statement staged(db, "SELECT 1 FROM delivery_intents WHERE req_id=? AND state='staged'");
            staged.Bind(1, prefix);
            if (!staged.Row())
                fs::remove(file.path(), ec);
        }
    }
    void Prune(const Database &db) const {
        const auto marker = id_ / ".prune";
        std::error_code ec;
        const auto previous = fs::last_write_time(marker, ec);
        if (!ec && fs::file_time_type::clock::now() - previous < std::chrono::hours(1))
            return;
        {
            Transaction prune(db);
            auto cutoff = now_ - static_cast<double>(policy_.seen_retention_s);
            Statement forget(db, "DELETE FROM seen WHERE first_seen<? AND route NOT LIKE 'staged:%'");
            forget.BindDouble(1, cutoff);
            forget.Run();
            Statement old(db, "DELETE FROM delivery_intents WHERE created_at<? AND state='committed'");
            old.BindDouble(1, cutoff);
            old.Run();
            Statement enroll(db, "DELETE FROM enroll_log WHERE at<=?");
            enroll.BindDouble(1, now_ - 3600);
            enroll.Run();
            prune.Commit();
        }
        WriteFileAtomic(marker, "", true).Require();
    }
    Json Reject(const Database &db, const Json &row, const std::string &raw,
                const std::string &digest = {}) const {
        const auto req = row.Get("req_id").String();
        WriteFileAtomic(Artifact(req, "rejected"), raw, true).Require();
        Statement existing(db, "SELECT route FROM seen WHERE req_id=?");
        existing.Bind(1, req);
        // Keep the canonical verdict of an already delivered work item.
        if (!existing.Row() || existing.Text(0) == "rejected")
            WriteFileAtomic(Artifact(req, "verdicts"), row.DumpCanonical(), true).Require();
        if (row.Get("alert").Bool())
            TryAlert(bridge_, req, "request rejected: " + row.Get("code").String());
        Audit(id_, row, now_, digest);
        return row;
    }
    Json Deliver(const Database &db, Json result, const std::string &raw, const Json &worker,
                 const std::string &digest, const std::function<void()> &after_commit,
                 const std::string &raw_type = {}, const std::function<Decision()> &decide = {}) const {
        Prune(db);
        const auto req = result.Get("req_id").String();
        const auto agent = result.Get("agent_id").String();
        const auto auth = result.Get("auth").String();
        const auto type = raw_type.empty() ? result.Get("type").String() : raw_type;
        Intent intent;
        {
            Transaction tx(db);
            bool exists = false, same = false;
            {
                Statement replay(db, "SELECT digest FROM seen WHERE req_id=?");
                replay.Bind(1, req);
                exists = replay.Row();
                same = exists && ConstantTimeEquals(replay.Text(0), digest);
            }
            if (exists) {
                tx.Commit();
                if (same) {
                    auto duplicate = ResultRow("duplicate", req, agent, auth, "", type);
                    Audit(id_, duplicate, now_, digest);
                    return duplicate;
                }
                return Reject(db,
                              ResultRow("rejected", req, agent, auth, "conflict", type, nullptr, true,
                                        auth == "verified" ? "signed_error" : "unsigned_error"),
                              raw, digest);
            }
            if (decide) {
                auto choice = decide();
                result["decision"] = choice.decision;
                result["reason"] = choice.reason;
                result["grant_id"] = choice.grant_id;
            }
            auto route = result.Get("route").String();
            if (route == "pending") {
                Statement total(db, "SELECT COUNT(*) FROM enroll_log WHERE at>?");
                total.BindDouble(1, now_ - 3600);
                if (total.Row() && total.Int(0) >= policy_.per_hour) {
                    result = ResultRow("rejected", req, agent, "enroll", "enroll_rate_limited", "enroll",
                                       nullptr, false, "unsigned_error");
                    route = "rejected";
                } else {
                    Statement enroll(
                        db, "INSERT OR REPLACE INTO enroll_log(req_id,agent_id,at) VALUES(?,?,?)");
                    enroll.Bind(1, req);
                    enroll.Bind(2, agent);
                    enroll.BindDouble(3, now_);
                    enroll.Run();
                }
            }
            const auto verdict = result.DumpCanonical();
            const auto target = route == "rejected" ? raw : worker.DumpCanonical();
            intent = {req,
                      route,
                      verdict,
                      Sha256Hex(raw),
                      Sha256Hex(verdict),
                      Sha256Hex(target),
                      digest,
                      route != "rejected"};
            StageCopies(intent, raw, target);
            // Make Python's rollback path ready under its own lock and stage
            // naming convention. Only the private .route file may be renamed
            // into the visible queue after the database commit.
            if (intent.has_envelope)
                WriteFileAtomic(Artifact(req, "envelopes"), raw, true).Require();
            WriteFileAtomic(Artifact(req, "verdicts"), verdict, true).Require();
            WriteFileAtomic(LegacyStage(req, route), target, true).Require();
            SyncDir(bridge_).Require();
            Statement seen(
                db, "INSERT INTO seen(req_id,agent_id,digest,first_seen,route) VALUES(?,?,?,?,?)");
            seen.Bind(1, req);
            seen.Bind(2, agent);
            seen.Bind(3, digest);
            seen.BindDouble(4, now_);
            seen.Bind(5, "staged:" + route);
            seen.Run();
            InsertIntent(db, intent, agent);
            tx.Commit();
        }
        if (after_commit)
            after_commit();
        Publish(db, intent);
        Audit(id_, result, now_, digest);
        return result;
    }
    const fs::path &id_;
    const fs::path &bridge_;
    const Policy &policy_;
    double now_;
};
} // namespace

Policy Policy::Load(const fs::path &path) {
    std::string raw;
    try {
        raw = ReadFile(path, kRegistryLimit);
    } catch (const std::exception &) {
        throw IdentityError("policy_unreadable");
    }
    auto parsed = ParseJsonStrict(raw);
    if (!parsed)
        throw IdentityError("policy_unparsable");
    auto policy = FromJson(parsed.Take());
    policy.hash = Sha256Hex(raw);
    return policy;
}
Policy Policy::FromJson(Json raw) {
    CheckKeys(raw,
              {"version", "legacy_unsigned", "freshness", "seen_retention_s", "max_envelope_bytes",
               "delay_window_s", "grant_caps", "enroll_limits", "ask_card_timeout_s", "classes",
               "aliases", "tiers", "unknown_type", "grant_templates"},
              "policy");
    if (raw.Get("version").Int() != 1)
        throw IdentityError("bad_version");
    Policy p;
    p.legacy_unsigned = raw.Get("legacy_unsigned").String();
    if (p.legacy_unsigned != "transition" && p.legacy_unsigned != "reject")
        throw IdentityError("bad_legacy_unsigned");
    const auto &freshness = raw.Get("freshness");
    CheckKeys(freshness, {"max_age_s", "max_future_s"}, "freshness");
    p.freshness = {Positive(freshness.Get("max_age_s"), "bad_freshness"),
                   Positive(freshness.Get("max_future_s"), "bad_freshness")};
    p.seen_retention_s = Positive(raw.Get("seen_retention_s"), "bad_seen_retention");
    if (p.seen_retention_s <= p.freshness.max_age_s)
        throw IdentityError("bad_seen_retention");
    const auto limit = Positive(raw.Get("max_envelope_bytes"), "bad_max_envelope_bytes");
    if (static_cast<uint64_t>(limit) > std::numeric_limits<size_t>::max())
        throw IdentityError("bad_max_envelope_bytes");
    p.max_envelope_bytes = static_cast<size_t>(limit);
    p.delay_s = raw.Get("delay_window_s").Int();
    if (p.delay_s < 10 || p.delay_s > 120)
        throw IdentityError("bad_delay_window");
    const auto &caps = raw.Get("grant_caps");
    CheckKeys(caps, {"max_days", "max_uses"}, "grant_caps");
    for (auto key : {"max_days", "max_uses"})
        Positive(caps.Get(key), "bad_grant_caps");
    const auto &enroll = raw.Get("enroll_limits");
    CheckKeys(enroll, {"per_hour", "card_timeout_s"}, "enroll_limits");
    p.per_hour = Positive(enroll.Get("per_hour"), "bad_enroll_limits");
    Positive(enroll.Get("card_timeout_s"), "bad_enroll_limits");
    Positive(raw.Get("ask_card_timeout_s"), "bad_ask_card_timeout");

    const auto &classified = raw.Get("classes");
    CheckKeys(classified, policy_classes, "classes");
    for (const auto &category : policy_classes) {
        const auto &values = classified.Get(category);
        if (!values.IsArray() || values.Items().empty())
            throw IdentityError("missing_class");
        for (const auto &type : values.Items()) {
            const auto name = type.String();
            if (name.empty())
                throw IdentityError("bad_type_name");
            if (!p.classes.emplace(name, category).second)
                throw IdentityError("type_in_two_classes");
        }
    }
    p.aliases = raw.Get("aliases");
    if (!p.aliases.IsObject())
        throw IdentityError("bad_aliases");
    for (const auto &item : p.aliases.Fields())
        if (!Comment(item.first) && !p.classes.count(item.second.String()))
            throw IdentityError("bad_alias");

    p.tiers = raw.Get("tiers");
    if (!p.tiers.IsObject() || p.tiers.Fields().empty())
        throw IdentityError("bad_tiers");
    for (const auto &entry : p.tiers.Fields()) {
        if (Comment(entry.first))
            continue;
        CheckKeys(entry.second, policy_classes, "tier");
        for (const auto &category : policy_classes)
            if (!rules.count(entry.second.Get(category).String()))
                throw IdentityError("bad_tier_rule");
        if (!RestrictedRule(entry.second.Get("red_line").String()))
            throw IdentityError("bad_tier_rule");
    }
    p.unknown_type = raw.Get("unknown_type").String();
    if (!RestrictedRule(p.unknown_type))
        throw IdentityError("bad_unknown_type");
    const auto &templates = raw.Get("grant_templates");
    if (!templates.IsNull()) {
        if (!templates.IsObject())
            throw IdentityError("bad_grant_templates");
        for (const auto &[name, tmpl] : templates.Fields()) {
            if (Comment(name))
                continue;
            CheckKeys(tmpl, {"conditions", "days", "uses", "mode"}, "bad_grant_template");
            if (tmpl.Has("conditions") && !tmpl.Get("conditions").IsArray())
                throw IdentityError("bad_grant_template");
            for (auto key : {"days", "uses"})
                if (tmpl.Has(key))
                    Positive(tmpl.Get(key), "bad_grant_template");
            const auto mode = tmpl.Get("mode").String();
            if (tmpl.Has("mode") && mode != "allow" && mode != "delay")
                throw IdentityError("bad_grant_template");
        }
    }
    p.hash = Sha256Hex(raw.DumpCanonical());
    return p;
}
std::string Policy::Canonical(std::string action) const {
    action = CurrentType(std::move(action));
    Names visited;
    while (!Comment(action) && aliases.Get(action).IsString() && visited.insert(action).second)
        action = aliases.Get(action).String();
    return action;
}
std::string Policy::Classify(const std::string &action) const {
    auto category = classes.find(Canonical(action));
    return category == classes.end() ? "unknown" : category->second;
}
Decision Decide(const Policy &policy, std::string_view auth, const Json &agent,
                const std::string &action, const Json &grant_id, const GrantInspector &check,
                const AutoGrant &automatic) {
    auto result = [&](std::string verdict, std::string why, Json grant = {}, Json window = {}) {
        return Decision{std::move(verdict), std::move(why), std::move(grant), std::move(window),
                        policy.hash};
    };
    const auto category = policy.Classify(action);
    if (auth == "legacy_unsigned") {
        if (policy.legacy_unsigned == "reject")
            return result("reject", "legacy_disabled");
        const auto legacy = category == "unknown"
                                ? policy.unknown_type
                                : policy.tiers.Get("legacy").Get(category).String(policy.unknown_type);
        if (legacy == "allow")
            return result("allow", "legacy_allowed");
        if (legacy == "reject")
            return result("reject", "class_rejected");
        return result("ask_user", "legacy_requires_ask");
    }
    if (auth != "verified")
        return result("reject",
                      auth.substr(0, 7) == "failed:" ? std::string(auth.substr(7)) : "auth_failed");
    if (agent.Get("status").String() != "active")
        return result("reject", "agent_not_active");
    const auto tier = agent.Get("tier").String();
    const auto rule = category == "unknown"
                          ? policy.unknown_type
                          : policy.tiers.Get(tier).Get(category).String(policy.unknown_type);
    const auto cited = grant_id.String();
    const std::string suffix = !cited.empty() && category != "privileged" ? "+grant_ignored" : "";
    if (rule == "allow")
        return result("allow", "tier_allows" + suffix);
    if (rule == "reject")
        return result("reject", "class_rejected" + suffix);
    if (rule == "ask") {
        const std::string reason = category == "unknown"    ? "unknown_type"
                                   : category == "red_line" ? "red_line"
                                                            : "tier_requires_ask";
        return result("ask_user", reason + suffix);
    }
    const bool explicit_grant = !cited.empty() && category == "privileged";
    const auto matched = explicit_grant                          ? cited
                         : category == "privileged" && automatic ? automatic()
                                                                 : std::string{};
    if (matched.empty() || !check)
        return result("ask_user", "no_grant" + suffix);
    const auto grant = check(matched);
    if (!grant.reason.empty())
        return result("ask_user", "grant_" + grant.reason + suffix);
    if (grant.mode == "delay")
        return result("delay", "grant_delay", matched, policy.delay_s);
    return result("allow_with_grant", explicit_grant ? "grant_ok" : "grant_auto", matched);
}

IdentityStore::IdentityStore(fs::path id, fs::path bridge, Policy policy)
    : id_(std::move(id)), bridge_(std::move(bridge)), policy_(std::move(policy)) {
    RequirePrivateDir(id_);
    EnforcePosixPrivateStore(id_).Require();
    RequirePrivateDir(bridge_);
    for (auto dir :
         {"envelopes", "verdicts", "pending", "rejected", "alerts", "inbox", "processed", ".staging"})
        RequirePrivateDir(bridge_ / dir);
}
IdentityStore IdentityStore::OpenEnvironment() {
    const auto id = Environment("MUSELINK_ID_HOME");
    const auto bridge = Environment("ML_BRIDGE_HOME");
    const auto policy = Environment("MUSELINK_POLICY");
    auto home = Environment("HOME");
    if (home.empty())
        home = Environment("USERPROFILE");
    if (home.empty() && (id.empty() || bridge.empty() || policy.empty()))
        throw IdentityError("environment");
    const auto root = fs::u8path(home);
    return IdentityStore(
        id.empty() ? root / ".config/muselink/identity" : fs::u8path(id),
        bridge.empty() ? root / "workspace/muse-bridge" : fs::u8path(bridge),
        Policy::Load(policy.empty() ? root / ".config/muselink/policy.json" : fs::u8path(policy)));
}
Json IdentityStore::RouteRequest(const fs::path &path, const std::string &req, double now,
                                 const std::function<void()> &after_commit) {
    if (!IsValidReqId(req))
        throw std::invalid_argument("bad_req_id");
    Routes routes(id_, bridge_, policy_, now);
    FileLock lock(id_ / "inbound.lock");
    try {
        RequireLock(lock);
        const auto db = OpenState(id_);
        return routes.Route(db, path, req, after_commit);
    } catch (const IdentityError &e) {
        if (e.Code() == "store_corrupt")
            throw;
        return routes.Internal(req);
    } catch (const std::exception &) {
        return routes.Internal(req);
    }
}
RecoveryReport IdentityStore::RecoverPendingDeliveries(double now) {
    FileLock lock(id_ / "inbound.lock");
    RequireLock(lock);
    const auto db = OpenState(id_);
    return Routes(id_, bridge_, policy_, now).Scan(db).report;
}
Json IdentityStore::SignReply(const fs::path &draft, const fs::path &out) {
    auto inner = ParseJsonStrict(ReadFile(draft, policy_.max_envelope_bytes)).Take();
    const auto req = inner.Get("req_id").String();
    if (!IsValidReqId(req))
        throw std::invalid_argument("bad_req_id");
    FileLock lock(id_ / "inbound.lock");
    RequireLock(lock);
    Json verdict;
    try {
        verdict =
            ParseJsonStrict(ReadFile(bridge_ / "verdicts" / (req + ".json"), kRegistryLimit)).Take();
    } catch (const std::exception &) {
    }
    const auto agent = verdict.Get("agent_id").String();
    if (verdict.Get("auth").String() != "verified" || !IsValidAgentId(agent))
        return Obj{{"ok", false}, {"reason", "not_verified"}};
    inner["agent_id"] = agent;
    inner["reply_protocol"] = 3;
    const auto entry = Agent(id_, bridge_, agent);
    const auto [key_id, key] = Credential(entry, agent, std::nullopt);
    Json reply;
    try {
        reply = SignReplyEnvelope(agent, key_id, key, inner);
    } catch (const IdentityError &e) {
        if (e.Code() == "bad_inner")
            throw std::invalid_argument("bad reply draft");
        throw;
    }
    WriteFileAtomic(out, reply.DumpCanonical(), true).Require();
    return Obj{{"ok", true}, {"req_id", req}, {"seq", inner.Get("seq")}};
}
} // namespace muselink::identity
