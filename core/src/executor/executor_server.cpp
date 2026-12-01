#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <shellapi.h>
#else
#include <arpa/inet.h>
#include <cerrno>
#include <sys/socket.h>
#include <unistd.h>
#endif
#include "muselink/executor/executor_server.h"
#include "muselink/executor/event_log.h"
#include "muselink/common/crypto.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <iostream>
#include <mutex>
#include <regex>
#include <thread>

namespace muselink {
namespace {
using namespace std::chrono;
using Moment = steady_clock::time_point;
constexpr size_t request_limit = 4 * 1024 * 1024, response_limit = 8 * 1024 * 1024;
constexpr int64_t timeout_limit = 86400000;
constexpr uint16_t default_port = 18744;
#ifdef _WIN32
using Descriptor = SOCKET;
constexpr Descriptor invalid = INVALID_SOCKET;
using SockLen = int;
int SockError() { return WSAGetLastError(); }
bool Interrupted(int e) { return e == WSAEINTR; }
bool WouldBlock(int e) { return e == WSAEWOULDBLOCK || e == WSAEINPROGRESS; }
struct Winsock {
    bool ok;
    Winsock() : ok(false) {
        WSADATA data;
        ok = WSAStartup(MAKEWORD(2, 2), &data) == 0;
    }
    ~Winsock() {
        if (ok)
            WSACleanup();
    }
};
void BootSockets() {
    static Winsock runtime;
    if (!runtime.ok)
        throw std::runtime_error("WSAStartup");
}
std::string Utf8(const wchar_t *s) {
    const auto n =
        WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, s, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1)
        return {};
    std::string buffer(static_cast<size_t>(n), '\0');
    if (!WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, s, -1, buffer.data(), n, nullptr, nullptr))
        return {};
    buffer.pop_back();
    return buffer;
}
struct MutexTraits {
    using Type = HANDLE;
    static HANDLE invalid() { return nullptr; }
    static void close(HANDLE h) { CloseHandle(h); }
};
#else
using Descriptor = int;
constexpr Descriptor invalid = -1;
using SockLen = socklen_t;
int SockError() { return errno; }
bool Interrupted(int e) { return e == EINTR; }
bool WouldBlock(int e) { return e == EAGAIN || e == EWOULDBLOCK || e == EINPROGRESS; }
void BootSockets() {}
#endif
struct SocketTraits {
    using Type = Descriptor;
    static Descriptor invalid() { return ::muselink::invalid; }
    static void close(Descriptor s) {
#ifdef _WIN32
        closesocket(s);
#else
        ::close(s);
#endif
    }
};
using Socket = UniqueResource<SocketTraits>;
bool Nonblock(Descriptor fd) {
#ifdef _WIN32
    u_long yes = 1;
    return ioctlsocket(fd, FIONBIO, &yes) == 0 &&
           SetHandleInformation(reinterpret_cast<HANDLE>(fd), HANDLE_FLAG_INHERIT, 0);
#else
    return fd < FD_SETSIZE;
#endif
}
Socket OpenSocket() {
#ifdef _WIN32
    Socket fd(WSASocketW(AF_INET, SOCK_STREAM, IPPROTO_TCP, nullptr, 0, WSA_FLAG_NO_HANDLE_INHERIT));
#else
    Socket fd(socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
#endif
    if (fd && !Nonblock(fd.get()))
        fd.reset();
    return fd;
}
Socket Accept(Descriptor server) {
#ifdef _WIN32
    Socket fd(accept(server, nullptr, nullptr));
#else
    Socket fd(accept4(server, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC));
#endif
    if (fd && !Nonblock(fd.get()))
        fd.reset();
    return fd;
}
sockaddr_in Loopback(uint16_t port) {
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(port);
    return addr;
}
bool Ready(Descriptor fd, bool write, Moment until) {
    do {
        const auto ms = duration_cast<milliseconds>(until - steady_clock::now()).count();
        if (ms < 0)
            return false;
        timeval wait{static_cast<long>(ms / 1000), static_cast<long>(ms % 1000 * 1000)};
        fd_set fds, problem;
        FD_ZERO(&fds);
        FD_SET(fd, &fds);
        FD_ZERO(&problem);
        FD_SET(fd, &problem);
#ifdef _WIN32
        const int nfds = 0;
#else
        const int nfds = fd + 1;
#endif
        const auto n = select(nfds, write ? nullptr : &fds, write ? &fds : nullptr, &problem, &wait);
        if (n >= 0)
            return n > 0;
    } while (Interrupted(SockError()));
    return false;
}
bool Send(Descriptor fd, std::string_view bytes, Moment until) {
    while (!bytes.empty()) {
        if (!Ready(fd, true, until))
            return false;
#ifdef _WIN32
        const auto sent =
            send(fd, bytes.data(), static_cast<int>(std::min<size_t>(65536, bytes.size())), 0);
#else
        const auto sent = send(fd, bytes.data(), std::min<size_t>(65536, bytes.size()), MSG_NOSIGNAL);
#endif
        if (sent < 0 && (Interrupted(SockError()) || WouldBlock(SockError())))
            continue;
        if (sent <= 0)
            return false;
        bytes.remove_prefix(static_cast<size_t>(sent));
    }
    return true;
}
enum class ReadState { pending, complete, oversized, closed };
ReadState ReadSome(Descriptor fd, std::string &bytes, size_t limit) {
    char block[16384];
    const auto n = recv(fd, block, sizeof(block), 0);
    if (n < 0 && (WouldBlock(SockError()) || Interrupted(SockError())))
        return ReadState::pending;
    if (n <= 0)
        return ReadState::closed;
    auto chunk = std::string_view(block, static_cast<size_t>(n));
    const auto newline = chunk.find('\n');
    if (newline != chunk.npos)
        chunk = chunk.substr(0, newline);
    if (chunk.size() > limit - bytes.size())
        return ReadState::oversized;
    bytes.append(chunk);
    return newline == std::string::npos ? ReadState::pending : ReadState::complete;
}
std::string Trim(std::string text) {
    if (text.compare(0, 3, "\xef\xbb\xbf") == 0)
        text.erase(0, 3);
    const auto first = text.find_first_not_of(" \t\r\n");
    if (first == text.npos)
        return {};
    return text.substr(first, text.find_last_not_of(" \t\r\n") - first + 1);
}
std::string Env(const char *name) {
#ifdef _WIN32
    const auto key = Wide(name);
    const auto len = GetEnvironmentVariableW(key.c_str(), nullptr, 0);
    if (!len)
        return {};
    std::wstring buf(len, L'\0');
    return GetEnvironmentVariableW(key.c_str(), buf.data(), len) < len ? Utf8(buf.c_str())
                                                                       : std::string{};
#else
    const char *value = std::getenv(name);
    return value ? value : "";
#endif
}
Json Locale(const fs::path &root) {
    auto system = Env("MUSELINK_LOCALE");
#ifdef _WIN32
    if (system.empty()) {
        ULONG count = 0, size = 0;
        if (GetUserPreferredUILanguages(MUI_LANGUAGE_NAME, &count, nullptr, &size) && size) {
            std::wstring buffer(size, L'\0');
            if (GetUserPreferredUILanguages(MUI_LANGUAGE_NAME, &count, buffer.data(), &size))
                system = Utf8(buffer.c_str());
        }
        if (system.empty()) {
            wchar_t name[LOCALE_NAME_MAX_LENGTH]{};
            if (LCIDToLocaleName(GetUserDefaultUILanguage(), name, LOCALE_NAME_MAX_LENGTH, 0))
                system = Utf8(name);
        }
    }
#endif
    auto tag = system;
    try {
        auto preferred = Trim(ReadFile(root / "ui-language.txt", 256));
        if (preferred == "en" || preferred == "zh-Hans" || preferred == "zh-Hant")
            tag = preferred;
    } catch (const std::exception &) {
    }
    std::transform(tag.begin(), tag.end(), tag.begin(),
                   [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c + 32) : c; });
    static const std::regex valid_tag("[a-z]{2,8}(-[a-z0-9]{1,8})*");
    const bool chinese =
        std::regex_match(tag, valid_tag) && (tag == "zh" || tag.compare(0, 3, "zh-") == 0);
    bool traditional = false;
    if (chinese) {
        auto core = tag.substr(2);
        static const std::regex extension("-[a-z0-9](?:-|$)");
        std::smatch match;
        if (std::regex_search(core, match, extension))
            core.resize(static_cast<size_t>(match.position()));
        static const std::regex hant("-(hant)(?:-|$)"), hans("-(hans)(?:-|$)"),
            region("-(tw|hk|mo)(?:-|$)");
        traditional = std::regex_search(core, hant) ||
                      (!std::regex_search(core, hans) && std::regex_search(core, region));
    }
    return Obj{{"system", system},
               {"ui", chinese ? (traditional ? "zh-Hant" : "zh-Hans") : "en"},
               {"docs", chinese ? "zh" : "en"}};
}
Json Envelope(bool ok, Json out, std::string_view status = {}, int64_t ms = 0) {
    Obj response{{"ok", ok}, {"ms", ms}, {"out", std::move(out)}};
    if (!status.empty())
        response.emplace("status", std::string(status));
    return response;
}
Json Code(const char *status, const char *error, bool outer = false) {
    return Envelope(false, Json(Obj{{"status", status}, {"error", error}}).DumpCompact(),
                    outer ? status : "");
}
bool Expired(const Json &r) {
    auto deadline = Deadline(r);
    return deadline && *deadline <= EpochNow();
}
double Timeout(const Json &r, double fallback = 60) {
    if (r.Has("timeout") && !r.Get("timeout").IsNumber())
        throw std::invalid_argument("BAD_TIMEOUT");
    return std::clamp(r.Get("timeout").Number(fallback), 0., static_cast<double>(timeout_limit) / 1000);
}
Args Argv(const Json &list) {
    Args a;
    if (list.IsNull())
        return a;
    if (!list.IsArray())
        throw std::invalid_argument("BAD_ARGV");
    for (const auto &value : list.Items())
        a.push_back(value.IsString() ? value.String() : value.DumpCompact());
    return a;
}
std::string SafeJob(std::string_view tag, std::string_view secret, const std::string &fallback) {
    if (tag.empty())
        return fallback;
    if ((!secret.empty() && tag.find(secret) != tag.npos) || tag.size() > 80 ||
        tag.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_:/-. ") !=
            tag.npos)
        return fallback;
    return std::string(tag);
}
} // namespace

