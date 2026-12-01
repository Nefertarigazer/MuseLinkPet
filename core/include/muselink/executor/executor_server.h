#pragma once
#include "muselink/executor/semantic_engine.h"
#include <memory>

namespace muselink {
struct ExecutorConfig {
    fs::path tool_dir;
    std::string agent_desktop_exe, agent_desktop_home;
    uint16_t port = 18744;
    bool require_token = true, allow_shell = false;
    std::vector<std::string> scripts{"muse-shot.ps1", "file-facts.ps1"};
    double user_idle_floor_s = 2.5, user_wait_cap_s = 25;
    size_t events_max_bytes = 5 * 1024 * 1024, max_workers = 8, max_queue_size = 32;
    static ExecutorConfig Load(const fs::path &root);
};
struct ExecutorReply {
    Json response;
    int exit_code;
};
class ExecutorServer {
  public:
    explicit ExecutorServer(ExecutorConfig config);
    ~ExecutorServer();
    ExecutorServer(const ExecutorServer &) = delete;
    ExecutorServer &operator=(const ExecutorServer &) = delete;
    Status Start();
    void Stop();
    void Wait();
    uint16_t Port() const;

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
ExecutorReply CallExecutor(const ExecutorConfig &config, Json request);
ExecutorReply ExchangeExecutor(uint16_t port, const Json &request, int64_t timeout_ms);
Args NativeArgs(int argc, char **argv);
fs::path DefaultToolDir(const std::string &argv0);
void ConfigureAgentDesktopHome(const ExecutorConfig &config);
} // namespace muselink
