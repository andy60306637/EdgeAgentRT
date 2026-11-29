// agentd: EdgeAgentRT C++ control plane (skeleton).
//
// Signal model for thread-per-module (ADR-08): SIGTERM/SIGINT are blocked in the
// main thread *before* any module thread starts, so every thread inherits the
// mask. The main thread is the only one that waits for them (sigwait), then
// requests stop and joins modules in a defined order.

#include <pthread.h>
#include <signal.h>

#include <csignal>
#include <cstdio>
#include <cstring>

#include "edgeagent/version.hpp"

namespace {

void printUsage(const char* prog) {
    std::printf("Usage: %s [--version] [--help]\n", prog);
}

}  // namespace

int main(int argc, char** argv) {
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--version") == 0) {
            std::printf("agentd %s (ipc protocol v%d)\n", edgeagent::version(),
                        edgeagent::kIpcProtocolVersion);
            return 0;
        }
        if (std::strcmp(argv[i], "--help") == 0) {
            printUsage(argv[0]);
            return 0;
        }
        std::fprintf(stderr, "agentd: unknown argument '%s'\n", argv[i]);
        printUsage(argv[0]);
        return 2;
    }

    sigset_t stopSignals;
    sigemptyset(&stopSignals);
    sigaddset(&stopSignals, SIGTERM);
    sigaddset(&stopSignals, SIGINT);
    if (pthread_sigmask(SIG_BLOCK, &stopSignals, nullptr) != 0) {
        std::perror("agentd: pthread_sigmask");
        return 1;
    }

    // TODO(M2): start module threads here (System Monitor, Event Monitor,
    // Agent Scheduler, Resource Manager, IPC, Health Monitor).
    std::printf("agentd %s started; waiting for SIGTERM/SIGINT\n", edgeagent::version());
    std::fflush(stdout);

    int sig = 0;
    if (sigwait(&stopSignals, &sig) != 0) {
        std::perror("agentd: sigwait");
        return 1;
    }

    // TODO(M2): request stop on all modules, then join in reverse start order.
    std::printf("agentd: received signal %d, shutting down\n", sig);
    return 0;
}
