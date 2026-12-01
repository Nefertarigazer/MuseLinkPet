#include "muselink/identity/router_store.h"
#include <iostream>

using namespace muselink;
using namespace muselink::identity;

namespace {
void Emit(const Json &result) { std::cout << result.DumpCanonical() << '\n' << std::flush; }
int Usage() {
    std::cerr << "usage: muselink-id-core route FILE REQ_ID | sign-reply DRAFT OUT | recover | "
                 "verify-vectors FILE\n";
    return 2;
}
} // namespace
int main(int argc, char **argv) {
    try {
        const auto args = NativeArgs(argc, argv);
        if (args.size() < 2)
            return Usage();
        const auto &command = args[1];
        if (command == "verify-vectors" && args.size() == 3) {
            Emit(Obj{{"ok", true}, {"verified", VerifyVectors(fs::u8path(args[2]))}});
            return 0;
        }
        if (command == "route" && args.size() == 4 && IsValidReqId(args[3])) {
            auto result =
                IdentityStore::OpenEnvironment().RouteRequest(fs::u8path(args[2]), args[3], EpochNow());
            Emit(result);
            return result.Get("code").String() == "internal" ? 30 : 0;
        }
        if (command == "sign-reply" && args.size() == 4) {
            auto result =
                IdentityStore::OpenEnvironment().SignReply(fs::u8path(args[2]), fs::u8path(args[3]));
            Emit(result);
            return result.Get("ok").Bool() ? 0 : 20;
        }
        if (command == "recover" && args.size() == 2) {
            const auto result = IdentityStore::OpenEnvironment().RecoverPendingDeliveries(EpochNow());
            Obj report{{"ok", result.blocked == 0}, {"recovered", result.recovered}};
            if (result.blocked)
                report.emplace("blocked", result.blocked);
            Emit(report);
            return result.blocked ? 30 : 0;
        }
        return Usage();
    } catch (const std::invalid_argument &) {
        return Usage();
    } catch (const IdentityError &e) {
        Emit(Obj{{"ok", false}, {"error", e.Code()}, {"detail", e.Code()}});
        return 30;
    } catch (const std::exception &) {
        Emit(Obj{{"ok", false}, {"error", "internal"}, {"detail", "identity store operation failed"}});
        return 30;
    }
}
