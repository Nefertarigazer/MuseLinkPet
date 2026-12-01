#ifdef _WIN32
#include <windows.h>
#else
#include <cerrno>
#include <signal.h>
#include <unistd.h>
#endif
#include "muselink/executor/executor_server.h"
#include "muselink/common/crypto.h"
#include <gtest/gtest.h>
#include <algorithm>
#include <chrono>
#include <fstream>
#include <future>
#include <iostream>
#include <thread>
#include <sstream>

using namespace muselink;
using namespace std::chrono;
namespace {
std::string self;
struct Scratch {
    fs::path dir = fs::temp_directory_path() / fs::u8path("muse-执行-" + RandomHex(8).Take());
    Scratch() { fs::create_directory(dir); }
    ~Scratch() {
        std::error_code ignored;
        fs::remove_all(dir, ignored);
    }
};
Json ReadOut(const Json &response) { return ParseJsonStrict(response.Get("out").String()).Take(); }
ExecutorConfig Local(const fs::path &root) {
    auto config = ExecutorConfig::Load(root);
    config.port = 0;
    config.user_idle_floor_s = 0;
    return config;
}
ProcessResult Cli(const fs::path &root, std::string payload) {
    return RunProcess(
        {{MUSELINK_EXECUTOR_CALL, "--tool-dir", root.u8string(), std::move(payload)}, {}, 5000, 65536});
}
bool Gone(int64_t pid) {
#ifdef _WIN32
    HANDLE handle = OpenProcess(SYNCHRONIZE, FALSE, static_cast<DWORD>(pid));
    if (!handle)
        return GetLastError() == ERROR_INVALID_PARAMETER;
    auto status = WaitForSingleObject(handle, 0);
    CloseHandle(handle);
    return status == WAIT_OBJECT_0;
#else
    return kill(static_cast<pid_t>(pid), 0) < 0 && errno == ESRCH;
#endif
}
bool ExistsWithin(const fs::path &p, milliseconds budget) {
    auto until = steady_clock::now() + budget;
    while (!fs::exists(p) && steady_clock::now() < until)
        std::this_thread::sleep_for(milliseconds(5));
    return fs::exists(p);
}
void ForwardChild(const std::string &pid_file) {
#ifdef _WIN32
    auto command = L"\"" + Wide(self) + L"\" --helper-grand \"" + Wide(pid_file) + L"\"";
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION child{};
    if (!CreateProcessW(nullptr, command.data(), nullptr, nullptr, TRUE, 0, nullptr, nullptr, &si,
                        &child))
        std::exit(7);
    CloseHandle(child.hThread);
    WaitForSingleObject(child.hProcess, INFINITE);
    CloseHandle(child.hProcess);
#else
    auto child = fork();
    if (!child) {
        execl(self.c_str(), self.c_str(), "--helper-grand", pid_file.c_str(),
              static_cast<char *>(nullptr));
        _exit(7);
    }
    if (child < 0)
        std::exit(7);
    sleep(60);
#endif
}
} // namespace