ExecutorConfig ExecutorConfig::Load(const fs::path &root) {
    ExecutorConfig config;
    config.tool_dir = root;
    auto appdata = Env("APPDATA");
#ifdef _WIN32
    if (!appdata.empty())
        config.agent_desktop_exe =
            (fs::u8path(appdata) / "npm/node_modules/agent-desktop/bin/agent-desktop-win32-x64.exe")
                .u8string();
#else
    (void)appdata;
#endif
    if (config.agent_desktop_exe.empty())
        config.agent_desktop_exe = "agent-desktop";
    const auto path = root / "muselink.json";
    try {
        if (!fs::exists(path))
            return config;
        const auto json = ParseJsonStrict(ReadFile(path, 4 * 1024 * 1024)).Take();
        if (!json.IsObject() || (json.Has("executor") && !json.Get("executor").IsObject()))
            throw std::runtime_error("executor section");
        const auto &ex = json.Get("executor");
        auto integer = [&ex](const char *key, int min, int max, int64_t fallback) {
            const auto v = ex.Get(key).Int(fallback);
            return v >= min && v <= max ? v : fallback;
        };
        config.port = static_cast<uint16_t>(integer("port", 1, 65535, default_port));
        config.max_workers = static_cast<size_t>(integer("max_workers", 1, 64, 8));
        config.max_queue_size = static_cast<size_t>(integer("max_queue_size", 1, 512, 32));
        config.events_max_bytes =
            static_cast<size_t>(integer("events_max_bytes", 1, 64 * 1024 * 1024, 5 * 1024 * 1024));
        config.require_token = ex.Get("require_token").Bool(true);
        config.allow_shell = ex.Get("allow_shell").Bool(false);
        config.user_idle_floor_s = std::clamp(ex.Get("user_idle_floor_s").Number(2.5), 0., 300.);
        config.user_wait_cap_s = std::clamp(ex.Get("user_wait_cap_s").Number(25), 0., 300.);
        auto exe = ex.Get("agent_desktop_exe").String();
        if (!exe.empty())
            config.agent_desktop_exe = exe;
        config.agent_desktop_home = ex.Get("agent_desktop_home").String();
        if (ex.Get("scripts").IsArray()) {
            config.scripts.clear();
            for (const auto &name : ex.Get("scripts").Items())
                if (name.IsString())
                    config.scripts.push_back(name.String());
        }
    } catch (const std::exception &) {
        std::cerr << "muselink.json unreadable; using defaults\n";
    }
    return config;
}

