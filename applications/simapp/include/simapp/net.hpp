#pragma once

// The HTTPS service an external peer uses: one accept thread and a bounded worker pool.
// Every connection is logged with its peer and id when it opens and with a reason when it ends
// (peer_closed, peer_closed_without_tls_close, reset, idle_timeout, tls_error, shutdown).
// These lines are what an engineer reads to see a peer reconnecting; the packet-level view
// (F14) comes from the agent's capture, not from here.

#include "simapp/config.hpp"
#include "simapp/faults.hpp"
#include "simapp/monotonic_cv.hpp"
#include "simapp/status.hpp"

#include <deque>
#include <mutex>
#include <string>

typedef struct ssl_ctx_st SSL_CTX;

namespace simapp {

struct CertInfo {
    std::string subject;
    std::string notBefore;
    std::string notAfter;
};

class NetServer {
public:
    NetServer(const Config& config, Status& status, Faults& faults);
    ~NetServer();
    NetServer(const NetServer&) = delete;
    NetServer& operator=(const NetServer&) = delete;

    // tls stage. Returns 0 if usable, else an error code: 1 cannot load, 2 expired, 3 not yet valid.
    int loadTls(CertInfo& info, std::string& detail);
    // listen stage: binds address:port.
    bool listen(const std::string& address, std::string& detail);

    void runAccept(Beat& beat);
    void runWorker(Beat& beat, int index);
    void wake();  // unblocks workers at shutdown

private:
    void serve(int fd, const std::string& peer, uint64_t id, Beat& beat);

    const Config& config_;
    Status& status_;
    Faults& faults_;
    SSL_CTX* ctx_ = nullptr;
    int listenFd_ = -1;

    std::mutex mutex_;
    MonotonicCondVar cv_;
    struct Pending {
        int fd;
        std::string peer;
        uint64_t id;
    };
    std::deque<Pending> queue_;
    uint64_t nextId_ = 1;
};

}  // namespace simapp
