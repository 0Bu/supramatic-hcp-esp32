#include <cassert>
#include <cstdio>
#include <vector>
namespace {
std::vector<int> calls;
bool             ready;
} // namespace
namespace supramatic {
bool start_hcp_responder() {
    calls.push_back(1);
    return ready;
}
void run_homekit() { calls.push_back(2); }
namespace ota {
void initialize() { calls.push_back(4); }
} // namespace ota
namespace diagnostics {
void initialize() { calls.push_back(3); }
} // namespace diagnostics
} // namespace supramatic
extern "C" void app_main();
int             main() {
    for (bool status : {false, true}) {
        ready = status;
        calls.clear();
        app_main();
#if CONFIG_SUPRAMATIC_HOMEKIT
        assert((calls == std::vector<int>{
                             1, 3, 4, 2})); // HAP error status still available if bus init fails
#else
        assert((calls == std::vector<int>{1}));
#endif
    }
    std::puts("Production startup: HCP before HomeKit; no restart on bus failure");
}
