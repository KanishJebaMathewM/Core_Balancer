#pragma once

namespace corebalancer::lease_test {

int run_owned_worker_test();
int run_controller_loss_test();
int run_worker_child(int argc, char* argv[]);
int run_loss_controller_child(int argc, char* argv[]);

} // namespace corebalancer::lease_test
