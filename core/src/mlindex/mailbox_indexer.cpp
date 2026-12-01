#include "muselink/mlindex/mailbox_indexer.h"
#include "muselink/common/crypto.h"
#include "muselink/identity/router_store.h"
#include <algorithm>
#include <array>
#include <chrono>
#include <ctime>
#include <limits>
#include <set>
#include <thread>
#include <tuple>
#ifdef _WIN32
#include <windows.h>
#else
#include <cerrno>
#include <sys/stat.h>
#endif

namespace muselink::mlindex {
namespace {
using sqlite::Database;
using sqlite::Statement;
using sqlite::Transaction;
using std::chrono::steady_clock;
constexpr auto kRecordLimit = 16U * 1024 * 1024;
constexpr auto kReadonly = SQLITE_OPEN_READONLY | SQLITE_OPEN_NOMUTEX;
constexpr std::array<const char *, 10> mailbox_dirs{
    "sent", "inbox", "claimed", "pending", "done", "rejected", "outbox", "archive", "quarantine", "ack"};
enum class Kind { request, reply, ack };
struct Stamp {
    int64_t size, mtime_ns;
    bool operator==(const Stamp &other) const {
        return size == other.size && mtime_ns == other.mtime_ns;
    }
};
struct Source {
    fs::path path;
    std::string dir, name, req;
    Kind kind;
    int seq = 0;
    Stamp stamp{};
};
struct Record {
    Source source;
    std::string hash, error, agent, sender, type, status, text, created, replied, auth;
    Json version, ts, reply_protocol, explicit_thread, reply_to, client;
    Json payload = Obj{};
    bool final = false;
};
bool Ends(std::string_view s, std::string_view suffix) {
    return s.size() >= suffix.size() && s.substr(s.size() - suffix.size()) == suffix;
}
bool Starts(std::string_view s, std::string_view prefix) { return s.substr(0, prefix.size()) == prefix; }
std::string Lower(std::string text) {
    for (auto &c : text)
        if (c >= 'A' && c <= 'Z')
            c = static_cast<char>(c + 32);
    return text;
}
std::string Trim(std::string text) {
    const auto first = text.find_first_not_of(" \t\r\n\f\v");
    return first == text.npos ? ""
                              : text.substr(first, text.find_last_not_of(" \t\r\n\f\v") - first + 1);
}
bool Digit(char c) { return c >= '0' && c <= '9'; }
int Digits(std::string_view s) {
    if (s.empty())
        return -1;
    int value = 0;
    for (auto c : s) {
        if (!Digit(c))
            return -1;
        value = value * 10 + (c - '0');
    }
    return value;
}
const char *KindName(Kind k) {
    return k == Kind::request ? "request" : k == Kind::reply ? "reply" : "ack";
}

std::optional<Stamp> ReadStamp(const fs::path &path) {
#ifdef _WIN32
    WIN32_FILE_ATTRIBUTE_DATA attr{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &attr)) {
        const auto error = GetLastError();
        if (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND)
            return std::nullopt;
        throw std::runtime_error("source metadata unavailable");
    }
    if (attr.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT))
        return std::nullopt;
    const auto bytes = (static_cast<uint64_t>(attr.nFileSizeHigh) << 32) | attr.nFileSizeLow;
    const auto ticks = (static_cast<uint64_t>(attr.ftLastWriteTime.dwHighDateTime) << 32) |
                       attr.ftLastWriteTime.dwLowDateTime;
    constexpr uint64_t unix_base = 116444736000000000ULL;
    const auto max = static_cast<uint64_t>(std::numeric_limits<int64_t>::max());
    const auto delta = ticks >= unix_base ? ticks - unix_base : unix_base - ticks;
    if (delta > max / 100 || bytes > max)
        throw std::runtime_error("source metadata out of range");
    return Stamp{static_cast<int64_t>(bytes),
                 static_cast<int64_t>(delta * 100) * (ticks >= unix_base ? 1 : -1)};
#else
    struct stat st {};
    if (lstat(path.c_str(), &st)) {
        if (errno == ENOENT || errno == ENOTDIR)
            return std::nullopt;
        throw std::runtime_error("source metadata unavailable");
    }
    if (!S_ISREG(st.st_mode))
        return std::nullopt;
    if (st.st_mtim.tv_sec > std::numeric_limits<int64_t>::max() / 1000000000 - 1 ||
        st.st_mtim.tv_sec < std::numeric_limits<int64_t>::min() / 1000000000)
        throw std::runtime_error("source timestamp out of range");
    return Stamp{st.st_size, static_cast<int64_t>(st.st_mtim.tv_sec) * 1000000000 + st.st_mtim.tv_nsec};
#endif
}
std::optional<Source> Describe(const fs::path &path, const std::string &dir) {
    const auto name = path.filename().u8string();
    std::string req;
    Kind kind;
    if (Ends(name, ".reply.json")) {
        kind = Kind::reply;
        req = name.substr(0, name.size() - 11);
    } else if (Ends(name, ".ack")) {
        kind = Kind::ack;
        req = name.substr(0, name.size() - 4);
    } else if (Ends(name, ".json")) {
        kind = Kind::request;
        req = name.substr(0, name.size() - 5);
    } else
        return std::nullopt;
    int seq = 0;
    if (kind != Kind::request && req.size() > 4 && req[req.size() - 4] == '.') {
        const auto numbered = Digits(std::string_view(req).substr(req.size() - 3));
        if (numbered >= 0) {
            seq = numbered;
            req.resize(req.size() - 4);
        }
    }
    if (req.empty())
        return std::nullopt;
    const auto stamp = ReadStamp(path);
    if (!stamp)
        return std::nullopt;
    return Source{path, dir, name, req, kind, seq, *stamp};
}
std::map<std::string, Source> ListSources(const fs::path &root) {
    if (!fs::is_directory(root))
        throw std::runtime_error("mailbox unavailable");
    std::map<std::string, Source> list;
    for (auto dir : mailbox_dirs) {
        auto path = root / dir;
        std::error_code ec;
        const auto status = fs::symlink_status(path, ec);
        if (status.type() == fs::file_type::not_found)
            continue;
        if (ec || !fs::is_directory(status))
            throw std::runtime_error("mailbox directory unavailable: " + std::string(dir));
        for (const auto &entry : fs::directory_iterator(path))
            if (auto file = Describe(entry.path(), dir))
                list.emplace(file->path.u8string(), std::move(*file));
    }
    return list;
}