TEST(Executor, AuthAndAllowlistGates) {
    Scratch scratch;
    auto cfg = Local(scratch.dir);
    WriteFileAtomic(scratch.dir / "muse-shot.ps1", "# inert").Require();
    WriteFileAtomic(scratch.dir / "ui-language.txt", "zh-Hant").Require();
    ExecutorServer server(cfg);
    ASSERT_TRUE(server.Start().ok);
    cfg.port = server.Port();
    const auto secret = ReadFile(scratch.dir / "executor-token.txt");
    EXPECT_EQ(secret.size(), 64U);
    EXPECT_EQ(ExchangeExecutor(cfg.port, Obj{{"kind", "ping"}}, 1000).response.Get("out").String(),
              "AUTH_FAILED");
    EXPECT_EQ(ExchangeExecutor(cfg.port, Obj{{"kind", "ping"}, {"token", "secret-from-caller"}}, 1000)
                  .response.Get("out")
                  .String(),
              "AUTH_FAILED");
    EXPECT_NE(
        CallExecutor(cfg, Obj{{"kind", "shell"}}).response.Get("out").String().find("SHELL_DISABLED"),
        std::string::npos);
    for (const auto *name : {"evil.ps1", "../muse-shot.ps1", "..\\muse-shot.ps1"}) {
        const auto reply = CallExecutor(cfg, Obj{{"kind", "script"}, {"name", name}});
        EXPECT_EQ(reply.exit_code, 1);
        EXPECT_NE(reply.response.Get("out").String().find("SCRIPT_NOT_ALLOWED"), std::string::npos);
    }
    auto phrase = std::string("  执行\n\t");
    for (int i = 0; i < 70; ++i)
        phrase += "😀";
    const auto phase = CallExecutor(cfg, Obj{{"kind", "phase"}, {"text", phrase}});
    ASSERT_EQ(phase.exit_code, 0);
    EXPECT_EQ(ReadOut(phase.response).Get("status").String(), "ok");
    auto info = CallExecutor(cfg, Obj{{"kind", "info"}}).response;
    EXPECT_EQ(info.Get("locale").Get("ui").String(), "zh-Hant");
    EXPECT_EQ(ReadOut(info).Get("locale"), info.Get("locale"));
    EXPECT_EQ(ReadOut(info).Get("version").String(), kExecutorVersion);
    EXPECT_EQ(ReadOut(info).Get("engine").String(), "cpp17");
    const auto eventlog = ReadFile(scratch.dir / "executor-events.jsonl");
    EXPECT_EQ(eventlog.find(secret), eventlog.npos);
    EXPECT_EQ(eventlog.find("secret-from-caller"), eventlog.npos);
    auto lines = std::istringstream(eventlog);
    std::string line;
    bool phase_found = false;
    int auth_failures = 0;
    while (std::getline(lines, line)) {
        auto event = ParseJsonStrict(line).Take();
        if (event.Get("type").String() == "auth_fail")
            ++auth_failures;
        if (event.Get("type").String() != "phase")
            continue;
        phase_found = true;
        auto shown = event.Get("text").String();
        EXPECT_EQ(Utf8Length(shown), 60U);
        EXPECT_EQ(shown.find('\n'), shown.npos);
        EXPECT_TRUE(event.Get("job").String().empty());
        EXPECT_EQ(event.Get("ts").String().size(), 25U);
    }
    EXPECT_TRUE(phase_found);
    EXPECT_EQ(auth_failures, 2);
    EXPECT_TRUE(AdIsInput({"new-command"}));
    EXPECT_TRUE(AdIsInput({"snapshot", "--headed"}));
    EXPECT_FALSE(AdIsInput({"snapshot"}));
}
TEST(Executor, SingleInstanceReleasesItsGuardOnStop) {
    Scratch scratch;
    auto config = Local(scratch.dir);
    {
        ExecutorServer probe(config);
        ASSERT_TRUE(probe.Start().ok);
        config.port = probe.Port();
    }
    ExecutorServer first(config), second(config);
    ASSERT_TRUE(first.Start().ok);
    EXPECT_EQ(second.Start().code, "host_refuse_dup");
    second.Stop();
    first.Stop();
    EXPECT_TRUE(second.Start().ok);
}
TEST(Executor, SemanticAndSeqStateMachines) {
    bool targeted = false;
    std::string delivery = "delivered_unverified";
    int actions = 0, idle_calls = 0;
    bool unless_present = true;
    SemanticEngine sem(
        [&](const Args &args, int64_t budget) -> std::pair<bool, Json> {
            EXPECT_GT(budget, 0);
            if (args.front() == "find") {
                if (std::find(args.begin(), args.end(), "--count") != args.end())
                    return {true, Obj{{"data", Obj{{"count", unless_present ? 1 : 0}}}}};
                if (std::find(args.begin(), args.end(), "missing") != args.end())
                    return {true, Obj{{"data", Obj{{"matches", Arr{}}}}}};
                return {true,
                        Obj{{"data", Obj{{"matches", Arr{Obj{{"ref_id", "r1"}, {"name", "target"}}}}}}}};
            }
            if (args.front() == "press") {
                targeted = args == Args{"press", "return", "--app", "target-app", "--session", "sem"};
                ++actions;
                return {true, Obj{{"data", Obj{{"disposition", Obj{{"delivery", delivery}}}}}}};
            }
            return {false, Json{}};
        },
        [&](auto) {
            ++idle_calls;
            return std::make_pair(int64_t{24}, true);
        },
        [](const Json &) {
            return Obj{{"status", "ok"}};
        });
    Json press = Obj{{"verb", "act"}, {"action", "press"}, {"app", "target-app"}};
    EXPECT_EQ(sem.Run(press).Get("effect").String(), "delivered_unverified");
    EXPECT_TRUE(targeted);
    delivery = "delivered_verified";
    EXPECT_EQ(sem.Run(press).Get("effect").String(), "verified");
    delivery = "delivery_uncertain";
    auto uncertain = sem.Run(press);
    EXPECT_EQ(uncertain.Get("status").String(), "unknown");
    EXPECT_EQ(uncertain.Get("recheck").Get("status").String(), "still_present");
    auto retry = press;
    retry["alternatives"] = Arr{press};
    auto previous_actions = actions;
    EXPECT_EQ(sem.Seq(Obj{{"steps", Arr{retry}}}).Get("stopped_at").Int(-1), 0);
    EXPECT_EQ(actions, previous_actions + 1);
    delivery = "delivered_verified";
    Json fail = Obj{{"verb", "resolve"}, {"query", Obj{{"name", "missing"}}}};
    auto first = fail;
    first["alternatives"] = Arr{fail, press};
    auto seq = sem.Seq(Obj{{"steps", Arr{first}}});
    ASSERT_TRUE(SemanticSuccess(seq));
    ASSERT_TRUE(seq.Get("steps").IsArray());
    EXPECT_EQ(seq.Get("steps").Items().front().Get("prior_attempts").Items().size(), 2U);
    Json condition = press;
    condition["verb"] = "act_if";
    auto before_wait = idle_calls;
    seq = sem.Seq(Obj{{"steps", Arr{condition}}});
    EXPECT_EQ(seq.Get("steps").Items().front().Get("skipped").String(), "condition_present");
    EXPECT_EQ(idle_calls, before_wait);
    unless_present = false;
    EXPECT_TRUE(SemanticSuccess(sem.Seq(Obj{{"steps", Arr{condition}}})));
    EXPECT_EQ(idle_calls, before_wait + 1);
    press["nth"] = -1;
    EXPECT_EQ(sem.Run(press).Get("error").String(), "NTH_OUT_OF_RANGE");
}
TEST(Executor, DualDeadlinesDropExpiredWork) {
    Scratch scratch;
    auto cfg = Local(scratch.dir);
    cfg.agent_desktop_exe = self;
    cfg.max_workers = 1;
    cfg.max_queue_size = 1;
    ExecutorServer server(cfg);
    ASSERT_TRUE(server.Start().ok);
    cfg.port = server.Port();
    const auto token = ReadFile(scratch.dir / "executor-token.txt");
    const auto marker = scratch.dir / "running";
    auto active = std::async(std::launch::async, [&]() {
        return ExchangeExecutor(cfg.port,
                                Obj{{"kind", "ad"},
                                    {"token", token},
                                    {"timeout", 0.7},
                                    {"argv", Arr{"--helper-slow", marker.u8string()}}},
                                3000);
    });
    ASSERT_TRUE(ExistsWithin(marker, milliseconds(1000)));
    auto skipped = scratch.dir / "expired";
    auto queued = std::async(std::launch::async, [&]() {
        return ExchangeExecutor(cfg.port,
                                Obj{{"kind", "ad"},
                                    {"token", token},
                                    {"deadline", EpochNow() + 0.15},
                                    {"argv", Arr{"--helper-touch", skipped.u8string()}}},
                                3000);
    });
    std::this_thread::sleep_for(milliseconds(80));
    EXPECT_EQ(CallExecutor(cfg, Obj{{"kind", "ping"}}).response.Get("status").String(), "busy");
    EXPECT_EQ(active.get().response.Get("status").String(), "unknown");
    auto expired = ReadOut(queued.get().response);
    EXPECT_EQ(expired.Get("status").String(), "expired");
    EXPECT_FALSE(fs::exists(skipped));
    auto direct =
        ReadOut(ExchangeExecutor(
                    cfg.port, Obj{{"kind", "seq"}, {"token", token}, {"deadline", EpochNow() - 1}}, 1500)
                    .response);
    EXPECT_EQ(direct.Get("error").String(), "DEADLINE_PASSED");

    auto lock_config = Local(scratch.dir);
    lock_config.tool_dir = scratch.dir / "locks";
    fs::create_directory(lock_config.tool_dir);
    lock_config.agent_desktop_exe = self;
    ExecutorServer concurrent(lock_config);
    ASSERT_TRUE(concurrent.Start().ok);
    lock_config.port = concurrent.Port();
    const auto active_lock = scratch.dir / "lock-held";
    auto held = std::async(std::launch::async, [&]() {
        return CallExecutor(lock_config, Obj{{"kind", "ad"},
                                             {"timeout", 0.6},
                                             {"argv", Arr{"--helper-slow", active_lock.u8string()}}});
    });
    ASSERT_TRUE(ExistsWithin(active_lock, milliseconds(1000)));
    auto miss = CallExecutor(
        lock_config,
        Obj{{"kind", "ad"}, {"timeout", 0.12}, {"argv", Arr{"--helper-touch", skipped.u8string()}}});
    EXPECT_EQ(ReadOut(miss.response).Get("status").String(), "expired");
    EXPECT_FALSE(fs::exists(skipped));
    EXPECT_EQ(held.get().response.Get("status").String(), "unknown");
}
TEST(Executor, PipeFlood5MBZeroDeadlock) {
    const auto result = RunProcess({{self, "--helper-flood"}, {}, 5000, 512 * 1024});
    EXPECT_EQ(result.state, TriState::kVerified) << result.host_error;
    EXPECT_EQ(result.stdout_text.size(), 512U * 1024);
    EXPECT_EQ(result.stderr_text.size(), 512U * 1024);
    EXPECT_TRUE(result.output_truncated);
    EXPECT_LT(result.elapsed_ms, 5000);
}
TEST(Executor, GrandchildProcessTreeTimeoutKill) {
    Scratch scratch;
    auto marker = scratch.dir / "grandchild";
    auto result = RunProcess({{self, "--helper-child", marker.u8string()}, {}, 650, 65536});
    ASSERT_TRUE(result.timed_out) << result.host_error;
    EXPECT_EQ(result.state, TriState::kUnknown);
    EXPECT_GE(result.elapsed_ms, 600);
    EXPECT_LT(result.elapsed_ms, 3000);
    ASSERT_TRUE(fs::exists(marker));
    auto pid = std::stoll(ReadFile(marker));
    auto until = steady_clock::now() + milliseconds(200);
    while (!Gone(pid) && steady_clock::now() < until)
        std::this_thread::sleep_for(milliseconds(10));
    EXPECT_TRUE(Gone(pid));
}
TEST(Executor, LoopbackClientServerExitCodes) {
    Scratch scratch;
    auto cfg = Local(scratch.dir);
    cfg.agent_desktop_exe = self;
    ExecutorServer server(cfg);
    ASSERT_TRUE(server.Start().ok);
    cfg.port = server.Port();
    WriteFileAtomic(scratch.dir / "muselink.json",
                    Json(Obj{{"executor", Obj{{"port", cfg.port}}}}).DumpCompact())
        .Require();
    EXPECT_EQ(Cli(scratch.dir, Base64Encode(R"({"kind":"ping"})")).exit_code, 0);
    EXPECT_EQ(Cli(scratch.dir, Base64Encode(R"({"kind":"what"})")).exit_code, 1);
    EXPECT_EQ(Cli(scratch.dir, Base64Encode("{")).exit_code, 3);
    const auto token = ReadFile(scratch.dir / "executor-token.txt");
    auto slow = ExchangeExecutor(cfg.port,
                                 Obj{{"kind", "ad"},
                                     {"argv", Arr{"--helper-slow", (scratch.dir / "wait").u8string()}},
                                     {"token", token},
                                     {"timeout", 0.5}},
                                 100);
    EXPECT_EQ(slow.exit_code, 4);
    EXPECT_EQ(ReadOut(slow.response).Get("error").String(), "CLIENT_TIMEOUT");
    server.Stop();
    EXPECT_EQ(Cli(scratch.dir, Base64Encode(R"({"kind":"ping"})")).exit_code, 2);
}

int main(int argc, char **argv) {
    const auto args = NativeArgs(argc, argv);
    self = (DefaultToolDir(args.front()) / fs::u8path(args.front()).filename()).u8string();
    if (args.size() >= 2 && args[1] == "--helper-flood") {
        const auto block = std::string(16384, 'x');
        for (int i = 0; i < 160; ++i) {
            std::cout.write(block.data(), static_cast<std::streamsize>(block.size()));
            std::cerr.write(block.data(), static_cast<std::streamsize>(block.size()));
        }
        return 0;
    }
    if (args.size() == 3 && args[1] == "--helper-child") {
        ForwardChild(args[2]);
        return 0;
    }
    if (args.size() == 3 &&
        (args[1] == "--helper-grand" || args[1] == "--helper-touch" || args[1] == "--helper-slow")) {
        WriteFileAtomic(fs::u8path(args[2]), std::to_string(ProcessId())).Require();
        if (args[1] != "--helper-touch")
            std::this_thread::sleep_for(seconds(60));
        return 0;
    }
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
