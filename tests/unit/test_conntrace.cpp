// netcap: pcap decoding and the connection timeline (F14), on synthetic captures.
//
// Host 10.0.0.2 serves port 8443; the peer is 10.0.0.9.
//   stale:   the host rebooted; the peer sends on its old connection (port 50000), the host
//            answers RST, the peer reconnects from port 50001 with SYN and a TLS ClientHello.
//   refused: the peer's SYNs arrive before anything listens (RST to SYN), then succeed.
//   normal:  a full session with FIN.

#include "check.hpp"
#include "edgeagent/netcap/conntrace.hpp"
#include "edgeagent/netcap/pcap.hpp"

#include <cstdint>
#include <string>
#include <vector>

using namespace edgeagent;
using namespace edgeagent::netcap;

namespace {

constexpr uint32_t kHost = 0x0a000002;
constexpr uint32_t kPeer = 0x0a000009;

void put16(std::string& s, uint16_t v) {
    s.push_back(static_cast<char>(v >> 8));
    s.push_back(static_cast<char>(v & 0xff));
}
void put32(std::string& s, uint32_t v) {
    put16(s, static_cast<uint16_t>(v >> 16));
    put16(s, static_cast<uint16_t>(v & 0xffff));
}
void le32(std::string& s, uint32_t v) {
    for (int i = 0; i < 4; ++i) s.push_back(static_cast<char>((v >> (8 * i)) & 0xff));
}

class PcapWriter {
public:
    explicit PcapWriter(uint32_t linkType) {
        le32(bytes, 0xa1b2c3d4);
        bytes += std::string("\x02\x00\x04\x00", 4);  // version 2.4
        le32(bytes, 0);
        le32(bytes, 0);
        le32(bytes, 65535);
        le32(bytes, linkType);
        link = linkType;
    }
    // One TCP segment; `payload` is what is captured, `payloadLen` the length the IP header claims.
    void tcp(int64_t tsUs, bool in, uint16_t peerPort, int flags, const std::string& payload = "",
             uint32_t payloadLen = 0) {
        if (!payloadLen) payloadLen = static_cast<uint32_t>(payload.size());
        std::string ip;
        ip.push_back(0x45);
        ip.push_back(0);
        put16(ip, static_cast<uint16_t>(20 + 20 + payloadLen));
        put32(ip, 0);
        ip.push_back(64);
        ip.push_back(6);
        put16(ip, 0);
        put32(ip, in ? kPeer : kHost);
        put32(ip, in ? kHost : kPeer);
        put16(ip, in ? peerPort : 8443);
        put16(ip, in ? 8443 : peerPort);
        put32(ip, 1000);
        put32(ip, 2000);
        ip.push_back(0x50);
        ip.push_back(static_cast<char>(flags));
        put16(ip, 65535);
        put32(ip, 0);
        ip += payload;
        std::string frame;
        if (link == 1) {
            frame = std::string(12, '\x11');
            put16(frame, 0x0800);
        } else if (link == 113) {
            frame = std::string(14, '\x00');
            put16(frame, 0x0800);
        }
        frame += ip;
        le32(bytes, static_cast<uint32_t>(tsUs / 1000000));
        le32(bytes, static_cast<uint32_t>(tsUs % 1000000));
        le32(bytes, static_cast<uint32_t>(frame.size()));
        le32(bytes, static_cast<uint32_t>(frame.size() + payloadLen - payload.size()));
        bytes += frame;
    }
    std::string bytes;
    uint32_t link;
};

const std::string kClientHello = std::string("\x16\x03\x01\x00\xc8\x01", 6);
const std::string kAppData = std::string("\x17\x03\x03\x00\x40", 5);
constexpr int64_t kBoot = 1700000000LL * 1000000;  // CLOCK_REALTIME at boot
constexpr int64_t s(double sec) { return kBoot + static_cast<int64_t>(sec * 1e6); }

const Json* findKind(const Json& out, const std::string& kind) {
    for (const auto& f : out.find("findings")->items())
        if (*f.findString("kind") == kind) return &f;
    return nullptr;
}

void decodes() {
    for (uint32_t link : {1u, 113u}) {
        PcapWriter w(link);
        w.tcp(s(1), true, 50000, kAck | kPsh, kClientHello, 200);
        const auto r = parsePcap(w.bytes);
        CHECK(r.ok);
        CHECK_EQ(r.linkType, link);
        CHECK_EQ(r.packets.size(), static_cast<size_t>(1));
        const Packet& p = r.packets[0];
        CHECK_EQ(p.srcIp, kPeer);
        CHECK_EQ(p.dstPort, static_cast<uint16_t>(8443));
        CHECK_EQ(p.payloadLen, 200u);  // from the IP header, not the snaplen-cut capture
        CHECK(p.tls == Tls::kClientHello);
        CHECK_EQ(p.tsUs, s(1));
    }
    CHECK(!parsePcap("garbage-garbage-garbage-garbage").ok);
    PcapWriter w(1);
    w.tcp(s(1), true, 50000, kSyn);
    std::string cut = w.bytes.substr(0, w.bytes.size() - 5);  // still being written
    const auto r = parsePcap(cut);
    CHECK(r.ok);
    CHECK(r.packets.empty());
}

void staleAfterReboot() {
    PcapWriter w(113);
    // the capture starts at 3 s after boot; nothing from the peer for a while
    w.tcp(s(41.20), true, 50000, kAck | kPsh, kAppData, 120);  // the peer's next request on its old connection
    w.tcp(s(41.2003), false, 50000, kRst);                     // this host has no such socket
    w.tcp(s(41.50), true, 50001, kSyn);                        // the peer reconnects
    w.tcp(s(41.5002), false, 50001, kSyn | kAck);
    w.tcp(s(41.51), true, 50001, kAck);
    w.tcp(s(41.52), true, 50001, kAck | kPsh, kClientHello, 210);
    w.tcp(s(41.53), false, 50001, kAck | kPsh, "\x16\x03\x03\x00\x7a\x02", 1200);
    for (int i = 0; i < 5; ++i) w.tcp(s(42 + i), true, 50001, kAck | kPsh, kAppData, 90);
    const auto r = parsePcap(w.bytes);
    CHECK(r.ok);

    TraceOptions o;
    o.servicePort = 8443;
    o.bootRealtimeUs = kBoot;
    o.captureStartUs = s(3.0);
    const Json out = traceConnections(r.packets, o);
    CHECK_EQ(*out.findString("time_base"), std::string("boot"));
    CHECK_EQ(out.find("connections_total")->asInt(), 2);
    const Json* f = findKind(out, "stale_connection_reset");
    CHECK(f != nullptr);
    if (!f) return;
    CHECK_EQ(*f->findString("peer"), std::string("10.0.0.9"));
    CHECK_EQ(f->find("peer_port")->asInt(), 50000);
    CHECK(f->find("stale_first_s")->asDouble() > 41.19 && f->find("stale_first_s")->asDouble() < 41.21);
    CHECK_EQ(f->find("stale_segments")->asInt(), 1);
    const Json* rc = f->find("reconnect");
    CHECK(rc && rc->isObject());
    if (rc && rc->isObject()) {
        CHECK_EQ(rc->find("peer_port")->asInt(), 50001);
        CHECK(rc->find("after_reset_s")->asDouble() > 0.29 && rc->find("after_reset_s")->asDouble() < 0.31);
        CHECK(rc->find("established")->asBool());
        CHECK(rc->find("tls_client_hello_s") != nullptr);
    }
    CHECK(findKind(out, "connection_refused") == nullptr);
    CHECK(findKind(out, "local_reset") == nullptr);  // the stale RST is not an abort
    // the old connection is shown as midstream, ended by our RST; the new one has merged data events
    const auto& conns = out.find("connections")->items();
    CHECK_EQ(*conns[0].findString("opened_by"), std::string("midstream"));
    CHECK_EQ(*conns[0].findString("ended"), std::string("rst_out"));
    CHECK_EQ(*conns[1].findString("opened_by"), std::string("syn"));
    const auto& ev = conns[1].find("events")->items();
    CHECK_EQ(*ev.back().findString("what"), std::string("data"));
    CHECK_EQ(ev.back().find("count")->asInt(), 5);
}

void liveConnectionIsNotStale() {
    // The capture started while a healthy connection was open (no reboot): midstream, but the
    // host answers with ACKs and data, so it is not stale.
    PcapWriter w(1);
    w.tcp(s(10), true, 50000, kAck | kPsh, kAppData, 90);
    w.tcp(s(10.001), false, 50000, kAck | kPsh, kAppData, 300);
    w.tcp(s(12), true, 50000, kAck | kFin);
    w.tcp(s(12.001), false, 50000, kAck | kFin);
    TraceOptions o;
    o.servicePort = 8443;
    const Json out = traceConnections(parsePcap(w.bytes).packets, o);
    CHECK(out.find("findings")->items().empty());
    CHECK_EQ(*out.findString("time_base"), std::string("capture_start"));
    CHECK_EQ(*out.find("connections")->items()[0].findString("ended"), std::string("fin_in"));
}

void refusedThenAccepted() {
    PcapWriter w(1);
    w.tcp(s(5.0), true, 50010, kSyn);
    w.tcp(s(5.0001), false, 50010, kRst | kAck);
    w.tcp(s(6.0), true, 50010, kSyn);  // same tuple retried
    w.tcp(s(6.0001), false, 50010, kRst | kAck);
    w.tcp(s(8.0), true, 50011, kSyn);
    w.tcp(s(8.0001), false, 50011, kSyn | kAck);
    w.tcp(s(8.001), true, 50011, kAck);
    w.tcp(s(9.0), true, 50011, kRst);  // the peer aborts later
    TraceOptions o;
    o.servicePort = 8443;
    o.bootRealtimeUs = kBoot;
    const Json out = traceConnections(parsePcap(w.bytes).packets, o);
    const Json* f = findKind(out, "connection_refused");
    CHECK(f != nullptr);
    if (f) {
        CHECK_EQ(f->find("count")->asInt(), 2);
        CHECK(f->find("first_s")->asDouble() > 4.99 && f->find("first_s")->asDouble() < 5.01);
    }
    CHECK(findKind(out, "stale_connection_reset") == nullptr);
    CHECK(findKind(out, "peer_reset") != nullptr);
    CHECK_EQ(out.find("connections_total")->asInt(), 3);
}

void otherPortsIgnored() {
    PcapWriter w(1);
    w.tcp(s(1), true, 50000, kSyn);
    TraceOptions o;
    o.servicePort = 9999;
    const Json out = traceConnections(parsePcap(w.bytes).packets, o);
    CHECK_EQ(out.find("capture")->find("other_port_packets")->asInt(), 1);
    CHECK_EQ(out.find("connections_total")->asInt(), 0);
}

}  // namespace

int main() {
    decodes();
    staleAfterReboot();
    liveConnectionIsNotStale();
    refusedThenAccepted();
    otherPortsIgnored();
    return edgeagent::test::finish();
}
