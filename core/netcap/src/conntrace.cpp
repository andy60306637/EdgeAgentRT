#include "edgeagent/netcap/conntrace.hpp"

#include <algorithm>
#include <map>
#include <string>

namespace edgeagent::netcap {

namespace {

struct Event {
    int64_t tsUs;
    bool in;
    std::string what;
    uint32_t count = 1;  // repeated data events are merged
};

struct Flow {
    uint32_t peerIp = 0;
    uint16_t peerPort = 0;
    int64_t firstUs = 0;
    int64_t lastUs = 0;
    bool openedBySyn = false;
    bool sawOutNonRst = false;  // this host answered with anything but RST
    bool sawSynAck = false;
    bool sawHello = false;
    int64_t helloUs = 0;
    int64_t firstInUs = 0;
    int64_t firstOutRstUs = 0;
    size_t inBeforeRst = 0;
    bool finBeforeRst = false;  // the peer was closing before this host's RST
    size_t synRefused = 0;
    size_t packetsIn = 0, packetsOut = 0;
    uint64_t bytesIn = 0, bytesOut = 0;
    std::string ended = "open";
    std::vector<Event> events;
    size_t droppedEvents = 0;
};

std::string what(const Packet& p) {
    if (p.flags & kRst) return "rst";
    if ((p.flags & kSyn) && (p.flags & kAck)) return "syn_ack";
    if (p.flags & kSyn) return "syn";
    if (p.flags & kFin) return "fin";
    switch (p.tls) {
        case Tls::kClientHello: return "tls_client_hello";
        case Tls::kServerHello: return "tls_server_hello";
        case Tls::kAlert: return "tls_alert";
        case Tls::kNone: return p.payloadLen ? "data" : "ack";
        default: return "data";
    }
}

}  // namespace

Json traceConnections(const std::vector<Packet>& packets, const TraceOptions& o) {
    std::vector<Packet> sorted = packets;
    std::stable_sort(sorted.begin(), sorted.end(), [](const Packet& a, const Packet& b) { return a.tsUs < b.tsUs; });

    const int64_t firstUs = sorted.empty() ? 0 : sorted.front().tsUs;
    const int64_t startUs = o.captureStartUs ? o.captureStartUs : firstUs;
    const bool bootBase = o.bootRealtimeUs > 0;
    const int64_t baseUs = bootBase ? o.bootRealtimeUs : startUs;
    auto rel = [baseUs](int64_t us) { return Json::number(static_cast<double>(us - baseUs) / 1e6, 3); };

    std::vector<Flow> flows;  // in order of first appearance; a new SYN on a used tuple starts a new flow
    std::map<std::pair<uint32_t, uint16_t>, size_t> open;
    size_t ignored = 0;

    for (const Packet& p : sorted) {
        bool in;
        if (p.dstPort == o.servicePort) in = true;
        else if (p.srcPort == o.servicePort) in = false;
        else {
            ++ignored;
            continue;
        }
        const uint32_t peerIp = in ? p.srcIp : p.dstIp;
        const uint16_t peerPort = in ? p.srcPort : p.dstPort;
        const auto key = std::make_pair(peerIp, peerPort);
        const bool newSyn = in && (p.flags & kSyn) && !(p.flags & kAck);
        auto it = open.find(key);
        if (it == open.end() || (newSyn && flows[it->second].ended != "open")) {
            Flow f;
            f.peerIp = peerIp;
            f.peerPort = peerPort;
            f.firstUs = p.tsUs;
            f.openedBySyn = newSyn;
            flows.push_back(f);
            open[key] = flows.size() - 1;
            it = open.find(key);
        }
        Flow& f = flows[it->second];
        f.lastUs = p.tsUs;
        const std::string w = what(p);
        if (in) {
            ++f.packetsIn;
            f.bytesIn += p.payloadLen;
            if (!f.firstInUs) f.firstInUs = p.tsUs;
            if (!f.firstOutRstUs) ++f.inBeforeRst;
            if (!f.firstOutRstUs && (p.flags & kFin)) f.finBeforeRst = true;
            if (w == "tls_client_hello" && !f.sawHello) {
                f.sawHello = true;
                f.helloUs = p.tsUs;
            }
            if (p.flags & kRst) f.ended = "rst_in";
            else if ((p.flags & kFin) && f.ended == "open") f.ended = "fin_in";
        } else {
            ++f.packetsOut;
            f.bytesOut += p.payloadLen;
            if (p.flags & kRst) {
                if (!f.firstOutRstUs) f.firstOutRstUs = p.tsUs;
                if (f.openedBySyn && !f.sawSynAck) ++f.synRefused;
                f.ended = "rst_out";
            } else {
                f.sawOutNonRst = true;
                if ((p.flags & kSyn) && (p.flags & kAck)) f.sawSynAck = true;
                if ((p.flags & kFin) && f.ended == "open") f.ended = "fin_out";
            }
        }
        // merge consecutive same-direction data/ack events
        if (!f.events.empty() && (w == "data" || w == "ack") && f.events.back().what == w && f.events.back().in == in) {
            ++f.events.back().count;
        } else if (f.events.size() < o.maxEventsPerConnection) {
            f.events.push_back({p.tsUs, in, w});
        } else {
            ++f.droppedEvents;
        }
    }

    Json findings = Json::array();
    // stale connections, and the same peer's next SYN
    for (size_t i = 0; i < flows.size(); ++i) {
        const Flow& f = flows[i];
        if (f.openedBySyn || !f.firstOutRstUs || f.sawOutNonRst || !f.firstInUs) continue;
        if (f.finBeforeRst) {
            // The peer's last segments of a connection it was already closing (its FIN, often with
            // its last request and TLS close_notify), retransmitted until this host was back after
            // a reboot. The peer gave the connection up; it does not keep using it.
            Json x = Json::object();
            x.set("kind", Json::string("late_close"));
            x.set("peer", Json::string(ipText(f.peerIp)));
            x.set("peer_port", Json::integer(f.peerPort));
            x.set("at_s", rel(f.firstInUs));
            x.set("reset_s", rel(f.firstOutRstUs));
            findings.push(std::move(x));
            continue;
        }
        Json x = Json::object();
        x.set("kind", Json::string("stale_connection_reset"));
        x.set("peer", Json::string(ipText(f.peerIp)));
        x.set("peer_port", Json::integer(f.peerPort));
        x.set("stale_first_s", rel(f.firstInUs));
        x.set("stale_segments", Json::integer(static_cast<int64_t>(f.inBeforeRst)));
        x.set("reset_s", rel(f.firstOutRstUs));
        Json reconnect;  // null if none
        for (size_t j = i + 1; j < flows.size(); ++j) {
            const Flow& g = flows[j];
            if (g.peerIp != f.peerIp || !g.openedBySyn || g.firstUs < f.firstOutRstUs) continue;
            reconnect = Json::object();
            reconnect.set("peer_port", Json::integer(g.peerPort));
            reconnect.set("syn_s", rel(g.firstUs));
            reconnect.set("after_reset_s", Json::number(static_cast<double>(g.firstUs - f.firstOutRstUs) / 1e6, 3));
            reconnect.set("established", Json::boolean(g.sawSynAck));
            if (g.sawHello) reconnect.set("tls_client_hello_s", rel(g.helloUs));
            break;
        }
        x.set("reconnect", reconnect);
        findings.push(std::move(x));
    }
    // refused SYNs per peer
    std::map<uint32_t, std::pair<std::pair<int64_t, int64_t>, size_t>> refused;
    for (const Flow& f : flows) {
        if (!f.synRefused) continue;
        auto& r = refused[f.peerIp];
        if (!r.second) r.first.first = f.firstUs;
        r.first.second = f.firstOutRstUs;
        r.second += f.synRefused;
    }
    for (const auto& [ip, r] : refused) {
        Json x = Json::object();
        x.set("kind", Json::string("connection_refused"));
        x.set("peer", Json::string(ipText(ip)));
        x.set("count", Json::integer(static_cast<int64_t>(r.second)));
        x.set("first_s", rel(r.first.first));
        x.set("last_s", rel(r.first.second));
        findings.push(std::move(x));
    }
    for (const Flow& f : flows) {
        const bool established = f.sawSynAck || (f.sawOutNonRst && !f.openedBySyn);
        if (f.ended == "rst_in" && established) {
            Json x = Json::object();
            x.set("kind", Json::string("peer_reset"));
            x.set("peer", Json::string(ipText(f.peerIp) + ":" + std::to_string(f.peerPort)));
            x.set("at_s", rel(f.lastUs));
            findings.push(std::move(x));
        } else if (f.ended == "rst_out" && established && f.sawOutNonRst) {
            Json x = Json::object();
            x.set("kind", Json::string("local_reset"));
            x.set("peer", Json::string(ipText(f.peerIp) + ":" + std::to_string(f.peerPort)));
            x.set("at_s", rel(f.firstOutRstUs));
            findings.push(std::move(x));
        }
    }

    Json conns = Json::array();
    const size_t from = flows.size() > o.maxConnections ? flows.size() - o.maxConnections : 0;
    for (size_t i = from; i < flows.size(); ++i) {
        const Flow& f = flows[i];
        Json c = Json::object();
        c.set("peer", Json::string(ipText(f.peerIp) + ":" + std::to_string(f.peerPort)));
        c.set("opened_by", Json::string(f.openedBySyn ? "syn" : "midstream"));
        c.set("first_s", rel(f.firstUs));
        c.set("last_s", rel(f.lastUs));
        c.set("ended", Json::string(f.ended));
        c.set("packets_in", Json::integer(static_cast<int64_t>(f.packetsIn)));
        c.set("packets_out", Json::integer(static_cast<int64_t>(f.packetsOut)));
        c.set("bytes_in", Json::integer(static_cast<int64_t>(f.bytesIn)));
        c.set("bytes_out", Json::integer(static_cast<int64_t>(f.bytesOut)));
        Json ev = Json::array();
        for (const Event& e : f.events) {
            Json j = Json::object();
            j.set("t_s", rel(e.tsUs));
            j.set("dir", Json::string(e.in ? "in" : "out"));
            j.set("what", Json::string(e.what));
            if (e.count > 1) j.set("count", Json::integer(e.count));
            ev.push(std::move(j));
        }
        c.set("events", std::move(ev));
        if (f.droppedEvents) c.set("events_dropped", Json::integer(static_cast<int64_t>(f.droppedEvents)));
        conns.push(std::move(c));
    }

    Json out = Json::object();
    out.set("service_port", Json::integer(o.servicePort));
    out.set("time_base", Json::string(bootBase ? "boot" : "capture_start"));
    Json cap = Json::object();
    cap.set("start_s", rel(startUs));
    cap.set("first_packet_s", sorted.empty() ? Json() : rel(firstUs));
    cap.set("last_packet_s", sorted.empty() ? Json() : rel(sorted.back().tsUs));
    cap.set("tcp_packets", Json::integer(static_cast<int64_t>(sorted.size() - ignored)));
    cap.set("other_port_packets", Json::integer(static_cast<int64_t>(ignored)));
    out.set("capture", std::move(cap));
    out.set("connections_total", Json::integer(static_cast<int64_t>(flows.size())));
    out.set("connections", std::move(conns));
    out.set("findings", std::move(findings));
    return out;
}

}  // namespace edgeagent::netcap