struct ExecutorServer::Impl {
    struct Incoming {
        Socket fd;
        std::string text;
        Moment until;
    };
    struct Request {
        Socket fd;
        Json body;
    };
    ExecutorConfig config;
    EventLog log;
    std::string token;
    Socket listener;
#ifdef _WIN32
    UniqueResource<MutexTraits> singleton;
#else
    std::unique_ptr<FileLock> singleton;
#endif
    std::recursive_timed_mutex input;
    std::atomic<bool> stopping{false};
    std::thread ingress;
    std::vector<std::thread> workers;
    std::deque<Request> queue;
    std::mutex queue_mutex;
    std::condition_variable queued;
    uint16_t port = 0;
    SemanticEngine semantic;

    explicit Impl(ExecutorConfig cfg)
        : config(std::move(cfg)),
          log(config.tool_dir / "executor-events.jsonl", config.events_max_bytes),
          semantic([this](const Args &args, int64_t timeout) { return Ad(args, timeout); },
                   [this](auto deadline) { return Idle(deadline); },
                   [this](const Json &req) { return MakeUiaCall(req, config.tool_dir); }) {}

    std::pair<int64_t, bool> Idle(std::optional<double> deadline) const {
#ifdef _WIN32
        const auto start = steady_clock::now();
        const auto cap = deadline ? std::clamp(*deadline - EpochNow() - 1, 0., config.user_wait_cap_s)
                                  : config.user_wait_cap_s;
        const auto until = start + milliseconds(static_cast<int64_t>(1000 * cap));
        bool active = false;
        do {
            LASTINPUTINFO info{sizeof(info), 0};
            if (!GetLastInputInfo(&info))
                break;
            active = static_cast<double>(GetTickCount() - info.dwTime) / 1000 < config.user_idle_floor_s;
            if (!active || steady_clock::now() >= until || stopping)
                break;
            std::this_thread::sleep_until(std::min(until, steady_clock::now() + milliseconds(200)));
        } while (true);
        return {duration_cast<milliseconds>(steady_clock::now() - start).count(), active};
#else
        (void)deadline;
        return {};
#endif
    }
    std::pair<bool, Json> Ad(const Args &args, int64_t timeout) {
        ProcessSpec spec{{config.agent_desktop_exe}, {}, timeout, 4 * 1024 * 1024};
        spec.argv.insert(spec.argv.end(), args.begin(), args.end());
        const auto process = RunProcess(spec);
        if (process.state == TriState::kUnknown)
            return {false, Obj{{"error", Obj{{"code", "HOST_TIMEOUT"}}}}};
        if (process.launch_failed)
            return {false, Obj{{"error", Obj{{"code", "HOST_ERROR"}}}}};
        auto raw = RepairUtf8(process.stdout_text);
        auto value = ParseJsonStrict(raw);
        return {process.state == TriState::kVerified, value ? value.Take() : Json(std::move(raw))};
    }
    Json Dropped(const std::string &job) {
        log.Emit("job_drop", job, "DEADLINE_PASSED");
        return Code("expired", "DEADLINE_PASSED");
    }
    void Reply(Descriptor fd, const Json &response, int budget_ms = 3000) {
        auto body = response.DumpCompact();
        if (body.size() > response_limit)
            body = Code("unknown", "OUTPUT_TOO_LARGE", true).DumpCompact();
        body += '\n';
        Send(fd, body, steady_clock::now() + milliseconds(budget_ms));
    }
    Json Info() {
        auto locale = Locale(config.tool_dir);
        auto scripts = config.scripts;
        std::sort(scripts.begin(), scripts.end());
        Arr listed;
        for (const auto &script : scripts)
            listed.emplace_back(script);
        auto info = Obj{{"version", kExecutorVersion},
                        {"engine", "cpp17"},
                        {"pid", ProcessId()},
                        {"allow_shell", config.allow_shell},
                        {"scripts", std::move(listed)},
                        {"require_token", config.require_token},
                        {"locale", locale}};
        auto response = Envelope(true, Json(std::move(info)).DumpCompact());
        response["locale"] = std::move(locale);
        return response;
    }
    Json Run(const Json &req) {
        if (req.Has("deadline") && !req.Get("deadline").IsNull() && !req.Get("deadline").IsNumber())
            return Envelope(false, "HOST ERROR: invalid deadline");
        const auto kind = req.Get("kind").String("ad");
        const auto verb = req.Get("verb").String();
        const auto op = req.Get("op").String();
        auto job =
            SafeJob(req.Get("job").String(), token,
                    kind == "sem" ? "sem:" + SafeJob(verb, token, "") : SafeJob(kind, token, "request"));
        if (Expired(req))
            return Dropped(job);
        if (kind == "ping") {
            auto response = Envelope(true, "pong");
            response["version"] = kExecutorVersion;
            return response;
        }
        if (kind == "info")
            return Info();
        if (kind == "phase") {
            const auto phrase = CleanEventText(req.Get("text").String(), 60, 240);
            if (phrase.empty())
                return Envelope(false, "PHASE_TEXT_REQUIRED", "fail");
            const auto safe = !token.empty() && req.Get("text").String().find(token) != std::string::npos
                                  ? "[redacted]"
                                  : phrase;
            log.Emit("phase", "", safe, Obj{{"text", safe}});
            return Envelope(true, Json(Obj{{"status", "ok"}}).DumpCompact());
        }
        Args argv;
        bool writes = false;
        const bool semantic_kind = kind == "sem" || kind == "uia" || kind == "seq";
        if (kind == "ad") {
            argv = Argv(req.Get("argv"));
            writes = AdIsInput(argv);
            if (req.Get("job").String().empty())
                job = "ad:" + SafeJob(argv.empty() ? "" : argv.front(), token, "");
            argv.insert(argv.begin(), config.agent_desktop_exe);
        } else if (kind == "script") {
            const auto name = req.Get("name").String();
            const auto path = config.tool_dir / fs::u8path(name);
            std::error_code ec;
            if (name.size() < 5 || name.find_first_of("/\\:") != name.npos ||
                name.find('\0') != name.npos ||
                (path.extension() != ".ps1" && path.extension() != ".PS1") ||
                std::find(config.scripts.begin(), config.scripts.end(), name) == config.scripts.end() ||
                !fs::is_regular_file(fs::symlink_status(path, ec)))
                return Envelope(false, "SCRIPT_NOT_ALLOWED " + name, "denied");
            auto args = Argv(req.Get("args"));
            argv = {"powershell", "-NoProfile", "-ExecutionPolicy", "Bypass", "-File", path.u8string()};
            argv.insert(argv.end(), args.begin(), args.end());
            writes = req.Get("input").Bool();
            if (req.Get("job").String().empty())
                job = "script:" + SafeJob(name, token, "");
        } else if (kind == "shell") {
            if (!config.allow_shell)
                return Envelope(false, "SHELL_DISABLED (enable executor.allow_shell in muselink.json)",
                                "denied");
            argv = Argv(req.Get("argv"));
            if (argv.empty())
                return Envelope(false, "EMPTY_ARGV", "fail");
            writes = req.Get("input").Bool();
        } else if (semantic_kind) {
            writes = kind == "seq" || (kind == "sem" ? verb == "act" : UiaIsInput(req));
        } else
            return Envelope(false, "unknown kind " + kind);

        const auto start = steady_clock::now();
        std::unique_lock<std::recursive_timed_mutex> lock(input, std::defer_lock);
        const auto deadline = Deadline(req);
        const auto remaining = deadline ? *deadline - EpochNow() : 60.0;
        const auto lock_budget = duration<double>(std::clamp(remaining, 0.0, 60.0));
        if (writes && !lock.try_lock_until(start + ceil<steady_clock::duration>(lock_budget))) {
            if (deadline && (remaining <= 60.0 || Expired(req)))
                return Dropped(job);
            log.Emit("job_drop", job, "INPUT_LOCK_TIMEOUT");
            return Code("busy", "INPUT_LOCK_TIMEOUT");
        }
        if (Expired(req))
            return Dropped(job);
        log.Emit("job_begin", job, kind);
        std::pair<int64_t, bool> wait{};
        if (writes && kind != "seq")
            wait = Idle(Deadline(req));
        if (Expired(req))
            return Dropped(job);
        Json response;
        if (semantic_kind) {
            auto result = kind == "seq"   ? semantic.Seq(req)
                          : kind == "uia" ? MakeUiaCall(req, config.tool_dir)
                                          : semantic.Run(req);
            if (result.Get("status").String() == "expired" && kind != "seq")
                return Dropped(job);
            response =
                Envelope(SemanticSuccess(result), WithWait(std::move(result), wait).DumpCompact());
        } else {
            ProcessSpec spec{std::move(argv),
                             {},
                             TimeBudget(req, static_cast<int64_t>(Timeout(req) * 1000)),
                             3 * 1024 * 1024};
            if (spec.timeout_ms <= 0 && Expired(req))
                return Dropped(job);
            auto run = RunProcess(spec);
            const bool ok = run.state == TriState::kVerified;
            const bool unknown = run.state == TriState::kUnknown;
            std::string out;
            if (run.timed_out)
                out =
                    "TIMEOUT after " + std::to_string(static_cast<double>(spec.timeout_ms) / 1000) + "s";
            else if (!run.host_error.empty())
                out = "HOST ERROR: " + run.host_error;
            else {
                out = RepairUtf8(run.stdout_text);
                if (!run.stderr_text.empty())
                    out += "\n[stderr] " + RepairUtf8(run.stderr_text);
            }
            response = WithWait(Envelope(ok, std::move(out),
                                         unknown ? "unknown"
                                         : ok    ? "ok"
                                                 : "fail"),
                                wait);
            if (run.output_truncated)
                response["output_truncated"] = true;
        }
        const auto ms = duration_cast<milliseconds>(steady_clock::now() - start).count();
        response["ms"] = ms;
        log.Emit("job_end", job,
                 std::string(response.Get("ok").Bool() ? "ok" : "fail") + " ms=" + std::to_string(ms));
        return response;
    }
    void Work() {
        for (;;) {
            Request req;
            {
                std::unique_lock<std::mutex> lock(queue_mutex);
                queued.wait(lock, [this] { return stopping || !queue.empty(); });
                if (stopping)
                    return;
                req = std::move(queue.front());
                queue.pop_front();
            }
            try {
                Reply(req.fd.get(), Run(req.body));
            } catch (const std::exception &) {
                try {
                    Reply(req.fd.get(), Envelope(false, "HOST ERROR: invalid request"));
                } catch (const std::exception &) {
                }
            }
        }
    }
    void Arrived(Incoming &conn) {
        auto request = ParseJsonStrict(conn.text);
        if (!request || !request.value->IsObject()) {
            Reply(conn.fd.get(), Envelope(false, "HOST ERROR: invalid request JSON"), 30);
            return;
        }
        auto body = request.Take();
        if (config.require_token && !ConstantTimeEquals(body.Get("token").String(), token)) {
            log.Emit("auth_fail", "", "AUTH_FAILED");
            Reply(conn.fd.get(), Envelope(false, "AUTH_FAILED", "denied"), 30);
            return;
        }
        body.Fields().erase("token");
        {
            std::lock_guard<std::mutex> lock(queue_mutex);
            if (queue.size() < config.max_queue_size) {
                queue.push_back({std::move(conn.fd), std::move(body)});
                queued.notify_one();
                return;
            }
        }
        Reply(conn.fd.get(), Code("busy", "QUEUE_FULL", true), 30);
    }
    void Serve() {
        // A connection with an incomplete header never takes a worker.
        std::vector<Incoming> incoming;
        while (!stopping) {
            fd_set readers;
            FD_ZERO(&readers);
            FD_SET(listener.get(), &readers);
            Descriptor max_fd = listener.get();
            for (const auto &i : incoming) {
                FD_SET(i.fd.get(), &readers);
                max_fd = std::max(max_fd, i.fd.get());
            }
#ifdef _WIN32
            const int nfds = 0;
            (void)max_fd;
#else
            const int nfds = max_fd + 1;
#endif
            timeval pause{0, 50000};
            if (select(nfds, &readers, nullptr, nullptr, &pause) < 0) {
                if (Interrupted(SockError()))
                    continue;
                break;
            }
            const auto now = steady_clock::now();
            for (auto it = incoming.begin(); it != incoming.end();) {
                if (now >= it->until) {
                    it = incoming.erase(it);
                    continue;
                }
                if (!FD_ISSET(it->fd.get(), &readers)) {
                    ++it;
                    continue;
                }
                const auto state = ReadSome(it->fd.get(), it->text, request_limit);
                if (state == ReadState::pending) {
                    ++it;
                    continue;
                }
                try {
                    if (state == ReadState::complete)
                        Arrived(*it);
                    else if (state == ReadState::oversized)
                        Reply(it->fd.get(), Envelope(false, "HOST ERROR: request too large"), 30);
                } catch (const std::exception &) {
                }
                it = incoming.erase(it);
            }
            if (FD_ISSET(listener.get(), &readers)) {
                if (auto conn = Accept(listener.get()); conn) {
                    if (incoming.size() < std::min<size_t>(FD_SETSIZE - 1, 48))
                        incoming.push_back({std::move(conn), {}, now + seconds(30)});
                    else
                        Reply(conn.get(), Code("busy", "QUEUE_FULL", true), 30);
                }
            }
        }
        {
            std::lock_guard<std::mutex> lock(queue_mutex);
            stopping = true;
        }
        queued.notify_all();
    }
};

