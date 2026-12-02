#include "simapp/net.hpp"

#include "simapp/http.hpp"
#include "simapp/log.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <thread>

namespace simapp {

namespace {

std::string sslError() {
    const unsigned long e = ERR_get_error();
    if (!e) return "no detail";
    char buf[256];
    ERR_error_string_n(e, buf, sizeof buf);
    ERR_clear_error();
    return buf;
}

std::string asn1Time(const ASN1_TIME* t) {
    BIO* b = BIO_new(BIO_s_mem());
    if (!b) return "?";
    ASN1_TIME_print(b, t);
    char buf[64] = {0};
    const int n = BIO_read(b, buf, sizeof buf - 1);
    BIO_free(b);
    return n > 0 ? std::string(buf, static_cast<size_t>(n)) : "?";
}

std::string peerName(const sockaddr_in& a) {
    char ip[INET_ADDRSTRLEN] = {0};
    inet_ntop(AF_INET, &a.sin_addr, ip, sizeof ip);
    return std::string(ip) + ":" + std::to_string(ntohs(a.sin_port));
}

void setTimeout(int fd, int opt, int ms) {
    timeval tv{};
    tv.tv_sec = ms / 1000;
    tv.tv_usec = (ms % 1000) * 1000;
    setsockopt(fd, SOL_SOCKET, opt, &tv, sizeof tv);
}

}  // namespace

NetServer::NetServer(const Config& config, Status& status, Faults& faults)
    : config_(config), status_(status), faults_(faults) {}

NetServer::~NetServer() {
    if (listenFd_ >= 0) close(listenFd_);
    if (ctx_) SSL_CTX_free(ctx_);
}

int NetServer::loadTls(CertInfo& info, std::string& detail) {
    ctx_ = SSL_CTX_new(TLS_server_method());
    if (!ctx_) {
        detail = sslError();
        return 1;
    }
    SSL_CTX_set_min_proto_version(ctx_, TLS1_2_VERSION);
    if (SSL_CTX_use_certificate_chain_file(ctx_, config_.certFile.c_str()) != 1) {
        detail = "certificate " + config_.certFile + ": " + sslError();
        return 1;
    }
    if (SSL_CTX_use_PrivateKey_file(ctx_, config_.keyFile.c_str(), SSL_FILETYPE_PEM) != 1 ||
        SSL_CTX_check_private_key(ctx_) != 1) {
        detail = "key " + config_.keyFile + ": " + sslError();
        return 1;
    }
    X509* cert = SSL_CTX_get0_certificate(ctx_);
    char subject[256] = {0};
    X509_NAME_oneline(X509_get_subject_name(cert), subject, sizeof subject);
    info.subject = subject;
    info.notBefore = asn1Time(X509_get0_notBefore(cert));
    info.notAfter = asn1Time(X509_get0_notAfter(cert));
    if (X509_cmp_current_time(X509_get0_notAfter(cert)) <= 0) {
        detail = "certificate expired on " + info.notAfter;
        return 2;
    }
    if (X509_cmp_current_time(X509_get0_notBefore(cert)) >= 0) {
        detail = "certificate not valid before " + info.notBefore;
        return 3;
    }
    return 0;
}

bool NetServer::listen(const std::string& address, std::string& detail) {
    listenFd_ = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (listenFd_ < 0) {
        detail = std::string("socket: ") + std::strerror(errno);
        return false;
    }
    const int one = 1;
    setsockopt(listenFd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(static_cast<uint16_t>(config_.listenPort));
    if (inet_pton(AF_INET, address.c_str(), &a.sin_addr) != 1) {
        detail = "bad address " + address;
        return false;
    }
    if (bind(listenFd_, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0 || ::listen(listenFd_, 16) != 0) {
        detail = address + ":" + std::to_string(config_.listenPort) + ": " + std::strerror(errno);
        close(listenFd_);
        listenFd_ = -1;
        return false;
    }
    return true;
}

void NetServer::wake() { cv_.notifyAll(); }

void NetServer::runAccept(Beat& beat) {
    logs::nameThread("net-accept");
    const auto log = logs::get("simapp.net");
    beat.start();
    bool hung = false;
    while (!status_.stop.load()) {
        if (faults_.hangDue("net")) hung = true;
        if (hung) {
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
            continue;
        }
        beat.tick();
        pollfd p{listenFd_, POLLIN, 0};
        if (poll(&p, 1, 500) <= 0) continue;
        sockaddr_in a{};
        socklen_t len = sizeof a;
        const int fd = accept4(listenFd_, reinterpret_cast<sockaddr*>(&a), &len, SOCK_CLOEXEC);
        if (fd < 0) continue;
        const std::string peer = peerName(a);
        std::unique_lock<std::mutex> lock(mutex_);
        if (queue_.size() >= static_cast<size_t>(config_.workers) * 2) {
            lock.unlock();
            logs::warn(log, "N140", "connection from " + peer + " refused: all workers busy");
            close(fd);
            continue;
        }
        queue_.push_back({fd, peer, nextId_++});
        lock.unlock();
        cv_.notifyOne();
    }
    beat.finish();
}

void NetServer::runWorker(Beat& beat, int index) {
    const std::string name = "net-worker-" + std::to_string(index);
    logs::nameThread(name.c_str());
    beat.start();
    while (!status_.stop.load()) {
        beat.tick();
        std::unique_lock<std::mutex> lock(mutex_);
        if (queue_.empty() && !status_.stop.load()) cv_.waitFor(lock, 500);
        if (queue_.empty()) continue;
        Pending p = queue_.front();
        queue_.pop_front();
        lock.unlock();
        serve(p.fd, p.peer, p.id, beat);
    }
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto& p : queue_) close(p.fd);
    queue_.clear();
    beat.finish();
}

void NetServer::serve(int fd, const std::string& peer, uint64_t id, Beat& beat) {
    const auto log = logs::get("simapp.net");
    const std::string tag = "peer=" + peer + " conn=" + std::to_string(id);
    setTimeout(fd, SO_RCVTIMEO, 1000);
    setTimeout(fd, SO_SNDTIMEO, 5000);
    SSL* ssl = SSL_new(ctx_);
    SSL_set_fd(ssl, fd);

    const int64_t t0 = monoMs();
    for (;;) {
        beat.tick();
        const int rc = SSL_accept(ssl);
        if (rc == 1) break;
        const int e = SSL_get_error(ssl, rc);
        if ((e == SSL_ERROR_WANT_READ || e == SSL_ERROR_WANT_WRITE) && monoMs() - t0 < 10000 && !status_.stop.load())
            continue;
        const std::string why = e == SSL_ERROR_SYSCALL ? (errno ? std::strerror(errno) : "connection closed") : sslError();
        logs::warn(log, "N101", "TLS handshake failed: " + tag + " (" + why + ")");
        SSL_free(ssl);
        close(fd);
        return;
    }

    status_.connections.fetch_add(1);
    logs::info(log, "N100", "connection opened: " + tag + " " + SSL_get_version(ssl));

    std::string buffer;
    char chunk[4096];
    uint64_t served = 0;
    int64_t lastActivity = monoMs();
    std::string reason;
    while (reason.empty()) {
        beat.tick();
        if (status_.stop.load()) {
            reason = "shutdown";
            break;
        }
        const int n = SSL_read(ssl, chunk, sizeof chunk);
        if (n > 0) {
            lastActivity = monoMs();
            buffer.append(chunk, static_cast<size_t>(n));
            for (;;) {
                http::Request req;
                const http::Parse p = http::take(buffer, req);
                if (p == http::Parse::Incomplete) break;
                std::string out;
                if (p == http::Parse::Bad) {
                    out = http::response(400, "{\"error\":\"bad request\"}");
                    reason = "bad_request";
                } else if (req.method == "POST" && req.path == "/register") {
                    status_.peerSeen.store(true);
                    logs::info(log, "N110", "peer registered: " + tag);
                    out = http::response(200, "{\"status\":\"registered\"}");
                } else if (req.method == "GET" && req.path == "/status") {
                    out = http::response(200, "{\"state\":\"" + std::string(status_.ready.load() ? "running" : "starting") +
                                                  "\",\"fps\":" + std::to_string(status_.fpsX10.load() / 10) +
                                                  ",\"uptime_s\":" + std::to_string((monoMs() - status_.startMs) / 1000) + "}");
                } else if (req.method == "POST" && req.path == "/data") {
                    out = http::response(200, "{\"ok\":true}");
                } else {
                    out = http::response(404, "{\"error\":\"not found\"}");
                }
                ++served;
                status_.requests.fetch_add(1);
                logs::debug(log, "N120", req.method + " " + req.path + " " + tag);
                if (SSL_write(ssl, out.data(), static_cast<int>(out.size())) <= 0) {
                    reason = errno == ECONNRESET ? "reset" : "write_failed";
                    break;
                }
                if (!reason.empty()) break;
            }
            continue;
        }
        const int e = SSL_get_error(ssl, n);
        if (e == SSL_ERROR_WANT_READ || e == SSL_ERROR_WANT_WRITE) {
            if (monoMs() - lastActivity > static_cast<int64_t>(config_.connIdleS) * 1000) reason = "idle_timeout";
            continue;
        }
        if (e == SSL_ERROR_ZERO_RETURN) {
            reason = "peer_closed";
        } else if (e == SSL_ERROR_SYSCALL) {
            reason = errno == ECONNRESET ? "reset" : errno == 0 ? "peer_closed_without_tls_close" : std::strerror(errno);
        } else if (ERR_GET_REASON(ERR_peek_error()) == SSL_R_UNEXPECTED_EOF_WHILE_READING) {
            ERR_clear_error();
            reason = "peer_closed_without_tls_close";
        } else {
            reason = "tls_error: " + sslError();
        }
    }
    if (reason == "peer_closed" || reason == "idle_timeout" || reason == "shutdown") SSL_shutdown(ssl);
    SSL_free(ssl);
    close(fd);
    status_.connections.fetch_sub(1);
    logs::info(log, "N130", "connection closed: " + tag + " reason=" + reason + " requests=" + std::to_string(served) +
                                " duration_s=" + std::to_string((monoMs() - t0) / 1000));
}

}  // namespace simapp
