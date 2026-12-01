// edgeagent-ctl: the operator's side of agentd's approvals (ADR-22).
//
//   edgeagent-ctl [--socket PATH] [--json] list
//   edgeagent-ctl [--socket PATH] [--json] approve APPROVAL_ID UNIT [--note TEXT]
//   edgeagent-ctl [--socket PATH] [--json] deny    APPROVAL_ID UNIT [--note TEXT]
//
// One request per connection on agentd's control socket (default /run/edgeagent/control.sock):
// a 4-byte length prefix and a JSON object, the same framing as the rest of agentd. agentd
// decides who may decide (root only, never agentd's own user); this tool only asks.
// Exit status: 0 ok, 1 refused or failed, 2 usage or connection error.

#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "edgeagent/ipc/frame.hpp"
#include "edgeagent/json.hpp"

using edgeagent::Json;

namespace {

void usage(const char* prog) {
    std::fprintf(stderr,
                 "usage: %s [--socket PATH] [--json] list\n"
                 "       %s [--socket PATH] [--json] approve APPROVAL_ID UNIT [--note TEXT]\n"
                 "       %s [--socket PATH] [--json] deny APPROVAL_ID UNIT [--note TEXT]\n",
                 prog, prog, prog);
}

bool exchange(const std::string& path, const Json& request, Json& reply, std::string& error) {
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    if (path.size() >= sizeof(addr.sun_path)) {
        error = "socket path too long";
        return false;
    }
    std::memcpy(addr.sun_path, path.c_str(), path.size() + 1);
    const int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0 || connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        error = "connect " + path + ": " + std::strerror(errno);
        if (fd >= 0) close(fd);
        return false;
    }
    const int64_t deadline = edgeagent::ipc::monotonicMs() + 10000;
    edgeagent::ipc::IoStatus s = edgeagent::ipc::writeFrame(fd, request.dump(), deadline);
    std::string payload;
    edgeagent::ipc::FrameDecoder dec;
    if (s == edgeagent::ipc::IoStatus::kOk) s = edgeagent::ipc::readFrame(fd, dec, payload, deadline);
    close(fd);
    if (s != edgeagent::ipc::IoStatus::kOk) {
        error = std::string("exchange with agentd: ") + edgeagent::ipc::ioStatusName(s);
        return false;
    }
    edgeagent::JsonParseResult p = edgeagent::parseJson(payload);
    if (!p.ok || !p.value.isObject()) {
        error = "unparseable reply from agentd";
        return false;
    }
    reply = std::move(p.value);
    return true;
}

std::string field(const Json& j, const char* key) {
    if (const std::string* s = j.findString(key)) return *s;
    if (const Json* v = j.find(key); v && v->isInt()) return std::to_string(v->asInt());
    return "";
}

void printList(const Json& reply) {
    const Json* list = reply.find("approvals");
    if (!list || !list->isArray() || list->items().empty()) {
        std::printf("no approvals waiting\n");
        return;
    }
    for (const Json& a : list->items()) {
        std::printf("%s  %s  %s\n", field(a, "approval_id").c_str(), field(a, "state").c_str(), field(a, "unit").c_str());
        std::printf("    reason: %s; %s\n", field(a, "reason").c_str(), field(a, "precondition").c_str());
        if (!field(a, "then_restart").empty()) std::printf("    then restarts: %s\n", field(a, "then_restart").c_str());
        std::printf("    diagnosis by %s in %s; waiting %s s, expires in %s s\n", field(a, "diagnosis_source").c_str(),
                    field(a, "task_id").c_str(), field(a, "age_s").c_str(), field(a, "expires_in_s").c_str());
    }
}

}  // namespace

int main(int argc, char** argv) {
    std::string socketPath = "/run/edgeagent/control.sock";
    bool json = false;
    std::string note;
    std::vector<std::string> args;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--socket" && i + 1 < argc) {
            socketPath = argv[++i];
        } else if (a == "--note" && i + 1 < argc) {
            note = argv[++i];
        } else if (a == "--json") {
            json = true;
        } else if (a == "--help" || a == "-h") {
            usage(argv[0]);
            return 0;
        } else if (!a.empty() && a[0] == '-') {
            usage(argv[0]);
            return 2;
        } else {
            args.push_back(a);
        }
    }
    Json req = Json::object();
    req.set("version", Json::integer(1));
    if (args.size() == 1 && args[0] == "list") {
        req.set("type", Json::string("list"));
    } else if (args.size() == 3 && (args[0] == "approve" || args[0] == "deny")) {
        req.set("type", Json::string(args[0])).set("approval_id", Json::string(args[1]));
        req.set("unit", Json::string(args[2]));
        if (!note.empty()) req.set("note", Json::string(note));
    } else {
        usage(argv[0]);
        return 2;
    }
    Json reply;
    std::string error;
    if (!exchange(socketPath, req, reply, error)) {
        std::fprintf(stderr, "edgeagent-ctl: %s\n", error.c_str());
        return 2;
    }
    const std::string status = field(reply, "status");
    if (json) {
        std::printf("%s\n", reply.dump().c_str());
    } else if (status == "ok" && args[0] == "list") {
        printList(reply);
    } else {
        std::printf("%s: %s (%s)\n", status.c_str(), field(reply, "detail").c_str(), field(reply, "code").c_str());
    }
    return status == "ok" ? 0 : 1;
}