std::optional<Record> ParseSource(const Source &src) {
    Record r;
    r.source = src;
    if (src.stamp.size > kRecordLimit) {
        r.error = "oversize";
        return r;
    }
    std::string bytes;
    try {
        bytes = ReadFile(src.path, kRecordLimit);
    } catch (const std::exception &) {
        const auto current = ReadStamp(src.path);
        if (!current || !(*current == src.stamp))
            return std::nullopt;
        throw;
    }
    const auto after = ReadStamp(src.path);
    if (!after || !(*after == src.stamp) || bytes.size() != static_cast<size_t>(src.stamp.size))
        return std::nullopt;
    r.hash = Sha256Hex(bytes);
    if (src.kind == Kind::ack) {
        if (Starts(bytes, "\xef\xbb\xbf"))
            bytes.erase(0, 3);
        try {
            Utf8Length(bytes);
            r.text = Trim(std::move(bytes));
        } catch (const std::exception &) {
            r.error = "utf-8";
        }
        return r;
    }
    auto parsed = ParseJsonStrict(bytes);
    if (!parsed || !parsed.value->IsObject()) {
        r.error = "json: invalid object";
        return r;
    }
    auto outer = parsed.Take();
    Json inner = outer;
    if (outer.Get("v").Int() == 3) {
        r.version = 3;
        r.auth = outer.Get("auth").IsNull() ? "enroll" : "signed_v3";
        auto payload = ParseJsonStrict(outer.Get("signed").String());
        if (!payload || !payload.value->IsObject()) {
            r.error = "v3: invalid signed object";
            return r;
        }
        inner = payload.Take();
    } else {
        r.version = outer.Get("v").Int(src.kind == Kind::request
                                           ? (outer.Get("reply_protocol").Int() == 2 ? 2 : 1)
                                           : (outer.Has("seq") || outer.Has("final") ? 2 : 1));
        r.auth = outer.Get("auth").Get("verified").Bool() ? "verified" : "legacy_unsigned";
        // The VM's pending format preserves an outer envelope beside the inner object.
        if (src.kind == Kind::request && src.dir == "pending" && outer.Get("inner").IsObject()) {
            inner = outer.Get("inner");
            r.auth = "enroll";
            r.version = 3;
        }
    }
    if (inner.Get("req_id").String(src.req) != src.req)
        r.error = "req_id: file name and content disagree";
    r.text = inner.Get("text").String();
    if (inner.Get("payload").IsObject())
        r.payload = inner.Get("payload");
    r.agent = inner.Get("agent_id").String();
    if (r.agent.empty())
        r.agent = outer.Get("agent_id").String();
    if (inner.Get("reply_protocol").IsInt())
        r.reply_protocol = inner.Get("reply_protocol");
    if (inner.Get("ts").IsInt())
        r.ts = inner.Get("ts");
    if (src.kind == Kind::request) {
        r.sender = outer.Get("from").String();
        if (r.agent.empty())
            r.agent = r.sender;
        if (r.sender.empty())
            r.sender = r.agent;
        r.type = inner.Get("type").String();
        r.created = inner.Get("created_at").String();
        if (inner.Get("thread_id").IsString())
            r.explicit_thread = inner.Get("thread_id");
        if (inner.Get("reply_to").IsString())
            r.reply_to = inner.Get("reply_to");
        if (inner.Get("client").IsObject())
            r.client = inner.Get("client");
    } else {
        const auto seq = inner.Get("seq").Int(outer.Get("seq").Int());
        if (seq != src.seq && r.error.empty())
            r.error = "seq: file name and content disagree";
        r.replied = inner.Get("replied_at").String();
        r.sender = inner.Get("from").String("muse");
        r.status = inner.Get("status").String();
        const auto status = Lower(Trim(r.status));
        const bool explicit_final = inner.Has("final") || outer.Has("final");
        const auto &final_value = inner.Has("final") ? inner.Get("final") : outer.Get("final");
        if (explicit_final && !final_value.IsBool() && r.error.empty())
            r.error = "final: expected boolean";
        r.final = explicit_final ? final_value.Bool() : !status.empty() && status != "info";
    }
    return r;
}
Json RecordJson(const Record &r) {
    const auto &f = r.source;
    return Obj{{"path", f.path.u8string()},
               {"dir", f.dir},
               {"name", f.name},
               {"size", f.stamp.size},
               {"mtime_ns", f.stamp.mtime_ns},
               {"sha256", r.hash},
               {"kind", KindName(f.kind)},
               {"parse_error", r.error.empty() ? Json() : Json(r.error)},
               {"req_id", f.req},
               {"seq", f.kind == Kind::request ? Json() : Json(f.seq)},
               {"role", f.kind == Kind::request ? Json("agent")
                        : f.kind == Kind::reply ? Json("muse")
                                                : Json()},
               {"v", r.version},
               {"type", r.type},
               {"status", r.status},
               {"final", r.final},
               {"text", r.text},
               {"payload", r.payload},
               {"created_at", r.created},
               {"replied_at", r.replied},
               {"agent", r.agent},
               {"from", r.sender},
               {"thread_id", r.explicit_thread},
               {"reply_to", r.reply_to},
               {"reply_protocol", r.reply_protocol},
               {"client", r.client},
               {"ts", r.ts},
               {"auth_mode", r.auth}};
}
Record ReadRecord(const std::string &raw) {
    auto v = ParseJsonStrict(raw).Take();
    const auto label = v.Get("kind").String();
    Record r;
    r.source = {fs::u8path(v.Get("path").String()),
                v.Get("dir").String(),
                v.Get("name").String(),
                v.Get("req_id").String(),
                label == "request" ? Kind::request
                : label == "reply" ? Kind::reply
                                   : Kind::ack,
                static_cast<int>(v.Get("seq").Int()),
                {v.Get("size").Int(), v.Get("mtime_ns").Int()}};
    if (!v.IsObject() || r.source.req.empty())
        throw std::runtime_error("invalid index record");
    r.hash = v.Get("sha256").String();
    r.error = v.Get("parse_error").String();
    r.agent = v.Get("agent").String();
    r.sender = v.Get("from").String();
    r.type = v.Get("type").String();
    r.status = v.Get("status").String();
    r.text = v.Get("text").String();
    r.created = v.Get("created_at").String();
    r.replied = v.Get("replied_at").String();
    r.auth = v.Get("auth_mode").String();
    r.version = v.Get("v");
    r.ts = v.Get("ts");
    r.reply_protocol = v.Get("reply_protocol");
    r.explicit_thread = v.Get("thread_id");
    r.reply_to = v.Get("reply_to");
    r.client = v.Get("client");
    if (v.Get("payload").IsObject())
        r.payload = v.Get("payload");
    r.final = v.Get("final").Bool();
    return r;
}

