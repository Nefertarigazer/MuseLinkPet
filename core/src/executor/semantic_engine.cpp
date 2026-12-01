#include "muselink/executor/semantic_engine.h"
#include "muselink/common/crypto.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <set>
#include <thread>

namespace muselink {
namespace {
const std::set<std::string> read_only{
    "list-windows", "list-apps", "list-surfaces", "snapshot",      "find",        "get",     "is",
    "screenshot",   "status",    "wait",          "skills",        "permissions", "version", "help",
    "--help",       "-h",        "--version",     "clipboard-get", "session"};
const std::set<std::string> ref_actions{"click",  "focus", "expand",  "collapse",
                                        "toggle", "check", "uncheck", "scroll-to"};
const std::set<std::string> decorative{"image", "statictext", "text", "separator", "spacer"};
std::string Label(const Json &item, const char *first, const char *second) {
    auto value = item.Get(first).String();
    return value.empty() ? item.Get(second).String() : value;
}
Arr List(const Json &j) { return j.IsArray() ? j.Items() : Arr{}; }
std::string Surface(const Json &req) {
    auto s = req.Get("surface").String();
    return s.empty() ? "window" : s;
}
Args Scoped(const char *verb, const Json &req) {
    Args a{verb, "--app", req.Get("app").String(), "--session", "sem"};
    if (!req.Get("surface").String().empty())
        a.insert(a.end(), {"--surface", req.Get("surface").String()});
    return a;
}
void QueryArgs(Args &a, const Json &q) {
    const std::pair<const char *, const char *> fields[] = {{"name", "--name"},
                                                            {"role", "--role"},
                                                            {"value", "--value"},
                                                            {"text", "--text"},
                                                            {"description", "--description"},
                                                            {"native_id", "--native-id"}};
    for (const auto &[key, flag] : fields) {
        const auto &f = q.Get(key);
        if (f.IsNull() || (f.IsString() && f.String().empty()) || (f.IsBool() && !f.Bool()))
            continue;
        a.insert(a.end(), {flag, f.IsString() ? f.String() : f.DumpCompact()});
    }
    if (q.Get("exact").Bool())
        a.push_back("--exact");
}
std::string Joined(const Arr &list, size_t offset = 0) {
    std::string text;
    for (size_t i = offset; i < list.size(); ++i) {
        if (i != offset)
            text += " > ";
        text += list[i].String();
    }
    return text;
}
std::string Error(const Json &response) { return response.Get("error").Get("code").String(); }
Json Failure(const char *verb, std::string code, const char *status = "fail") {
    return Obj{{"status", status}, {"verb", verb}, {"error", std::move(code)}};
}
Json Expired() { return Obj{{"status", "expired"}, {"error", "DEADLINE_PASSED"}}; }
Arr First(Arr list, size_t cap) {
    if (list.size() > cap)
        list.resize(cap);
    return list;
}
Json Digest(const Json &m) {
    if (!m.IsObject())
        return Obj{{"raw", Utf8Clip(m.DumpCompact(), 200)}, {"kind", "decorative"}};
    Obj d{{"kind", ClassifyElement(m)}};
    for (auto key :
         {"ref_id", "ref", "name", "role", "control_type", "bounds", "available_actions", "interactive"})
        if (!m.Get(key).IsNull())
            d.emplace(key, m.Get(key));
    auto path = List(m.Get("path"));
    if (path.size() > 4)
        path.erase(path.begin(), path.end() - 4);
    if (m.Get("path").IsArray())
        d.emplace("path", std::move(path));
    return d;
}
Json Delivery(const Json &data) {
    for (auto holder : {"data", "error"}) {
        const auto &delivery = data.Get(holder).Get("disposition");
        if (delivery.IsObject())
            return delivery.Get("delivery");
        if (delivery.IsString())
            return delivery;
    }
    return {};
}
void Walk(const Json &node, Arr &flat, Arr &trail, int &omitted) {
    if (!node.IsObject() || flat.size() >= 120)
        return;
    auto name = node.Get("name").String();
    const auto role = Label(node, "role", "control_type");
    Arr actions;
    if (node.Get("available_actions").IsArray()) {
        for (const auto &value : node.Get("available_actions").Items()) {
            const auto action = value.String();
            if (action != "ScrollTo" && action != "SetFocus" && action != "Scroll")
                actions.push_back(value);
        }
    }
    if (actions.empty() && (role == "statictext" || role == "text") && Utf8Length(name) > 48) {
        ++omitted;
        name.clear();
    }
    if (!actions.empty() || !name.empty()) {
        Obj entry{{"name", Utf8Clip(name, 48)},
                  {"_path", Joined(trail, trail.size() > 2 ? trail.size() - 2 : 0)}};
        for (auto key : {"role", "control_type"})
            if (!node.Get(key).IsNull())
                entry.emplace(key, node.Get(key));
        if (!actions.empty())
            entry.emplace("actions", std::move(actions));
        flat.emplace_back(std::move(entry));
    }
    if (!name.empty())
        trail.emplace_back(name);
    if (node.Get("children").IsArray())
        for (const auto &next : node.Get("children").Items())
            Walk(next, flat, trail, omitted);
    if (!name.empty())
        trail.pop_back();
}
} // namespace

std::optional<double> Deadline(const Json &req) {
    const auto &d = req.Get("deadline");
    return d.IsNumber() ? std::optional<double>(d.Number()) : std::nullopt;
}
int64_t TimeBudget(const Json &req, int64_t requested_ms) {
    const auto deadline = Deadline(req);
    if (!deadline)
        return requested_ms;
    const double remain = (*deadline - EpochNow()) * 1000;
    return static_cast<int64_t>(std::clamp(remain, 0., static_cast<double>(requested_ms)));
}
bool AdIsInput(const Args &args) {
    return !args.empty() && (read_only.count(args.front()) == 0 ||
                             std::find(args.begin(), args.end(), "--headed") != args.end());
}
bool UiaIsInput(const Json &r) {
    auto op = r.Get("op").String();
    return op == "focus" || op == "invoke";
}
std::string ClassifyElement(const Json &m) {
    if (!m.IsObject())
        return "decorative";
    if (!Label(m, "ref_id", "ref").empty())
        return "operable";
    auto role = Label(m, "role", "control_type");
    for (auto &c : role)
        if (c >= 'A' && c <= 'Z')
            c = static_cast<char>(c + 32);
    if (m.Get("interactive").IsBool() && !m.Get("interactive").Bool() && decorative.count(role))
        return "decorative";
    return "no_ref";
}
bool SemanticSuccess(const Json &r) {
    auto s = r.Get("status").String();
    return s == "ok" || s == "resolved";
}
Json WithWait(Json result, std::pair<int64_t, bool> wait) {
    if (wait.first)
        result["user_wait_ms"] = wait.first;
    if (wait.second)
        result["user_active"] = true;
    return result;
}

std::pair<bool, Json> SemanticEngine::Call(const Json &req, const Args &args, int64_t timeout) const {
    const auto budget = TimeBudget(req, timeout);
    if (budget <= 0)
        return {false, Obj{{"error", Obj{{"code", "DEADLINE_PASSED"}}}}};
    return ad_(args, budget);
}
Json SemanticEngine::Find(const Json &req, const Json &query, bool count) const {
    auto budget = req.Get("find_timeout_ms").Int(30000);
    if (budget < 1000 || budget > 50000)
        budget = 30000;
    budget = std::max<int64_t>(1000, TimeBudget(req, budget + 5000) - 5000);
    auto args = Scoped("find", req);
    if (count)
        args.push_back("--count");
    else
        args.insert(args.end(), {"--limit", "50"});
    args.insert(args.end(), {"--timeout-ms", std::to_string(budget)});
    QueryArgs(args, query);
    auto [ok, response] = Call(req, args, budget + 15000);
    (void)ok;
    const auto &data = response.Get("data");
    if (count && data.Get("count").IsInt())
        return Obj{{"count", data.Get("count")}};
    if (!count && data.IsObject()) {
        auto matches = List(data.Get("matches"));
        const auto contains = query.Get("path_contains").String();
        const auto excludes = query.Get("path_excludes").String();
        matches.erase(std::remove_if(matches.begin(), matches.end(),
                                     [&](const auto &match) {
                                         auto path = Joined(List(match.Get("path")));
                                         return (!contains.empty() &&
                                                 path.find(contains) == path.npos) ||
                                                (!excludes.empty() && path.find(excludes) != path.npos);
                                     }),
                      matches.end());
        return Obj{{"matches", std::move(matches)}};
    }
    return Obj{{"error", Error(response)}};
}
Json SemanticEngine::Observe(const Json &req) const {
    const auto mode = req.Get("mode").String("skeleton");
    auto args = Scoped("snapshot", req);
    if (mode == "skeleton")
        args.push_back("--skeleton");
    auto [ok, response] = Call(req, args, 45000);
    const auto &data = response.Get("data");
    if (!ok || !data.IsObject()) {
        auto code = Error(response);
        auto result = Failure("observe", code.empty() ? "SNAPSHOT_FAILED" : code,
                              code == "HOST_TIMEOUT" ? "unknown" : "fail");
        result["message"] = response.IsString() ? Utf8Clip(response.String(), 200)
                                                : response.Get("error").Get("message").String();
        return result;
    }
    Json result = Obj{{"status", "ok"},
                      {"verb", "observe"},
                      {"app", req.Get("app")},
                      {"mode", mode},
                      {"surface", Surface(req)}};
    for (auto key : {"snapshot_id", "complete", "ref_count", "nodes_observed"})
        result[key] = data.Get(key);
    if (mode != "digest") {
        result["tree"] = data.Get("tree");
        return result;
    }
    Arr flat, trail;
    int omitted = 0;
    Walk(data.Get("tree"), flat, trail, omitted);
    std::map<std::string, size_t> frequency;
    for (const auto &node : flat)
        ++frequency[node.Get("name").String()];
    for (auto &node : flat) {
        const auto path = node.Get("_path").String();
        node.Fields().erase("_path");
        const auto name = node.Get("name").String();
        if (!path.empty() && (name.empty() || frequency[name] > 1))
            node["path"] = path;
    }
    result["elements_shown"] = flat.size();
    result["elements"] = std::move(flat);
    result["text_nodes_omitted"] = omitted;
    return result;
}
Json SemanticEngine::Resolve(const Json &req) const {
    const auto reply = Find(req, req.Get("query"), false);
    if (!reply.Has("matches")) {
        auto err = reply.Get("error").String();
        return Failure("resolve", err.empty() ? "FIND_FAILED" : err,
                       err.empty() || err == "HOST_TIMEOUT" ? "unknown" : "fail");
    }
    Arr all, ops;
    for (const auto &item : reply.Get("matches").Items()) {
        all.push_back(Digest(item));
        if (all.back().Get("kind").String() == "operable")
            ops.push_back(all.back());
    }
    Json result = Obj{{"verb", "resolve"},
                      {"count", all.size()},
                      {"operable_count", ops.size()},
                      {"surface", Surface(req)}};
    if (all.empty())
        result["status"] = "not_found";
    else if (ops.empty()) {
        result["status"] = "not_operable";
        result["matches"] = First(std::move(all), 8);
    } else if (ops.size() == 1) {
        result["status"] = "resolved";
        result["match"] = ops.front();
    } else {
        result["status"] = "ambiguous";
        result["other_matches"] = all.size() - ops.size();
        result["candidates"] = First(std::move(ops), 8);
    }
    return result;
}
Json SemanticEngine::Verify(const Json &req) const {
    const auto result = Find(req, req.Get("query"), true);
    const auto &count = result.Get("count");
    if (!count.IsInt()) {
        auto err = result.Get("error").String();
        return Failure("verify", err.empty() ? "COUNT_FAILED" : err,
                       err.empty() || err == "HOST_TIMEOUT" ? "unknown" : "fail");
    }
    const auto should = req.Get("should").String("present");
    const bool met = should == "present" ? count.Int() >= 1 : count.Int() == 0;
    return Obj{
        {"status", met ? "ok" : "fail"}, {"verb", "verify"}, {"should", should}, {"count", count}};
}
Json SemanticEngine::Recheck(const Json &req) const {
    auto find = Find(req, req.Get("query"), false);
    if (!find.Has("matches"))
        return Obj{{"status", "find_failed"}};
    const auto &matches = find.Get("matches").Items();
    const auto count = std::count_if(matches.begin(), matches.end(),
                                     [](const auto &m) { return ClassifyElement(m) == "operable"; });
    return Obj{{"count", matches.size()},
               {"operable_count", count},
               {"status", count ? "still_present" : "gone_or_inoperable"}};
}
Json SemanticEngine::Act(const Json &req) const {
    const auto reply = Find(req, req.Get("query"), false);
    if (!reply.Has("matches")) {
        auto code = reply.Get("error").String();
        return Failure("act", code.empty() ? "FIND_FAILED" : code,
                       code.empty() || code == "HOST_TIMEOUT" ? "unknown" : "fail");
    }
    Arr all, ops;
    for (const auto &item : reply.Get("matches").Items()) {
        all.push_back(Digest(item));
        if (all.back().Get("kind").String() == "operable")
            ops.push_back(all.back());
    }
    const auto surface = Surface(req);
    const auto &nth = req.Get("nth");
    if (all.empty())
        return Obj{{"status", "fail"}, {"verb", "act"}, {"error", "NOT_FOUND"}, {"surface", surface}};
    if (ops.empty())
        return Obj{{"status", "fail"},
                   {"verb", "act"},
                   {"error", "NOT_OPERABLE"},
                   {"count", all.size()},
                   {"matches", First(std::move(all), 8)},
                   {"surface", surface}};
    if (ops.size() > 1 && nth.IsNull())
        return Obj{{"status", "fail"},
                   {"verb", "act"},
                   {"error", "AMBIGUOUS"},
                   {"count", ops.size()},
                   {"candidates", First(ops, 8)},
                   {"surface", surface}};
    if (!nth.IsNull() &&
        (!nth.IsInt() || nth.Int() < 0 || static_cast<uint64_t>(nth.Int()) >= ops.size()))
        return Obj{
            {"status", "fail"}, {"verb", "act"}, {"error", "NTH_OUT_OF_RANGE"}, {"count", ops.size()}};
    const auto target = ops[static_cast<size_t>(nth.Int())];
    const auto action = req.Get("action").String("click");
    const auto app = req.Get("app").String();
    Args args;
    int64_t timeout = 20000;
    if (action == "press") {
        args = {"press", req.Get("key").String("return"), "--app", app, "--session", "sem"};
        timeout = 30000;
    } else if (ref_actions.count(action)) {
        args = {action, Label(target, "ref_id", "ref"), "--session", "sem"};
    } else
        return Failure("act", "UNSUPPORTED_ACTION " + action);
    const auto [ok, data] = Call(req, args, timeout);
    const auto delivery = Delivery(data);
    const auto dv = delivery.String();
    Json result = Obj{{"status", "ok"}, {"verb", "act"}, {"target", target}};
    if (!delivery.IsNull())
        result["delivery_value"] = delivery;
    if (!ok) {
        auto code = Error(data);
        if (code == "DEADLINE_PASSED")
            return Expired();
        const bool uncertain = code == "STALE_REF" || code == "HOST_TIMEOUT" ||
                               (!delivery.IsNull() && dv != "not_delivered");
        result["status"] = uncertain ? "unknown" : "fail";
        result["error"] = code.empty() ? "ACTION_FAILED" : code;
        result["message"] =
            data.IsString() ? Utf8Clip(data.String(), 200) : data.Get("error").Get("message").String();
        if (uncertain)
            result["recheck"] = Recheck(req);
        return result;
    }
    result["action"] = action;
    const auto &info = data.Get("data");
    if (!info.Get("disposition").IsNull())
        result["delivery"] = info.Get("disposition");
    if (!info.Get("post_state").IsNull())
        result["post_state"] = info.Get("post_state");
    if (dv == "delivery_uncertain") {
        result["status"] = "unknown";
        result["error"] = "DELIVERY_UNCERTAIN";
        result["effect"] = "uncertain";
        result["recheck"] = Recheck(req);
        return result;
    }
    const auto &expect = req.Get("expect");
    const auto text = expect.Get("text").String();
    if (!text.empty()) {
        const auto [met, ignored] = Call(
            req, {"wait", "--text", text, "--app", app, "--session", "sem", "--timeout", "8000"}, 15000);
        (void)ignored;
        result["expect"] = Obj{{"text", text}, {"met", met}};
        if (!met) {
            result["status"] = "fail";
            result["error"] = "EXPECT_TEXT_NOT_SEEN";
        }
    } else if (expect.Get("query").IsObject() && !expect.Get("query").Fields().empty()) {
        const auto find = Find(req, expect.Get("query"), true);
        const auto &count = find.Get("count");
        const auto should = expect.Get("should").String("present");
        const bool met = count.IsInt() && (should == "present" ? count.Int() >= 1 : count.Int() == 0);
        result["expect"] = Obj{{"should", should}, {"count", count}, {"met", met}};
        if (!met) {
            result["status"] = "fail";
            result["error"] = "EXPECT_NOT_MET";
        }
    }
    if (SemanticSuccess(result))
        result["effect"] = result.Get("expect").Get("met").Bool() || dv == "delivered_verified"
                               ? "verified"
                               : "delivered_unverified";
    return result;
}
Json SemanticEngine::Run(const Json &req) const {
    const auto verb = req.Get("verb").String();
    if (const auto d = Deadline(req); d && *d <= EpochNow())
        return Expired();
    if (verb == "observe")
        return Observe(req);
    if (verb == "resolve")
        return Resolve(req);
    if (verb == "verify")
        return Verify(req);
    if (verb == "act")
        return Act(req);
    return Obj{{"status", "fail"}, {"error", "unknown verb " + verb}};
}
Json SemanticEngine::Step(Json req) const {
    const auto verb = req.Get("verb").String();
    if (Deadline(req).value_or(EpochNow() + 1) <= EpochNow())
        return Expired();
    if (verb == "sleep") {
        auto ms = req.Get("ms").Int();
        if (ms < 0 || ms > 86400000)
            return Failure("sleep", "BAD_SLEEP");
        auto budget = TimeBudget(req, ms);
        std::this_thread::sleep_for(std::chrono::milliseconds(budget));
        return budget < ms ? Expired()
                           : Json(Obj{{"status", "ok"}, {"verb", "sleep"}, {"slept_ms", ms}});
    }
    if (verb == "act_if") {
        const auto result = Find(req, req.Get("unless"), true);
        const auto &count = result.Get("count");
        if (!count.IsInt())
            return Failure("act_if", result.Get("error").String().empty()
                                         ? "COUNT_FAILED"
                                         : result.Get("error").String());
        if (count.Int() >= 1)
            return Obj{{"status", "ok"},
                       {"verb", "act_if"},
                       {"skipped", "condition_present"},
                       {"unless_count", count}};
        req["verb"] = "act";
        req.Fields().erase("unless");
    }
    const bool uia = req.Get("kind").String() == "uia";
    std::pair<int64_t, bool> wait{};
    if (uia ? UiaIsInput(req) : req.Get("verb").String() == "act")
        wait = idle_(Deadline(req));
    if (Deadline(req).value_or(EpochNow() + 1) <= EpochNow())
        return Expired();
    return WithWait(uia ? uia_(req) : Run(req), wait);
}
Json SemanticEngine::Seq(const Json &req) const {
    Arr results;
    auto status = std::string("ok");
    Json stopped;
    const auto deadline = Deadline(req);
    for (const auto &step : List(req.Get("steps"))) {
        Arr attempts{step};
        auto alternatives = List(step.Get("alternatives"));
        attempts.insert(attempts.end(), alternatives.begin(), alternatives.end());
        Arr prior;
        Json result;
        for (size_t i = 0; i < attempts.size(); ++i) {
            auto sub = attempts[i];
            if (sub.IsObject()) {
                auto step_deadline = Deadline(sub);
                if (deadline && (!step_deadline || *deadline < *step_deadline))
                    sub["deadline"] = *deadline;
                sub.Fields().erase("alternatives");
                result = Step(std::move(sub));
            } else
                result = Obj{{"status", "fail"}, {"error", "BAD_STEP"}};
            result["attempt"] = i;
            const auto state = result.Get("status").String();
            // An uncertain delivery may already have acted. Alternatives are only safe after a known
            // failure.
            if (SemanticSuccess(result) || i + 1 == attempts.size() || state == "unknown" ||
                state == "expired")
                break;
            prior.emplace_back(
                Obj{{"attempt", i}, {"status", result.Get("status")}, {"error", result.Get("error")}});
        }
        if (!prior.empty())
            result["prior_attempts"] = std::move(prior);
        if (!SemanticSuccess(result)) {
            const auto state = result.Get("status").String();
            status = state == "expired" ? "expired" : "fail";
            stopped = results.size();
        }
        results.push_back(std::move(result));
        if (!stopped.IsNull())
            break;
    }
    return Obj{
        {"status", status}, {"verb", "seq"}, {"steps", std::move(results)}, {"stopped_at", stopped}};
}

Json MakeUiaCall(const Json &req, const fs::path &root) {
    static const std::set<std::string> ops{"locate", "focus", "invoke", "read_text", "focused"};
    const auto op = req.Get("op").String();
    if (!ops.count(op))
        return Obj{{"status", "fail"}, {"error", "unknown uia op " + op}};
    auto timeout = TimeBudget(
        req, static_cast<int64_t>(1000 * std::clamp(req.Get("timeout").Number(20), 0.001, 30.)));
    if (!timeout)
        return Expired();
    const auto tag = std::to_string(ProcessId()) + "-" + RandomHex(12).Take();
    struct Cleanup {
        fs::path in, out;
        ~Cleanup() {
            std::error_code ec;
            fs::remove(in, ec);
            fs::remove(out, ec);
        }
    } paths{root / ("uia-req-" + tag + ".json"), root / ("uia-out-" + tag + ".json")};
    Json payload = Obj{{"op", op},
                       {"app", req.Get("app").String()},
                       {"query", req.Get("query").IsObject() ? req.Get("query") : Json(Obj{})},
                       {"timeoutSec", std::max<int64_t>(1, timeout / 1000)}};
    try {
        WriteFileAtomic(paths.in, payload.DumpCompact(), true).Require();
        ProcessSpec spec{{"powershell", "-NoProfile", "-ExecutionPolicy", "Bypass", "-File",
                          (root / "uia-helper.ps1").u8string(), "-ReqFile", paths.in.u8string(),
                          "-OutFile", paths.out.u8string()},
                         {},
                         TimeBudget(req, timeout + 5000),
                         65536};
        const auto result = RunProcess(spec);
        if (result.timed_out)
            return Obj{{"status", "unknown"}, {"error", "UIA_TIMEOUT"}};
        if (fs::is_regular_file(paths.out)) {
            auto reply = ParseJsonStrict(ReadFile(paths.out, 4 * 1024 * 1024));
            if (reply && reply.value->IsObject())
                return reply.Take();
        }
        return Obj{{"status", "unknown"},
                   {"error", "UIA_NO_OUTPUT"},
                   {"stderr", Utf8Clip(RepairUtf8(result.stderr_text), 300)}};
    } catch (const std::exception &) {
        return Obj{{"status", "unknown"}, {"error", "UIA_HOST_ERROR"}};
    }
}
} // namespace muselink
