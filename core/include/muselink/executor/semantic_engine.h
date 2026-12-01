#pragma once
#include "muselink/common/json.h"
#include "muselink/executor/process_runner.h"
#include <functional>

namespace muselink {
using Args = std::vector<std::string>;
using AdCaller = std::function<std::pair<bool, Json>(const Args &, int64_t)>;
using IdleWaiter = std::function<std::pair<int64_t, bool>(std::optional<double>)>;
using UiaCaller = std::function<Json(const Json &)>;
std::optional<double> Deadline(const Json &req);
int64_t TimeBudget(const Json &req, int64_t requested_ms);
bool AdIsInput(const Args &args);
bool UiaIsInput(const Json &req);
std::string ClassifyElement(const Json &node);
bool SemanticSuccess(const Json &result);
Json WithWait(Json result, std::pair<int64_t, bool> wait);
Json MakeUiaCall(const Json &req, const fs::path &tool_dir);

class SemanticEngine {
  public:
    SemanticEngine(AdCaller ad, IdleWaiter idle, UiaCaller uia)
        : ad_(std::move(ad)), idle_(std::move(idle)), uia_(std::move(uia)) {}
    Json Run(const Json &req) const;
    Json Seq(const Json &req) const;

  private:
    std::pair<bool, Json> Call(const Json &req, const Args &args, int64_t timeout) const;
    Json Find(const Json &req, const Json &query, bool count) const;
    Json Observe(const Json &req) const;
    Json Resolve(const Json &req) const;
    Json Verify(const Json &req) const;
    Json Act(const Json &req) const;
    Json Recheck(const Json &req) const;
    Json Step(Json req) const;
    AdCaller ad_;
    IdleWaiter idle_;
    UiaCaller uia_;
};
} // namespace muselink