bool Leap(int year) { return year % 4 == 0 && (year % 100 != 0 || year % 400 == 0); }
double ParseTime(std::string_view t) {
    if (t.size() < 10 || t[4] != '-' || t[7] != '-')
        return 0;
    const auto y = Digits(t.substr(0, 4)), m = Digits(t.substr(5, 2)), d = Digits(t.substr(8, 2));
    constexpr std::array<int, 13> start{0, 0, 31, 59, 90, 120, 151, 181, 212, 243, 273, 304, 334};
    constexpr std::array<int, 13> days{0, 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (y <= 0 || m <= 0 || m > 12 || d <= 0 || d > days[static_cast<size_t>(m)] + (m == 2 && Leap(y)))
        return 0;
    int h = 0, min = 0, sec = 0;
    size_t pos = 10;
    if (t.size() > 10) {
        if (t.size() < 19 || (t[10] != 'T' && t[10] != 't' && t[10] != ' ') || t[13] != ':' ||
            t[16] != ':')
            return 0;
        h = Digits(t.substr(11, 2));
        min = Digits(t.substr(14, 2));
        sec = Digits(t.substr(17, 2));
        pos = 19;
        if (h < 0 || h > 23 || min < 0 || min > 59 || sec < 0 || sec > 59)
            return 0;
    }
    double fraction = 0;
    if (pos < t.size() && (t[pos] == '.' || t[pos] == ',')) {
        ++pos;
        if (pos == t.size() || !Digit(t[pos]))
            return 0;
        for (double weight = 0.1; pos < t.size() && Digit(t[pos]); weight *= 0.1, ++pos)
            fraction += static_cast<double>(t[pos] - '0') * weight;
    }
    int offset = 0;
    auto zone = t.substr(pos);
    if (!zone.empty() && zone != "Z" && zone != "z") {
        if (zone[0] != '+' && zone[0] != '-')
            return 0;
        if (zone.size() != 3 && zone.size() != 5 && (zone.size() != 6 || zone[3] != ':'))
            return 0;
        auto hours = Digits(zone.substr(1, 2));
        auto minutes = zone.size() == 3 ? 0 : Digits(zone.substr(zone.size() - 2));
        if (hours < 0 || hours > 23 || minutes < 0 || minutes > 59)
            return 0;
        offset = (hours * 60 + minutes) * 60 * (zone[0] == '+' ? 1 : -1);
    }
    const int prev = y - 1;
    const auto absolute_days = 365 * prev + prev / 4 - prev / 100 + prev / 400 +
                               start[static_cast<size_t>(m)] + (m > 2 && Leap(y)) + d - 1;
    return static_cast<double>(absolute_days - 719162) * 86400 + h * 3600 + min * 60 + sec - offset +
           fraction;
}
double SortTime(const Record &r) {
    const auto ts = ParseTime(r.source.kind == Kind::request ? r.created : r.replied);
    return ts != 0 ? ts : r.ts.Number();
}
int64_t WholeTime(double value) {
    if (value >= static_cast<double>(std::numeric_limits<int64_t>::max()) ||
        value < static_cast<double>(std::numeric_limits<int64_t>::min()))
        return 0;
    return static_cast<int64_t>(value);
}
std::string TimeText(const Record &r) {
    const auto &text = r.source.kind == Kind::request ? r.created : r.replied;
    if (!text.empty() || !r.ts.IsInt())
        return text;
    auto secs = static_cast<std::time_t>(r.ts.Int());
    std::tm tm{};
#ifdef _WIN32
    if (gmtime_s(&tm, &secs))
        return {};
#else
    if (!gmtime_r(&secs, &tm))
        return {};
#endif
    char out[40]{};
    if (!std::strftime(out, sizeof(out), "%Y-%m-%dT%H:%M:%S+00:00", &tm))
        return {};
    return out;
}
std::string NormalAgent(const std::string &agent) {
    return Lower(Trim(agent)) == "codex-legion" ? "codex" : agent;
}
bool ThreadId(std::string_view id) {
    constexpr auto chars = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.:/-";
    return !id.empty() && id.size() <= 128 && id.find_first_not_of(chars) == id.npos &&
           id.find_first_not_of("_.:/-") == 0;
}
std::string SourceHint(std::string_view id) {
    const auto end = id.find('_');
    auto prefix = id.substr(0, end);
    if (prefix.empty() ||
        prefix.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-") !=
            prefix.npos)
        return {};
    return NormalAgent(std::string(prefix));
}
std::string MessageKey(const Record &r) {
    if (r.source.kind == Kind::request)
        return r.source.req;
    auto digit = std::to_string(r.source.seq);
    return r.source.req + "#" + std::string(3 - std::min<size_t>(3, digit.size()), '0') + digit;
}
std::string MessageId(const Record &r) {
    return r.source.kind == Kind::request ? r.source.req
                                          : r.source.req + "#" + std::to_string(r.source.seq);
}
std::string Trust(const Record &r) {
    if (r.source.kind != Kind::reply)
        return {};
    if (r.source.dir == "archive")
        return "read";
    if (r.source.dir == "outbox")
        return "unread_unverified";
    if (r.source.dir == "quarantine")
        return "rejected_by_client";
    return {};
}
int Priority(const Record &r) {
    const auto &dir = r.source.dir;
    if (r.source.kind == Kind::request) {
        for (size_t i = 0; i < 6; ++i)
            if (dir == mailbox_dirs[i])
                return static_cast<int>(i);
    } else {
        if (dir == "archive")
            return 0;
        if (dir == "outbox")
            return 1;
        if (dir == "quarantine")
            return 2;
    }
    return 99;
}
bool Prefer(const Record &a, const Record &b) {
    return std::make_tuple(!a.error.empty(), Priority(a), a.source.path) <
           std::make_tuple(!b.error.empty(), Priority(b), b.source.path);
}
bool ReplyLater(const Record &a, const Record &b) {
    return std::make_tuple(a.source.seq, SortTime(a), a.source.path) >
           std::make_tuple(b.source.seq, SortTime(b), b.source.path);
}
struct Group {
    explicit Group(const std::vector<Record> &records) {
        std::set<std::string> dirs;
        for (const auto &r : records) {
            const auto &file = r.source;
            if (file.kind == Kind::request) {
                dirs.insert(file.dir);
                if (!request || Prefer(r, *request))
                    request = &r;
            } else if (file.kind == Kind::reply) {
                auto &prior = replies[file.seq];
                if (!prior || Prefer(r, *prior))
                    prior = &r;
            } else if (r.error.empty())
                ack = true;
        }
        const Record *latest = nullptr;
        bool archive_final = false, outbox_final = false, interim = false;
        for (const auto &[seq, reply] : replies) {
            (void)seq;
            if (!reply->error.empty() || reply->source.dir == "quarantine")
                continue;
            if (!latest || ReplyLater(*reply, *latest))
                latest = reply;
            if (!reply->final) {
                interim = true;
                continue;
            }
            if (!final || ReplyLater(*reply, *final))
                final = reply;
            archive_final |= reply->source.dir == "archive";
            outbox_final |= reply->source.dir == "outbox";
        }
        const auto latest_status = latest ? Lower(Trim(latest->status)) : "";
        const bool pending = dirs.count("pending") && request && request->type == "enroll";
        final_read = archive_final || dirs.count("done");
        if (dirs.count("rejected"))
            state = "rejected";
        else if (final_read)
            state = "final_read";
        else if (latest_status == "needs-user" || latest_status == "needs_user" || (pending && !final))
            state = "needs_user";
        else if (outbox_final)
            state = "replied";
        else if (ack || interim)
            state = "acked";
        else if (dirs.count("claimed") || dirs.count("pending"))
            state = "claimed";
        else
            state = "delivered";
        if (request) {
            agent = NormalAgent(request->agent.empty() ? request->sender : request->agent);
            if (agent.empty())
                agent = "unknown";
            const auto explicit_id = request->explicit_thread.String();
            if (ThreadId(explicit_id)) {
                const auto prefix = agent + "/";
                thread = Starts(explicit_id, prefix) ? explicit_id : prefix + explicit_id;
                topic = thread.substr(prefix.size());
            } else {
                topic = Starts(request->type, "publish-") ? "release"
                        : request->type == "enroll"       ? "enroll"
                                                          : "chat";
                thread = agent + "/" + topic;
            }
        } else {
            topic = "unarchived";
            thread = "orphan/unarchived";
        }
    }
    const Record *request = nullptr;
    const Record *final = nullptr;
    std::map<int, const Record *> replies;
    std::string state, agent, thread, topic;
    bool ack = false, final_read = false;
};

void OpenWal(const Database &db) {
    Statement mode(db, "PRAGMA journal_mode=WAL");
    if (!mode.Row() || mode.Text(0) != "wal")
        throw std::runtime_error("WAL unavailable");
    db.Exec("PRAGMA synchronous=NORMAL");
}
void CreateSchema(const Database &db) {
    // Retain the schema v2 columns that the existing Python mailbox uses.
    // It joins the trigram table by rowid and indexes the legacy text column.
    db.Exec(R"SQL(
        CREATE TABLE meta(key TEXT PRIMARY KEY,value TEXT NOT NULL);
        CREATE TABLE files (
            path TEXT PRIMARY KEY, dir TEXT NOT NULL, name TEXT NOT NULL, kind TEXT NOT NULL,
            size INTEGER NOT NULL, mtime_ns INTEGER NOT NULL, sha256 TEXT NOT NULL, parse_error TEXT,
            record_json TEXT NOT NULL, req_id TEXT NOT NULL DEFAULT '');
        CREATE INDEX files_req ON files(req_id);
        CREATE TABLE threads (
            id TEXT PRIMARY KEY, title TEXT NOT NULL, participants TEXT NOT NULL, status TEXT NOT NULL,
            last_activity TEXT NOT NULL, last_ts REAL NOT NULL, unread INTEGER NOT NULL,
            snippet TEXT NOT NULL, message_count INTEGER NOT NULL, thread_id TEXT UNIQUE,
            agent_id TEXT NOT NULL DEFAULT '', topic TEXT NOT NULL DEFAULT '', state TEXT NOT NULL DEFAULT '',
            needs_attention INTEGER NOT NULL DEFAULT 0, is_orphan INTEGER NOT NULL DEFAULT 0,
            request_count INTEGER NOT NULL DEFAULT 0);
        CREATE TABLE requests (
            req_id TEXT PRIMARY KEY, thread_id TEXT NOT NULL, state TEXT NOT NULL, final_read INTEGER NOT NULL,
            agent TEXT NOT NULL, type TEXT NOT NULL, created_at TEXT NOT NULL, reply_to TEXT,
            agent_id TEXT NOT NULL DEFAULT '', raw_sender TEXT NOT NULL DEFAULT '', req_type TEXT NOT NULL DEFAULT '',
            auth_mode TEXT NOT NULL DEFAULT '', created_ts INTEGER NOT NULL DEFAULT 0, has_ack INTEGER NOT NULL DEFAULT 0,
            reply_count INTEGER NOT NULL DEFAULT 0, has_final_reply INTEGER NOT NULL DEFAULT 0,
            text_body TEXT NOT NULL DEFAULT '', topic TEXT NOT NULL DEFAULT '', is_orphan INTEGER NOT NULL DEFAULT 0,
            source_hint TEXT NOT NULL DEFAULT '');
        CREATE INDEX idx_requests_thread ON requests(thread_id,created_ts);
        CREATE TABLE messages (
            rowid INTEGER PRIMARY KEY, message_id TEXT NOT NULL UNIQUE, req_id TEXT NOT NULL, seq INTEGER,
            thread_id TEXT NOT NULL, role TEXT NOT NULL, type TEXT NOT NULL, status TEXT NOT NULL,
            final INTEGER NOT NULL, text TEXT NOT NULL, payload TEXT NOT NULL, created_at TEXT NOT NULL,
            replied_at TEXT NOT NULL, sort_ts REAL NOT NULL, trust TEXT, state TEXT NOT NULL, dir TEXT NOT NULL,
            parse_error TEXT, source_path TEXT NOT NULL, source_sha256 TEXT NOT NULL, msg_key TEXT UNIQUE,
            direction TEXT NOT NULL DEFAULT '', is_final INTEGER NOT NULL DEFAULT 0, trust_state TEXT NOT NULL DEFAULT '',
            ts INTEGER NOT NULL DEFAULT 0, body TEXT NOT NULL DEFAULT '', source_file TEXT NOT NULL DEFAULT '',
            source_mtime_ns INTEGER NOT NULL DEFAULT 0, source_size INTEGER NOT NULL DEFAULT 0);
        CREATE INDEX idx_messages_thread ON messages(thread_id,sort_ts,seq);
        CREATE INDEX idx_messages_req ON messages(req_id,seq);
        CREATE TABLE releases (
            req_id TEXT PRIMARY KEY, thread_id TEXT NOT NULL, version TEXT NOT NULL, package_path TEXT NOT NULL,
            package_size INTEGER NOT NULL, sha256 TEXT NOT NULL, setup_path TEXT NOT NULL, setup_size INTEGER NOT NULL,
            setup_sha256 TEXT NOT NULL, test INTEGER NOT NULL, status TEXT NOT NULL);
        CREATE TABLE release_cards (
            req_id TEXT PRIMARY KEY, thread_id TEXT NOT NULL, version TEXT NOT NULL, package_path TEXT NOT NULL,
            sha256 TEXT NOT NULL, package_size INTEGER NOT NULL, setup_present INTEGER NOT NULL,
            is_test INTEGER NOT NULL, notes TEXT NOT NULL, release_status TEXT NOT NULL,
            setup_path TEXT NOT NULL, setup_sha256 TEXT NOT NULL, setup_size INTEGER NOT NULL);
        CREATE TABLE attachments (
            id INTEGER PRIMARY KEY, req_id TEXT NOT NULL, message_id TEXT NOT NULL, kind TEXT NOT NULL, path TEXT NOT NULL,
            size INTEGER NOT NULL, sha256 TEXT NOT NULL, UNIQUE(req_id,kind,path));
        CREATE VIRTUAL TABLE messages_fts USING fts5(text,tokenize='trigram');
        INSERT INTO meta VALUES ('fts','1'),('schema_version','2'),('native_schema','1');
    )SQL");
}
std::map<std::string, std::string> Meta(const Database &db) {
    std::map<std::string, std::string> meta;
    Statement check(db, "SELECT 1 FROM sqlite_master WHERE name='meta' AND type='table'");
    if (!check.Row())
        return meta;
    Statement q(db, "SELECT key,value FROM meta");
    while (q.Row())
        meta.emplace(q.Text(0), q.Text(1));
    return meta;
}
bool IsNative(const std::map<std::string, std::string> &meta) {
    const auto version = meta.find("native_schema"), built = meta.find("built_at"),
               token = meta.find("native_built_at");
    return version != meta.end() && version->second == "1" && built != meta.end() &&
           token != meta.end() && token->second == built->second;
}
void MarkBuilt(const Database &db) {
    auto now = FormatNowIsoLocal();
    const auto micros = std::chrono::duration_cast<std::chrono::microseconds>(
                            std::chrono::system_clock::now().time_since_epoch())
                            .count() %
                        1000000;
    auto fraction = std::to_string(micros);
    now.insert(19, "." + std::string(6 - fraction.size(), '0') + fraction);
    Statement insert(
        db, "INSERT OR REPLACE INTO meta(key,value) VALUES('native_built_at',?),('built_at',?)");
    insert.Bind(1, now);
    insert.Bind(2, now);
    insert.Run();
}

class ModelWriter {
  public:
    explicit ModelWriter(const Database &db)
        : db_(db),
          file_(db, "INSERT OR REPLACE INTO "
                    "files(path,dir,name,kind,size,mtime_ns,sha256,parse_error,record_json,req_id)"
                    " VALUES(?,?,?,?,?,?,?,?,?,?)"),
          message_(
              db,
              "INSERT INTO messages(message_id,req_id,seq,thread_id,role,type,status,final,text,payload,"
              "created_at,replied_at,sort_ts,trust,state,dir,parse_error,source_path,source_sha256,"
              "msg_key,direction,is_final,trust_state,ts,body,source_file,source_mtime_ns,source_size)"
              " VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)"),
          fts_(db, "INSERT INTO messages_fts(rowid,text) VALUES(?,?)"),
          request_(
              db,
              "INSERT INTO requests(req_id,thread_id,state,final_read,agent,type,created_at,reply_to,"
              "agent_id,raw_sender,req_type,auth_mode,created_ts,has_ack,reply_count,has_final_reply,"
              "text_body,topic,is_orphan,source_hint) VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)"),
          release_(db, "INSERT INTO "
                       "releases(req_id,thread_id,version,package_path,package_size,sha256,setup_path,"
                       "setup_size,setup_sha256,test,status) VALUES(?,?,?,?,?,?,?,?,?,?,?)"),
          card_(db,
                "INSERT INTO "
                "release_cards(req_id,thread_id,version,package_path,sha256,package_size,setup_present,"
                "is_test,notes,release_status,setup_path,setup_sha256,setup_size) "
                "VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?)"),
          attachment_(
              db,
              "INSERT INTO attachments(req_id,message_id,kind,path,size,sha256) VALUES(?,?,?,?,?,?)"),
          thread_(
              db,
              "INSERT INTO threads(id,title,participants,status,last_activity,last_ts,unread,snippet,"
              "message_count,thread_id,agent_id,topic,state,needs_attention,is_orphan,request_count)"
              " VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)") {}

    void File(const Record &r) {
        const auto &source = r.source;
        file_.Bind(1, source.path.u8string());
        file_.Bind(2, source.dir);
        file_.Bind(3, source.name);
        file_.Bind(4, KindName(source.kind));
        file_.Bind(5, source.stamp.size);
        file_.Bind(6, source.stamp.mtime_ns);
        file_.Bind(7, r.hash);
        Nullable(file_, 8, r.error);
        file_.Bind(9, RecordJson(r).DumpCompact());
        file_.Bind(10, source.req);
        Finish(file_);
    }
    void Request(const std::string &req, const Group &group) {
        const auto *r = group.request;
        if (r)
            Message(*r, group);
        for (const auto &entry : group.replies)
            Message(*entry.second, group);
        const auto actor = r ? group.agent : std::string{};
        const auto type = r ? r->type : std::string{};
        request_.Bind(1, req);
        request_.Bind(2, group.thread);
        request_.Bind(3, group.state);
        request_.Bind(4, group.final_read);
        request_.Bind(5, actor);
        request_.Bind(6, type);
        request_.Bind(7, r ? r->created : "");
        if (r && r->reply_to.IsString())
            request_.Bind(8, r->reply_to.String());
        else
            request_.Null(8);
        request_.Bind(9, actor);
        request_.Bind(10, r ? r->sender : "");
        request_.Bind(11, type);
        request_.Bind(12, r ? r->auth : "");
        request_.Bind(13, r ? WholeTime(SortTime(*r)) : 0);
        request_.Bind(14, group.ack);
        request_.Bind(15, static_cast<int64_t>(group.replies.size()));
        request_.Bind(16, group.final != nullptr);
        request_.Bind(17, r ? r->text : "");
        request_.Bind(18, group.topic);
        request_.Bind(19, r == nullptr);
        request_.Bind(20, r ? "" : SourceHint(req));
        Finish(request_);
        if (r && Starts(r->type, "publish-"))
            Release(*r, group);
    }
    void Thread(const std::string &id) {
        Statement messages(
            db_, "SELECT message_id,role,trust,sort_ts,text,created_at,replied_at FROM messages "
                 "WHERE thread_id=? ORDER BY sort_ts,CASE role WHEN 'agent' THEN 0 ELSE 1 END,"
                 "message_id");
        messages.Bind(1, id);
        int64_t messages_count = 0, unread = 0;
        double newest_ts = 0;
        std::string earliest_body, title, newest_body, last_activity;
        std::set<std::string> participants;
        while (messages.Row()) {
            const bool reply = messages.Text(1) == "muse";
            if (reply) {
                participants.insert("muse");
                if (messages.Text(2) == "unread_unverified")
                    ++unread;
            }
            ++messages_count;
            newest_body = messages.Text(4);
            newest_ts = messages.Number(3);
            last_activity = messages.Text(reply ? 6 : 5);
            const auto first = FirstLine(newest_body, 60);
            if (!reply && title.empty())
                title = first;
            if (earliest_body.empty())
                earliest_body = first;
        }
        if (!messages_count)
            return;
        if (title.empty())
            title = earliest_body.empty() ? id : earliest_body;

        struct State {
            std::string req, state, reply_to;
            double timestamp;
        };
        std::vector<State> states;
        std::string agent, topic;
        bool orphan = true;
        double latest_request = std::numeric_limits<double>::lowest();
        std::set<std::string> followups;
        Statement requests(
            db_, "SELECT r.req_id,r.state,COALESCE(r.reply_to,''),r.agent_id,r.topic,r.is_orphan,"
                 "COALESCE((SELECT MAX(m.sort_ts) FROM messages m WHERE m.req_id=r.req_id "
                 "AND (m.role='agent' OR r.is_orphan=1)),0) "
                 "FROM requests r WHERE r.thread_id=? ORDER BY r.req_id");
        requests.Bind(1, id);
        while (requests.Row()) {
            auto who = requests.Text(3);
            if (!who.empty()) {
                participants.insert(who);
                agent = who;
            }
            topic = requests.Text(4);
            orphan &= requests.Int(5) != 0;
            auto row = State{requests.Text(0), requests.Text(1), requests.Text(2), requests.Number(6)};
            latest_request = std::max(latest_request, row.timestamp);
            if (!row.reply_to.empty())
                followups.insert(row.reply_to);
            states.push_back(std::move(row));
        }
        bool attention = false, active = false;
        for (const auto &row : states) {
            if (row.state == "needs_user" && row.timestamp >= latest_request &&
                !followups.count(row.req))
                attention = true;
            if (row.state == "delivered" || row.state == "claimed" || row.state == "acked")
                active = true;
        }
        const auto status = attention ? "waiting_user" : active ? "active" : "done";
        Arr people;
        for (const auto &person : participants)
            people.emplace_back(person);
        thread_.Bind(1, id);
        thread_.Bind(2, title);
        thread_.Bind(3, Json(std::move(people)).DumpCompact());
        thread_.Bind(4, status);
        thread_.Bind(5, newest_ts == 0 ? "" : last_activity);
        thread_.BindDouble(6, newest_ts);
        thread_.Bind(7, unread);
        thread_.Bind(8, Snippet(newest_body, 120));
        thread_.Bind(9, messages_count);
        thread_.Bind(10, id);
        thread_.Bind(11, agent);
        thread_.Bind(12, topic);
        thread_.Bind(13, status);
        thread_.Bind(14, attention);
        thread_.Bind(15, orphan);
        thread_.Bind(16, static_cast<int64_t>(states.size()));
        Finish(thread_);
    }

  private:
    static std::string FirstLine(const std::string &text, size_t cap) {
        for (size_t at = 0; at < text.size();) {
            const auto end = text.find_first_of("\r\n", at);
            auto line = Trim(text.substr(at, end - at));
            if (!line.empty())
                return Utf8Clip(line, cap);
            if (end == text.npos)
                break;
            at = end + 1;
        }
        return {};
    }
    static std::string Snippet(const std::string &text, size_t cap) {
        std::string copy;
        bool space = false;
        for (const char c : text) {
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n')
                space = !copy.empty();
            else {
                if (space)
                    copy += ' ';
                copy += c;
                space = false;
            }
            if (copy.size() > 4 * cap)
                break;
        }
        // A byte lookahead makes the requested code point span available even
        // when the source contains only four-byte characters.
        return Utf8Clip(copy, cap);
    }
    static void Nullable(Statement &stmt, int slot, const std::string &text) {
        if (text.empty())
            stmt.Null(slot);
        else
            stmt.Bind(slot, text);
    }
    static void Finish(Statement &stmt) {
        stmt.Run();
        stmt.Reset();
    }
    void Message(const Record &r, const Group &group) {
        const auto &f = r.source;
        const auto trust = Trust(r);
        const bool request = f.kind == Kind::request;
        const auto time = SortTime(r);
        const auto is_final = r.final && r.error.empty();
        message_.Bind(1, MessageId(r));
        message_.Bind(2, f.req);
        if (request)
            message_.Null(3);
        else
            message_.Bind(3, f.seq);
        message_.Bind(4, group.thread);
        message_.Bind(5, request ? "agent" : "muse");
        message_.Bind(6, r.type);
        message_.Bind(7, r.status);
        message_.Bind(8, is_final);
        message_.Bind(9, r.text);
        message_.Bind(10, r.payload.DumpCompact());
        message_.Bind(11, request ? TimeText(r) : "");
        message_.Bind(12, request ? "" : TimeText(r));
        message_.BindDouble(13, time);
        Nullable(message_, 14, trust);
        message_.Bind(15, group.state == "final_read" ? "replied" : group.state);
        message_.Bind(16, f.dir);
        Nullable(message_, 17, r.error);
        message_.Bind(18, f.path.u8string());
        message_.Bind(19, r.hash);
        message_.Bind(20, MessageKey(r));
        message_.Bind(21, KindName(f.kind));
        message_.Bind(22, is_final);
        message_.Bind(23, trust);
        message_.Bind(24, WholeTime(time));
        message_.Bind(25, r.text);
        message_.Bind(26, f.path.u8string());
        message_.Bind(27, f.stamp.mtime_ns);
        message_.Bind(28, f.stamp.size);
        Finish(message_);
        fts_.Bind(1, sqlite3_last_insert_rowid(db_.Get()));
        fts_.Bind(2, r.text);
        Finish(fts_);
    }
    void Release(const Record &r, const Group &group) {
        const auto &req = r.source.req;
        const auto &p = r.payload;
        const auto version = p.Get("version").String();
        const auto package = p.Get("package_path").String(), setup = p.Get("setup_path").String();
        const auto sha = p.Get("sha256").String(), setup_sha = p.Get("setup_sha256").String();
        const auto package_size = p.Get("package_size").Int(), setup_size = p.Get("setup_size").Int();
        const auto status = group.final ? group.final->status : "";
        const auto test = p.Get("test").Bool();
        release_.Bind(1, req);
        release_.Bind(2, group.thread);
        release_.Bind(3, version);
        release_.Bind(4, package);
        release_.Bind(5, package_size);
        release_.Bind(6, sha);
        release_.Bind(7, setup);
        release_.Bind(8, setup_size);
        release_.Bind(9, setup_sha);
        release_.Bind(10, test);
        release_.Bind(11, status);
        Finish(release_);
        card_.Bind(1, req);
        card_.Bind(2, group.thread);
        card_.Bind(3, version);
        card_.Bind(4, package);
        card_.Bind(5, sha);
        card_.Bind(6, package_size);
        card_.Bind(7, !setup.empty() || p.Get("setup_present").Bool());
        card_.Bind(8, test);
        card_.Bind(9, p.Get("notes").String());
        card_.Bind(10, status);
        card_.Bind(11, setup);
        card_.Bind(12, setup_sha);
        card_.Bind(13, setup_size);
        Finish(card_);
        AddAttachment(req, "package", package, package_size, sha);
        AddAttachment(req, "setup", setup, setup_size, setup_sha);
    }
    void AddAttachment(const std::string &req, const char *kind, const std::string &path, int64_t size,
                       const std::string &sha) {
        if (path.empty())
            return;
        attachment_.Bind(1, req);
        attachment_.Bind(2, req);
        attachment_.Bind(3, kind);
        attachment_.Bind(4, path);
        attachment_.Bind(5, size);
        attachment_.Bind(6, sha);
        Finish(attachment_);
    }
    const Database &db_;
    Statement file_, message_, fts_, request_, release_, card_, attachment_, thread_;
};

IndexStats Counts(const Database &db) {
    Statement count(
        db,
        "SELECT (SELECT count(*) FROM files), (SELECT count(*) FROM messages),"
        "(SELECT count(*) FROM threads), (SELECT count(*) FROM files WHERE parse_error IS NOT NULL)");
    if (!count.Row())
        throw std::runtime_error("index count failed");
    return {static_cast<size_t>(count.Int(0)),
            static_cast<size_t>(count.Int(1)),
            static_cast<size_t>(count.Int(2)),
            static_cast<size_t>(count.Int(3)),
            0,
            0};
}
void ExecFor(const Database &db, const char *sql, const std::string &key) {
    Statement stmt(db, sql);
    stmt.Bind(1, key);
    stmt.Run();
}
void ForgetRequest(const Database &db, const std::string &req) {
    ExecFor(db, "DELETE FROM messages_fts WHERE rowid IN (SELECT rowid FROM messages WHERE req_id=?)",
            req);
    ExecFor(db, "DELETE FROM messages WHERE req_id=?", req);
    ExecFor(db, "DELETE FROM attachments WHERE req_id=?", req);
    ExecFor(db, "DELETE FROM releases WHERE req_id=?", req);
    ExecFor(db, "DELETE FROM release_cards WHERE req_id=?", req);
    ExecFor(db, "DELETE FROM requests WHERE req_id=?", req);
}
void LockWriter(FileLock &lock) {
    if (!lock.TryLock())
        throw std::runtime_error("busy");
}
struct BackupTraits {
    using Type = sqlite3_backup *;
    static Type invalid() { return nullptr; }
    static void close(Type p) { sqlite3_backup_finish(p); }
};
void ReplaceExisting(const fs::path &source, const fs::path &destination) {
    Database source_db(source, kReadonly),
        destination_db(destination, SQLITE_OPEN_READWRITE | SQLITE_OPEN_NOMUTEX);
    OpenWal(destination_db);
    UniqueResource<BackupTraits> job(
        sqlite3_backup_init(destination_db.Get(), "main", source_db.Get(), "main"));
    if (!job)
        destination_db.Check(sqlite3_errcode(destination_db.Get()));
    if (!job)
        throw std::runtime_error("backup unavailable");
    const auto deadline = steady_clock::now() + std::chrono::seconds(5);
    int code;
    do {
        code = sqlite3_backup_step(job.get(), -1);
        if (code != SQLITE_BUSY && code != SQLITE_LOCKED)
            break;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    } while (steady_clock::now() < deadline);
    if (code != SQLITE_DONE)
        throw std::runtime_error(sqlite3_errstr(code));
    destination_db.Check(sqlite3_backup_finish(job.release()));
}
void CleanupShadows(const fs::path &database) {
    const auto prefix = database.filename().u8string() + ".shadow.";
    std::error_code ec;
    for (const auto &file : fs::directory_iterator(database.parent_path(), ec)) {
        if (Starts(file.path().filename().u8string(), prefix) &&
            fs::is_regular_file(file.symlink_status(ec)))
            fs::remove(file.path(), ec);
    }
}
struct Shadow {
    fs::path path;
    ~Shadow() {
        std::error_code ignored;
        fs::remove(path, ignored);
        for (const auto *suffix : {"-wal", "-shm", "-journal"}) {
            auto sidecar = path;
            sidecar += suffix;
            fs::remove(sidecar, ignored);
        }
    }
};

std::optional<IndexStats> SyncNative(const fs::path &root, const fs::path &database) {
    Database probe(database, kReadonly);
    if (!IsNative(Meta(probe)))
        return std::nullopt;
    struct IndexedFile {
        Stamp stamp;
        std::string req;
    };
    std::map<std::string, IndexedFile> indexed;
    Statement scan(probe, "SELECT path,size,mtime_ns,req_id FROM files");
    while (scan.Row())
        indexed.emplace(scan.Text(0), IndexedFile{{scan.Int(1), scan.Int(2)}, scan.Text(3)});
    const auto disk = ListSources(root);
    std::set<std::string> affected;
    std::vector<std::string> deleted;
    std::vector<Record> changed;
    size_t skipped = 0;
    for (const auto &[path, old] : indexed) {
        if (!disk.count(path)) {
            affected.insert(old.req);
            deleted.push_back(path);
        }
    }
    for (const auto &[path, file] : disk) {
        auto previous = indexed.find(path);
        if (previous != indexed.end() && previous->second.stamp == file.stamp) {
            ++skipped;
            continue;
        }
        if (auto record = ParseSource(file)) {
            if (previous != indexed.end())
                affected.insert(previous->second.req);
            affected.insert(file.req);
            changed.push_back(std::move(*record));
        } else
            ++skipped;
    }
    if (affected.empty()) {
        auto counts = Counts(probe);
        counts.skipped = skipped;
        return counts;
    }
    Database writer(database, SQLITE_OPEN_READWRITE | SQLITE_OPEN_NOMUTEX);
    OpenWal(writer);
    Transaction tx(writer);
    ModelWriter model(writer);
    for (const auto &path : deleted)
        ExecFor(writer, "DELETE FROM files WHERE path=?", path);
    for (const auto &record : changed)
        model.File(record);
    std::set<std::string> affected_threads;
    for (const auto &req : affected) {
        {
            Statement old(writer, "SELECT thread_id FROM requests WHERE req_id=?");
            old.Bind(1, req);
            if (old.Row())
                affected_threads.insert(old.Text(0));
        }
        ForgetRequest(writer, req);
        std::vector<Record> group;
        {
            Statement files(writer, "SELECT record_json FROM files WHERE req_id=? ORDER BY path");
            files.Bind(1, req);
            while (files.Row())
                group.push_back(ReadRecord(files.Text(0)));
        }
        if (group.empty())
            continue;
        const Group next(group);
        model.Request(req, next);
        affected_threads.insert(next.thread);
    }
    for (const auto &thread : affected_threads) {
        ExecFor(writer, "DELETE FROM threads WHERE id=?", thread);
        model.Thread(thread);
    }
    MarkBuilt(writer);
    tx.Commit();
    auto counts = Counts(writer);
    counts.changed = changed.size() + deleted.size();
    counts.skipped = skipped;
    return counts;
}
std::string QuoteSearch(std::string_view needle) {
    std::string q = "\"";
    for (const auto c : needle) {
        if (c == '"')
            q += '"';
        q += c;
    }
    return q + '"';
}
std::string LikeSearch(std::string_view needle) {
    std::string q = "%";
    for (const auto c : needle) {
        if (c == '%' || c == '_' || c == '\\')
            q += '\\';
        q += c;
    }
    return q + '%';
}
std::string Highlight(const std::string &body, const std::string &needle) {
    const auto position = Lower(body).find(Lower(needle));
    if (position == body.npos)
        return Utf8Clip(body, 120);
    size_t left = position, right = position + needle.size();
    for (size_t cp = 0; left > 0 && cp < 32; ++cp) {
        --left;
        while (left > 0 && (static_cast<unsigned char>(body[left]) & 0xc0) == 0x80)
            --left;
    }
    const auto remainder = Utf8Clip(std::string_view(body).substr(right), 64);
    return (left ? "…" : "") + body.substr(left, position - left) + "<<" +
           body.substr(position, needle.size()) + ">>" + remainder +
           (right + remainder.size() < body.size() ? "…" : "");
}
std::string MessageKey(std::string req, const Json &seq) {
    if (seq.IsNull())
        return req;
    auto digits = std::to_string(seq.Int());
    return req + "#" + std::string(3 - std::min<size_t>(3, digits.size()), '0') + digits;
}
} // namespace

