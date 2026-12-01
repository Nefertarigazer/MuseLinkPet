#include "muselink/executor/executor_server.h"
#include <iostream>

int main(int argc, char **argv) {
    using namespace muselink;
    try {
        const auto args = NativeArgs(argc, argv);
        auto root = DefaultToolDir(args.front());
        if (args.size() == 3 && args[1] == "--tool-dir")
            root = fs::absolute(fs::u8path(args[2]));
        else if (args.size() != 1) {
            std::cerr << "usage: executor-host [--tool-dir PATH]\n";
            return 3;
        }
        auto config = ExecutorConfig::Load(root);
        ConfigureAgentDesktopHome(config);
        ExecutorServer server(std::move(config));
        const auto status = server.Start();
        if (status.code == "host_refuse_dup")
            return 0;
        status.Require();
        server.Wait();
        return 0;
    } catch (const std::exception &e) {
        std::cerr << "executor-host: " << e.what() << '\n';
        return 1;
    }
}
