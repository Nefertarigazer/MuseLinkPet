#include "muselink/common/crypto.h"
#include "muselink/executor/executor_server.h"
#include "muselink/identity/envelope_v3.h"
#include "muselink/mlindex/mailbox_indexer.h"
#include <algorithm>
#include <chrono>
#include <iostream>
#include <sstream>
#ifdef _WIN32
#include <windows.h>
#include <psapi.h>
#endif

using namespace muselink;
using namespace std::chrono;
namespace {
struct Temporary {
    fs::path path = fs::temp_directory_path() / fs::u8path("muselink-bench-" + RandomHex(10).Take());
    Temporary() { fs::create_directory(path); }
    ~Temporary() {
        std::error_code ignored;
        fs::remove_all(path, ignored);
    }
};
Json Memory() {
#ifdef _WIN32
    PROCESS_MEMORY_COUNTERS_EX usage{};
    if (!GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS *>(&usage),
                              sizeof(usage)))
        throw std::runtime_error("GetProcessMemoryInfo");
    return Obj{{"working_set_bytes", usage.WorkingSetSize}, {"private_bytes", usage.PrivateUsage}};
#else
    auto status = ReadFile("/proc/self/status", 65536);
    std::istringstream stream(std::move(status));
    std::string line;
    while (std::getline(stream, line)) {
        if (line.compare(0, 6, "VmRSS:"))
            continue;
        std::istringstream field(line.substr(6));
        int64_t kb = 0;
        if (field >> kb && kb > 0)
            return Obj{{"rss_bytes", kb * 1024}};
    }
    throw std::runtime_error("VmRSS unavailable");
#endif
}
template <class F> Json Measure(int count, F operation) {
    std::vector<double> microseconds;
    microseconds.reserve(static_cast<size_t>(count));
    const auto started = steady_clock::now();
    for (int i = 0; i < count; ++i) {
        const auto before = steady_clock::now();
        operation(i);
        microseconds.push_back(duration<double, std::micro>(steady_clock::now() - before).count());
    }
    const auto total = duration<double>(steady_clock::now() - started).count();
    std::sort(microseconds.begin(), microseconds.end());
    const auto q = [&](size_t p) { return microseconds[((microseconds.size() - 1) * p) / 100]; };
    return Obj{{"count", count},
               {"p50_us", q(50)},
               {"p99_us", q(99)},
               {"ops_per_s", static_cast<double>(count) / total}};
}
Json ExecutorBench(const fs::path &root) {
    auto cfg = ExecutorConfig::Load(root);
    cfg.port = 0;
    ExecutorServer host(cfg);
    host.Start().Require();
    cfg.port = host.Port();
    const auto token = ReadFile(root / "executor-token.txt");
    const Json ping = Obj{{"kind", "ping"}, {"token", token}},
               info = Obj{{"kind", "info"}, {"token", token}};
    auto checked = [&](const Json &request) {
        if (ExchangeExecutor(cfg.port, request, 3000).exit_code != 0)
            throw std::runtime_error("benchmark RPC failed");
    };
    checked(ping);
    checked(info);
    auto idle = Memory();
    auto measured = Measure(1000, [&](int i) { checked(i % 2 == 0 ? ping : info); });
    auto loaded = Memory();
    return Obj{
        {"idle", std::move(idle)}, {"after_1000", std::move(loaded)}, {"rpc", std::move(measured)}};
}
Json IndexBench(const fs::path &root) {
    fs::create_directories(root / "sent");
    fs::create_directories(root / "archive");
    std::string paragraph;
    for (int n = 0; n < 18; ++n)
        paragraph += "例行发布检查记录。已核对签名、消息关联、发布包清单和回退结果。 The mailbox "
                     "retains the request and the final reply. ";
    for (int i = 0; i < 100; ++i) {
        const auto id = "codex_bench_" + std::to_string(i);
        const auto key = "灰度检索" + std::to_string(1000 + i);
        Json request = Obj{{"req_id", id},       {"from", "codex"},
                           {"type", "message"},  {"text", key + " " + paragraph},
                           {"payload", Obj{}},   {"ts", 1794564900 + i},
                           {"reply_protocol", 2}};
        Json reply = Obj{{"req_id", id},        {"seq", 1},      {"from", "muse"},
                         {"status", "ok"},      {"final", true}, {"text", "发布结果确认 " + paragraph},
                         {"ts", 1794565900 + i}};
        WriteFileAtomic(root / "sent" / (id + ".json"), request.DumpCompact()).Require();
        WriteFileAtomic(root / "archive" / (id + ".001.reply.json"), reply.DumpCompact()).Require();
    }
    mlindex::MailboxIndexer index(root);
    const auto start = steady_clock::now();
    auto stats = index.Rebuild();
    const auto duration_ms = duration<double, std::milli>(steady_clock::now() - start).count();
    if (stats.files != 200 || stats.errors)
        throw std::runtime_error("benchmark mailbox did not rebuild");
    mlindex::MailboxReader reader(index.Path());
    auto query = [&](int i) {
        if (reader.Search("灰度检索" + std::to_string(1000 + i % 100), 5).size() != 1)
            throw std::runtime_error("benchmark search missed its fixture");
    };
    query(0);
    double bytes = 0;
    for (auto dir : {"sent", "archive"})
        for (const auto &file : fs::directory_iterator(root / dir))
            bytes += static_cast<double>(file.file_size());
    return Obj{{"files", stats.files},
               {"source_bytes", static_cast<int64_t>(bytes)},
               {"rebuild_ms", duration_ms},
               {"documents_per_s", static_cast<double>(stats.files) * 1000 / duration_ms},
               {"search", Measure(1000, query)}};
}
Json IdentityBench(const fs::path &fixture) {
    using namespace muselink::identity;
    auto vectors = ParseJsonStrict(ReadFile(fixture)).Take();
    auto key = Base64DecodeStrict(vectors.Get("key_b64").String(), 32).Take();
    const auto &outer = vectors.Get("envelope_example");
    const KeyLookup lookup = [&](const std::string &, const std::string &) { return key; };
    return Measure(10000, [&](int) {
        if (VerifyRequest(outer, lookup, 0, {0, 0}, false).digest.empty())
            throw std::runtime_error("benchmark verification failed");
    });
}
} // namespace

int main() {
    try {
        Temporary work;
        auto rpc = ExecutorBench(work.path);
        auto search = IndexBench(work.path / "mail");
        auto identity =
            IdentityBench(fs::u8path(MUSELINK_REPO_ROOT) / "spec/test-vectors/identity.json");
        std::cout << Json(Obj{{"executor_in_process", std::move(rpc)},
                              {"index", std::move(search)},
                              {"identity", std::move(identity)}})
                         .DumpCanonical()
                  << '\n';
        return 0;
    } catch (const std::exception &e) {
        std::cerr << "benchmark: " << e.what() << '\n';
        return 1;
    }
}