Json IndexStats::ToJson() const {
    return Obj{{"files", files},   {"messages", messages}, {"threads", threads},
               {"errors", errors}, {"changed", changed},   {"skipped", skipped}};
}
MailboxIndexer::MailboxIndexer(fs::path root, fs::path db)
    : root_(fs::absolute(root)), db_(db.empty() ? root_ / "index/threads.sqlite" : fs::absolute(db)) {}
IndexStats MailboxIndexer::RebuildLocked(const std::function<void()> &before_publish) const {
    CleanupShadows(db_);
    auto shadow_path = db_;
    shadow_path += ".shadow." + std::to_string(ProcessId()) + "." + RandomHex(8).Take();
    Shadow shadow{shadow_path};
    IndexStats stats;
    {
        EnsurePrivateFile(shadow.path).Require();
        Database build(shadow.path);
        OpenWal(build);
        CreateSchema(build);
        {
            Transaction transaction(build);
            ModelWriter writer(build);
            std::map<std::string, std::vector<Record>> by_request;
            std::set<std::string> threads;
            for (const auto &item : ListSources(root_)) {
                const auto &file = item.second;
                auto record = ParseSource(file);
                if (!record)
                    continue;
                writer.File(*record);
                by_request[file.req].push_back(std::move(*record));
            }
            for (const auto &group : by_request) {
                const Group model(group.second);
                writer.Request(group.first, model);
                threads.insert(model.thread);
            }
            for (const auto &thread : threads)
                writer.Thread(thread);
            MarkBuilt(build);
            transaction.Commit();
        }
        int log_frames = 0, checkpointed = 0;
        build.Check(sqlite3_wal_checkpoint_v2(build.Get(), nullptr, SQLITE_CHECKPOINT_TRUNCATE,
                                              &log_frames, &checkpointed));
        stats = Counts(build);
        stats.changed = stats.files;
    }
    if (before_publish)
        before_publish();
    if (fs::exists(db_))
        ReplaceExisting(shadow.path, db_);
    else
        MoveDurable(shadow.path, db_).Require();
    return stats;
}
IndexStats MailboxIndexer::Rebuild(const std::function<void()> &before_publish) const {
    if (!fs::is_directory(root_))
        throw std::runtime_error("mailbox unavailable");
    fs::create_directories(db_.parent_path());
    FileLock lock(db_.parent_path() / "sync.lock");
    LockWriter(lock);
    return RebuildLocked(before_publish);
}
IndexStats MailboxIndexer::Sync() const {
    if (!fs::is_directory(root_))
        throw std::runtime_error("mailbox unavailable");
    fs::create_directories(db_.parent_path());
    FileLock lock(db_.parent_path() / "sync.lock");
    LockWriter(lock);
    if (!fs::exists(db_))
        return RebuildLocked({});
    if (const auto synced = SyncNative(root_, db_))
        return *synced;
    return RebuildLocked({});
}

