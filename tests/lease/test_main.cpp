#include "owned_worker.h"

#include <exception>
#include <iostream>
#include <string_view>

namespace corebalancer::lease_test { void run_synthetic_lease_tests(); }

int main(int argc, char* argv[])
{
    using namespace corebalancer::lease_test;
    try {
        if (argc > 1 && std::string_view(argv[1]) == "--internal-worker") { return run_worker_child(argc, argv); }
        if (argc > 1 && std::string_view(argv[1]) == "--internal-loss-controller") { return run_loss_controller_child(argc, argv); }
        if (argc == 2) {
            const std::string_view mode(argv[1]);
            if (mode == "--synthetic") { run_synthetic_lease_tests(); return 0; }
            if (mode == "--owned-worker-test") { return run_owned_worker_test(); }
            if (mode == "--controller-loss-test") { return run_controller_loss_test(); }
        }
        std::cerr << "Usage: corebalancer_lease_tests --synthetic | --owned-worker-test | --controller-loss-test\n";
        return 2;
    } catch (const std::exception& error) {
        std::cerr << "CoreBalancer owned-worker tests: " << error.what() << '\n';
        return 1;
    }
}
