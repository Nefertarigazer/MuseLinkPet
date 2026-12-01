#include "muselink/executor/executor_server.h"
#include "muselink/common/crypto.h"
#include <iostream>

int main(int argc, char **argv) {
    using namespace muselink;
    try {
        const auto args = NativeArgs(argc, argv);
        auto root = DefaultToolDir(args.front());
        std::string input = "-";
        bool seen = false;
        for (size_t i = 1; i < args.size(); ++i) {
            if (args[i] == "--tool-dir" && i + 1 < args.size())
                root = fs::absolute(fs::u8path(args[++i]));
            else if (!seen && args[i] != "--tool-dir") {
                input = args[i];
                seen = true;
            } else
                throw std::invalid_argument("usage: executor-call [--tool-dir PATH] BASE64|-");
        }
        if (input == "-") {
            input.clear();
            char block[8192];
            while (std::cin) {
                std::cin.read(block, sizeof(block));
                input.append(block, static_cast<size_t>(std::cin.gcount()));
                if (input.size() > 4 * 1024 * 1024)
                    throw std::length_error("request too large");
            }
        } else
            input = Base64DecodeStrict(input).Take();
        auto reply = CallExecutor(ExecutorConfig::Load(root), ParseJsonStrict(input).Take());
        std::cout << reply.response.DumpCompact() << '\n';
        return reply.exit_code;
    } catch (const std::exception &e) {
        std::cout << Json(
                         Obj{{"ok", false}, {"ms", 0}, {"out", std::string("BAD REQUEST: ") + e.what()}})
                         .DumpCompact()
                  << '\n';
        return 3;
    }
}