ExecutorServer::ExecutorServer(ExecutorConfig config)
    : impl_(std::make_unique<Impl>(std::move(config))) {}
ExecutorServer::~ExecutorServer() { Stop(); }
Status ExecutorServer::Start() {
    auto &i = *impl_;
    if (i.listener)
        return Status::Error("already_started");
    try {
        BootSockets();
        if (i.config.port) {
            auto name = "executor-host-singleton-" + std::to_string(i.config.port);
#ifdef _WIN32
            SetLastError(0);
            auto mutex = CreateMutexW(nullptr, FALSE, Wide(name).c_str());
            auto err = GetLastError();
            i.singleton.reset(mutex);
            if (!mutex)
                return Status::Error("singleton");
            const bool duplicate = err == ERROR_ALREADY_EXISTS;
#else
            i.singleton = std::make_unique<FileLock>(
                i.config.tool_dir / ("executor-host-" + std::to_string(i.config.port) + ".lock"));
            const bool duplicate = !i.singleton->TryLock();
#endif
            if (duplicate) {
                i.log.Emit("host_refuse_dup");
                return Status::Error("host_refuse_dup");
            }
        }
        auto input = OpenSocket();
        if (!input)
            return Status::Error("socket");
#ifdef _WIN32
        const int yes = 1;
        if (setsockopt(input.get(), SOL_SOCKET, SO_EXCLUSIVEADDRUSE,
                       reinterpret_cast<const char *>(&yes), sizeof(yes)))
            return Status::Error("exclusive_bind");
#endif
        auto addr = Loopback(i.config.port);
        bool bound = false;
        for (int n = 0; n < 20 && !bound; ++n) {
            bound = bind(input.get(), reinterpret_cast<const sockaddr *>(&addr), sizeof(addr)) == 0;
            if (!bound && n < 19)
                std::this_thread::sleep_for(seconds(1));
        }
        if (!bound) {
            i.log.Emit("host_bind_fail");
            return Status::Error("host_bind_fail");
        }
        SockLen len = sizeof(addr);
        if (getsockname(input.get(), reinterpret_cast<sockaddr *>(&addr), &len) ||
            listen(input.get(), 32))
            return Status::Error("listen");
        i.port = ntohs(addr.sin_port);
        if (i.config.require_token) {
            const auto path = i.config.tool_dir / "executor-token.txt";
            if (fs::exists(path)) {
                if (!fs::is_regular_file(fs::symlink_status(path)))
                    return Status::Error("token_file");
                RestrictFileToCurrentUserWin32(path).Require();
                i.token = Trim(ReadFile(path, 1024));
            }
            if (i.token.empty()) {
                i.token = RandomHex(32).Take();
                WriteFileAtomic(path, i.token, true).Require();
            }
        }
        i.stopping = false;
        i.listener = std::move(input);
        for (size_t n = 0; n < i.config.max_workers; ++n)
            i.workers.emplace_back([&i] { i.Work(); });
        i.log.Emit("host_start", "", "pid=" + std::to_string(ProcessId()) + " v" + kExecutorVersion);
        i.ingress = std::thread([&i] { i.Serve(); });
        return {};
    } catch (const std::exception &e) {
        Stop();
        return Status::Error("host_start_failed", e.what());
    }
}
void ExecutorServer::Wait() {
    if (impl_->ingress.joinable())
        impl_->ingress.join();
}
void ExecutorServer::Stop() {
    auto &i = *impl_;
    {
        std::lock_guard<std::mutex> lock(i.queue_mutex);
        i.stopping = true;
    }
    i.queued.notify_all();
    Wait();
    for (auto &worker : i.workers)
        worker.join();
    i.workers.clear();
    i.queue.clear();
    i.listener.reset();
    i.singleton.reset();
}
uint16_t ExecutorServer::Port() const { return impl_->port; }

