// edgeagent-helper: the privileged action broker (M4, T05; ADR-21).
//
//   edgeagent-helper --socket PATH --config FILE [--state-file FILE] [--systemctl PATH]
//                    [--cgroup-root DIR]
//
// Listens on a Unix stream socket (created mode 0660; the systemd unit puts it in a
// directory only root and the edgeagent group can enter). One request per connection,
// framed like the worker IPC (4-byte big-endian length + JSON), handled one at a time:
// HelperCore decides, this file only does the socket work. Every decision is logged to
// stderr (the journal) as one JSON line. SIGTERM/SIGINT stop it.

#include <fcntl.h>
#include <pwd.h>
#include <poll.h>
#include <signal.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>

#include "edgeagent/actions/helper_core.hpp"
#include "edgeagent/ipc/frame.hpp"
#include "edgeagent/json.hpp"

namespace {

using edgeagent::Json;
namespace ipc = edgeagent::ipc;
namespace act = edgeagent::actions;

void logLine(Json record) {
    record.set("mono_ms", Json::integer(ipc::monotonicMs()));
    const std::string line = record.dump();
    std::fprintf(stderr, "%s\n", line.c_str());
    std::fflush(stderr);
}

int usage() {
    std::fprintf(stderr,
                 "Usage: edgeagent-helper --socket PATH --config FILE [--state-file FILE] [--systemctl PATH] "
                 "[--cgroup-root DIR]\n");
    return 2;
}

}  // namespace

int main(int argc, char** argv) {
    std::string socketPath, configPath, stateFile, systemctl = "systemctl", cgroupRoot = "/sys/fs/cgroup";
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        auto next = [&]() -> std::string { return i + 1 < argc ? argv[++i] : ""; };
        if (a == "--socket") {
            socketPath = next();
        } else if (a == "--config") {
            configPath = next();
        } else if (a == "--state-file") {
            stateFile = next();
        } else if (a == "--systemctl") {
            systemctl = next();
        } else if (a == "--cgroup-root") {
            cgroupRoot = next();
        } else {
            return usage();
        }
    }
    if (socketPath.empty() || configPath.empty()) return usage();

    std::ifstream cf(configPath);
    std::stringstream ss;
    ss << cf.rdbuf();
    edgeagent::JsonParseResult parsed = edgeagent::parseJson(ss.str());
    act::HelperConfig config;
    std::string err;
    if (!cf || !parsed.ok || !act::parseHelperConfig(parsed.value, config, err)) {
        std::fprintf(stderr, "edgeagent-helper: bad config %s: %s\n", configPath.c_str(),
                     parsed.ok ? err.c_str() : parsed.error.c_str());
        return 2;
    }

    if (!config.agentd_user.empty()) {
        const passwd* pw = getpwnam(config.agentd_user.c_str());
        if (!pw) {
            std::fprintf(stderr, "edgeagent-helper: unknown agentd_user %s\n", config.agentd_user.c_str());
            return 2;
        }
        config.agentd_uid = pw->pw_uid;
    }

    sigset_t stop;
    sigemptyset(&stop);
    sigaddset(&stop, SIGTERM);
    sigaddset(&stop, SIGINT);
    sigprocmask(SIG_BLOCK, &stop, nullptr);
    signal(SIGPIPE, SIG_IGN);
    const int sfd = signalfd(-1, &stop, SFD_CLOEXEC);

    const int lfd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    if (lfd < 0 || sfd < 0 || socketPath.size() >= sizeof(addr.sun_path)) {
        std::fprintf(stderr, "edgeagent-helper: socket setup failed\n");
        return 1;
    }
    std::memcpy(addr.sun_path, socketPath.c_str(), socketPath.size() + 1);
    unlink(socketPath.c_str());
    const mode_t old = umask(0117);  // the socket is created 0660
    const int b = bind(lfd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
    umask(old);
    if (b != 0 || listen(lfd, 4) != 0) {
        std::fprintf(stderr, "edgeagent-helper: bind %s: %s\n", socketPath.c_str(), std::strerror(errno));
        return 1;
    }

    act::LinuxHelperSystem system(systemctl, cgroupRoot);
    act::HelperCore core(config, system, stateFile);
    {
        Json t = Json::object();
        t.set("kind", Json::string("helper_started")).set("socket", Json::string(socketPath));
        t.set("agentd_uid", Json::integer(config.agentd_uid));
        Json units = Json::array();
        for (const auto& u : config.units) units.push(Json::string(u));
        t.set("units", std::move(units));
        logLine(std::move(t));
    }

    for (;;) {
        pollfd p[2] = {{lfd, POLLIN, 0}, {sfd, POLLIN, 0}};
        if (poll(p, 2, -1) < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (p[1].revents & POLLIN) break;
        if (!(p[0].revents & POLLIN)) continue;
        const int cfd = accept4(lfd, nullptr, nullptr, SOCK_CLOEXEC);
        if (cfd < 0) continue;
        ucred cred{};
        socklen_t len = sizeof(cred);
        const bool haveCred = getsockopt(cfd, SOL_SOCKET, SO_PEERCRED, &cred, &len) == 0;
        ipc::FrameDecoder dec;
        std::string payload;
        Json reply;
        const ipc::IoStatus rs = readFrame(cfd, dec, payload, ipc::monotonicMs() + 5000);
        if (!haveCred) {
            reply = Json::object();
            reply.set("version", Json::integer(1)).set("type", Json::string("action_result"));
            reply.set("status", Json::string("denied")).set("code", Json::string("peer_not_allowed"));
            reply.set("detail", Json::string("no peer credentials"));
        } else if (rs != ipc::IoStatus::kOk) {
            close(cfd);
            Json t = Json::object();
            t.set("kind", Json::string("helper_bad_frame")).set("io", Json::string(ipc::ioStatusName(rs)));
            t.set("peer_uid", Json::integer(cred.uid));
            logLine(std::move(t));
            continue;
        } else {
            edgeagent::JsonParseResult req = edgeagent::parseJson(payload);
            reply = core.handle(req.ok ? req.value : Json(), cred.uid);
        }
        ipc::writeFrame(cfd, reply.dump(), ipc::monotonicMs() + 5000);
        close(cfd);
        Json t = Json::object();
        t.set("kind", Json::string("helper_decision"))
            .set("peer_uid", Json::integer(haveCred ? static_cast<int64_t>(cred.uid) : -1));
        t.set("peer_pid", Json::integer(haveCred ? static_cast<int64_t>(cred.pid) : -1)).set("result", reply);
        logLine(std::move(t));
    }
    close(lfd);
    unlink(socketPath.c_str());
    Json t = Json::object();
    t.set("kind", Json::string("helper_stopped"));
    logLine(std::move(t));
    return 0;
}
