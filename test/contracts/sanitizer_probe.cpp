#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>

void* volatile leak_sink = nullptr;

int main(int argc, char** argv) {
    // Deliberate, isolated negative controls. Never linked into the firmware.
    if (argc == 2 && std::strcmp(argv[1], "asan") == 0) {
        auto* buffer = static_cast<char*>(std::malloc(1));
        if (!buffer) return 2;
        *buffer = 7;
        std::free(buffer);
        const volatile char* stale = buffer;
        return *stale;
    }
    if (argc == 2 && std::strcmp(argv[1], "ubsan") == 0) {
        volatile int maximum = std::numeric_limits<int>::max();
        return maximum + 1;
    }
    if (argc == 2 && std::strcmp(argv[1], "lsan") == 0) {
        leak_sink = std::malloc(64);
        leak_sink = nullptr;
        return 0;
    }
    if (argc != 1) return 2;
    std::puts("ASan/UBSan runtime reached main");
    return 0;
}