ExecutorReply ExchangeExecutor(uint16_t port, const Json &request, int64_t timeout_ms) {
    const auto unreachable = ExecutorReply{Envelope(false, "HOST UNREACHABLE: connect"), 2};
    try {
        BootSockets();
        auto socket = OpenSocket();
        if (!socket)
            return unreachable;
        auto addr = Loopback(port);
        const auto s = socket.get();
        if (connect(s, reinterpret_cast<const sockaddr *>(&addr), sizeof(addr))) {
            if (!WouldBlock(SockError()) || !Ready(s, true, steady_clock::now() + seconds(10)))
                return unreachable;
            int error = 0;
            SockLen size = sizeof(error);
            if (getsockopt(s, SOL_SOCKET, SO_ERROR, reinterpret_cast<char *>(&error), &size) || error)
                return unreachable;
        }
        const auto until = steady_clock::now() + milliseconds(timeout_ms);
        std::string payload = request.DumpCompact() + '\n';
        if (!Send(s, payload, until))
            return {Code("unknown", "CLIENT_IO", true), 4};
        std::string response;
        while (Ready(s, false, until)) {
            const auto result = ReadSome(s, response, response_limit);
            if (result == ReadState::complete) {
                auto json = ParseJsonStrict(response);
                if (!json || !json.value->IsObject() || !json.value->Get("ok").IsBool())
                    return {Code("unknown", "BAD_RESPONSE", true), 4};
                const bool ok = json.value->Get("ok").Bool();
                return {json.Take(), ok ? 0 : 1};
            }
            if (result == ReadState::closed)
                return {Code("unknown", "EMPTY_RESPONSE", true), 4};
            if (result == ReadState::oversized)
                return {Code("unknown", "BAD_RESPONSE", true), 4};
        }
        return {Code("unknown", "CLIENT_TIMEOUT", true), 4};
    } catch (const std::exception &) {
        return {Code("unknown", "CLIENT_IO", true), 4};
    }
}
ExecutorReply CallExecutor(const ExecutorConfig &config, Json request) {
    if (!request.IsObject())
        return {Envelope(false, "BAD REQUEST: request must be a JSON object"), 3};
    double seconds = 0;
    try {
        seconds = Timeout(request);
    } catch (const std::exception &) {
        return {Envelope(false, "BAD REQUEST: invalid timeout"), 3};
    }
    request["deadline"] = EpochNow() + seconds;
    auto token = std::string{};
    try {
        token = Trim(ReadFile(config.tool_dir / "executor-token.txt", 1024));
    } catch (const std::exception &) {
    }
    request["token"] = std::move(token);
    return ExchangeExecutor(config.port, request, static_cast<int64_t>((seconds + 15) * 1000));
}
Args NativeArgs(int argc, char **argv) {
#ifdef _WIN32
    (void)argc;
    (void)argv;
    int n = 0;
    struct LocalArgs {
        wchar_t **ptr;
        ~LocalArgs() {
            if (ptr)
                LocalFree(ptr);
        }
    };
    LocalArgs args{CommandLineToArgvW(GetCommandLineW(), &n)};
    if (!args.ptr)
        throw std::runtime_error("CommandLineToArgvW");
    Args result;
    for (int i = 0; i < n; ++i)
        result.push_back(Utf8(args.ptr[i]));
    return result;
#else
    return Args(argv, argv + argc);
#endif
}
fs::path DefaultToolDir(const std::string &argv0) {
#ifdef _WIN32
    std::wstring buffer(32768, L'\0');
    auto n = GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
    if (n && n < buffer.size())
        return fs::path(buffer.substr(0, n)).parent_path();
#else
    std::error_code ec;
    auto binary = fs::read_symlink("/proc/self/exe", ec);
    if (!ec)
        return binary.parent_path();
#endif
    return fs::absolute(fs::u8path(argv0)).parent_path();
}
void ConfigureAgentDesktopHome(const ExecutorConfig &config) {
    if (config.agent_desktop_home.empty())
        return;
#ifdef _WIN32
    if (!SetEnvironmentVariableW(L"AGENT_DESKTOP_HOME", Wide(config.agent_desktop_home).c_str()))
        throw std::runtime_error("set AGENT_DESKTOP_HOME");
#else
    if (setenv("AGENT_DESKTOP_HOME", config.agent_desktop_home.c_str(), 1))
        throw std::runtime_error("set AGENT_DESKTOP_HOME");
#endif
}
} // namespace muselink
