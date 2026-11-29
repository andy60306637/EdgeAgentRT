#include <cstdio>
#include <cstring>

#include "edgeagent/version.hpp"

int main() {
    if (std::strcmp(edgeagent::version(), edgeagent::kVersion) != 0) {
        std::fprintf(stderr, "version() mismatch\n");
        return 1;
    }
    if (edgeagent::kIpcProtocolVersion != 1) {
        std::fprintf(stderr, "unexpected IPC protocol version\n");
        return 1;
    }
    return 0;
}
