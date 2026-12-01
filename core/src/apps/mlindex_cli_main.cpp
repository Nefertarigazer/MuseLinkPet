#include "muselink/mlindex/mailbox_indexer.h"
#include <charconv>
#include <iostream>

using namespace muselink;
using namespace muselink::mlindex;
namespace {
int64_t Integer(std::string_view text) {
    int64_t value = 0;
    auto parsed = std::from_chars(text.data(), text.data() + text.size(), value);
    if (parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size() || value < 0)
        throw std::invalid_argument("expected a nonnegative integer");
    return value;
}
int Finish(const Json &value, int status = 0) {
    std::cout << value.DumpCompact() << '\n';
    return status;
}
struct Options {
    fs::path tool_dir, root, db, config;
    std::vector<std::string> positionals;
    int64_t sample = 5, limit = 50;
    bool all = false;
};
Options ParseOptions(const std::vector<std::string> &argv) {
    Options result;
    result.tool_dir = DefaultToolDir(argv.front());
    for (size_t i = 1; i < argv.size(); ++i) {
        const auto &arg = argv[i];
        auto value = [&]() -> const std::string & {
            if (++i == argv.size())
                throw std::invalid_argument("missing option value");
            return argv[i];
        };
        if (arg == "--root")
            result.root = fs::u8path(value());
        else if (arg == "--index")
            result.db = fs::u8path(value());
        else if (arg == "--config")
            result.config = fs::u8path(value());
        else if (arg == "--tool-dir")
            result.tool_dir = fs::u8path(value());
        else if (arg == "--sample")
            result.sample = Integer(value());
        else if (arg == "--limit")
            result.limit = Integer(value());
        else if (arg == "--all")
            result.all = true;
        else if (arg == "--") {
            result.positionals.insert(result.positionals.end(),
                                      argv.begin() + static_cast<ptrdiff_t>(i + 1), argv.end());
            break;
        } else
            result.positionals.push_back(arg);
    }
    return result;
}
MailboxIndexer Index(const Options &options) {
    const auto config = options.config.empty() ? options.tool_dir / "muselink.json" : options.config;
    Json data;
    if (fs::exists(config))
        data = ParseJsonStrict(ReadFile(config, 1024 * 1024)).Take();
    auto root =
        options.root.empty() ? fs::u8path(data.Get("bridge").Get("root").String()) : options.root;
    if (root.empty())
        root = options.tool_dir / "muse-bridge";
    auto database = options.db;
    if (database.empty()) {
        database = fs::u8path(data.Get("index").Get("path").String());
        if (!database.empty() && !database.is_absolute())
            database = options.tool_dir / database;
    }
    return MailboxIndexer(std::move(root), std::move(database));
}
} // namespace
int main(int argc, char **argv) {
    try {
        auto options = ParseOptions(NativeArgs(argc, argv));
        if (options.positionals.empty())
            throw std::invalid_argument(
                "usage: mlindex-core [--root PATH] rebuild|sync|search QUERY|verify [--sample N|--all]");
        const auto &command = options.positionals.front();
        auto index = Index(options);
        if (options.positionals.size() == 1 && (command == "rebuild" || command == "sync")) {
            auto stats = command == "rebuild" ? index.Rebuild() : index.Sync();
            auto out = stats.ToJson();
            out["ok"] = true;
            out["index"] = index.Path().u8string();
            return Finish(out);
        }
        if (options.positionals.size() == 2 && command == "search") {
            MailboxReader reader(index.Path());
            return Finish(
                Obj{{"ok", true}, {"results", reader.Search(options.positionals[1], options.limit)}});
        }
        if (options.positionals.size() == 1 && command == "verify") {
            auto check = index.VerifySample(options.sample, options.all);
            return Finish(check, check.Get("ok").Bool() ? 0 : 1);
        }
        throw std::invalid_argument("invalid mlindex-core command");
    } catch (const std::invalid_argument &e) {
        return Finish(Obj{{"ok", false}, {"error", "usage"}, {"message", e.what()}}, 2);
    } catch (const std::exception &e) {
        auto msg = std::string(e.what());
        return Finish(
            Obj{{"ok", false}, {"error", msg == "busy" ? "busy" : "index_failed"}, {"message", msg}},
            msg == "busy" ? 10 : 30);
    }
}