struct MailboxReader::Impl {
    explicit Impl(const fs::path &path) : db(path, kReadonly) {}
    Database db;
};
MailboxReader::MailboxReader(const fs::path &database) : impl_(std::make_unique<Impl>(database)) {}
MailboxReader::~MailboxReader() = default;
sqlite3 *MailboxReader::Connection() const { return impl_->db.Get(); }
Arr MailboxReader::Search(std::string query, int64_t limit) const {
    query = Trim(std::move(query));
    if (query.empty() || limit <= 0)
        return {};
    if (query.find('\0') != query.npos || query.size() > 4096)
        throw std::invalid_argument("invalid query");
    const auto &db = impl_->db;
    const auto meta = Meta(db);
    const auto enabled = meta.find("fts");
    const bool use_fts = Utf8Length(query) >= 3 && enabled != meta.end() && enabled->second == "1";
    const auto sql =
        use_fts
            ? "SELECT "
              "m.message_id,m.thread_id,m.req_id,m.role,m.sort_ts,m.seq,m.status,m.final,m.trust,m.text,"
              "snippet(messages_fts,0,'<<','>>','…',24),m.source_path "
              "FROM messages_fts JOIN messages m ON m.rowid=messages_fts.rowid "
              "WHERE messages_fts MATCH ? ORDER BY m.sort_ts DESC,m.message_id LIMIT ?"
            : "SELECT "
              "m.message_id,m.thread_id,m.req_id,m.role,m.sort_ts,m.seq,m.status,m.final,m.trust,m.text,"
              "'',m.source_path "
              "FROM messages m WHERE m.text LIKE ? ESCAPE '\\' ORDER BY m.sort_ts DESC,m.message_id "
              "LIMIT ?";
    Statement result(db, sql);
    result.Bind(1, use_fts ? QuoteSearch(query) : LikeSearch(query));
    result.Bind(2, std::min<int64_t>(limit, 5000));
    Arr hits;
    while (result.Row()) {
        auto req = result.Text(2);
        auto seq = result.IsNull(5) ? Json() : Json(result.Int(5));
        hits.emplace_back(
            Obj{{"msg_key", MessageKey(req, seq)},
                {"message_id", result.Text(0)},
                {"thread_id", result.Text(1)},
                {"req_id", std::move(req)},
                {"direction", result.Text(3) == "muse" ? "reply" : "request"},
                {"ts", WholeTime(result.Number(4))},
                {"seq", seq},
                {"status", result.Text(6)},
                {"is_final", result.Int(7) != 0},
                {"trust_state", result.Text(8)},
                {"body", result.Text(9)},
                {"source_file", result.Text(11)},
                {"snippet", use_fts ? result.Text(10) : Highlight(result.Text(9), query)}});
    }
    return hits;
}
Json MailboxIndexer::VerifySample(int64_t sample_count, bool all) const {
    Database db(db_, kReadonly);
    Statement rows(
        db, all ? "SELECT message_id,req_id,seq,role,status,final,text,dir,source_path,source_sha256 "
                  "FROM messages ORDER BY message_id"
                : "SELECT message_id,req_id,seq,role,status,final,text,dir,source_path,source_sha256 "
                  "FROM messages ORDER BY random() LIMIT ?");
    if (!all)
        rows.Bind(1, std::max<int64_t>(sample_count, 0));
    size_t checked = 0, matched = 0;
    Arr mismatches;
    while (rows.Row()) {
        ++checked;
        std::string reason;
        try {
            const auto dir = rows.Text(7);
            const auto source = fs::u8path(rows.Text(8));
            if (std::find(mailbox_dirs.begin(), mailbox_dirs.end(), dir) == mailbox_dirs.end() ||
                source.parent_path() != root_ / dir)
                throw std::runtime_error("invalid source path");
            const auto found = Describe(source, dir);
            auto current = found ? ParseSource(*found) : std::nullopt;
            if (!current)
                reason = "missing source";
            else {
                const auto &f = current->source;
                const bool request = f.kind == Kind::request;
                if (MessageId(*current) != rows.Text(0) || f.req != rows.Text(1))
                    reason = "req_id";
                else if (request != rows.IsNull(2) || (!request && f.seq != rows.Int(2)))
                    reason = "seq";
                else if ((request ? "agent" : "muse") != rows.Text(3))
                    reason = "direction";
                else if (current->status != rows.Text(4))
                    reason = "status";
                else if ((current->final && current->error.empty()) != (rows.Int(5) != 0))
                    reason = "final";
                else if (current->text != rows.Text(6))
                    reason = "body";
                else if (current->hash != rows.Text(9))
                    reason = "sha256";
            }
        } catch (const std::exception &) {
            reason = "source unavailable";
        }
        if (reason.empty())
            ++matched;
        else
            mismatches.emplace_back(Obj{{"message_id", rows.Text(0)}, {"field", reason}});
    }
    return Obj{{"ok", checked == matched},
               {"checked", checked},
               {"matched", matched},
               {"mismatches", std::move(mismatches)}};
}
} // namespace muselink::mlindex
