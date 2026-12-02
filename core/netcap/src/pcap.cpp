#include "edgeagent/netcap/pcap.hpp"

#include <cstring>
#include <fstream>
#include <sstream>

namespace edgeagent::netcap {

namespace {

constexpr uint32_t kLinkEthernet = 1;
constexpr uint32_t kLinkRaw = 101;
constexpr uint32_t kLinkSll = 113;
constexpr uint32_t kLinkIpv4 = 228;
constexpr uint32_t kLinkSll2 = 276;

uint16_t be16(const uint8_t* p) { return static_cast<uint16_t>((p[0] << 8) | p[1]); }
uint32_t be32(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
}
uint32_t rd32(const uint8_t* p, bool swap) {
    uint32_t v;
    std::memcpy(&v, p, 4);
    return swap ? __builtin_bswap32(v) : v;
}

Tls classifyTls(const uint8_t* p, size_t avail) {
    if (avail < 3) return Tls::kNone;
    const uint8_t type = p[0];
    if (p[1] != 0x03 || p[2] > 0x04) return Tls::kOther;  // not a TLS record version
    switch (type) {
        case 20: return Tls::kChangeCipher;
        case 21: return Tls::kAlert;
        case 23: return Tls::kAppData;
        case 22:
            if (avail < 6) return Tls::kHandshakeOther;
            if (p[5] == 1) return Tls::kClientHello;
            if (p[5] == 2) return Tls::kServerHello;
            return Tls::kHandshakeOther;
        default: return Tls::kOther;
    }
}

}  // namespace

std::string ipText(uint32_t ip) {
    return std::to_string(ip >> 24) + "." + std::to_string((ip >> 16) & 0xff) + "." + std::to_string((ip >> 8) & 0xff) +
           "." + std::to_string(ip & 0xff);
}

bool decodeFrame(uint32_t linkType, const uint8_t* data, size_t caplen, Packet& out) {
    size_t off = 0;
    uint16_t proto = 0;
    switch (linkType) {
        case kLinkEthernet:
            if (caplen < 14) return false;
            proto = be16(data + 12);
            off = 14;
            if (proto == 0x8100 && caplen >= 18) {  // one VLAN tag
                proto = be16(data + 16);
                off = 18;
            }
            break;
        case kLinkSll:
            if (caplen < 16) return false;
            proto = be16(data + 14);
            off = 16;
            break;
        case kLinkSll2:
            if (caplen < 20) return false;
            proto = be16(data);
            off = 20;
            break;
        case kLinkRaw:
        case kLinkIpv4:
            proto = 0x0800;
            off = 0;
            break;
        default: return false;
    }
    if (proto != 0x0800 || caplen < off + 20) return false;
    const uint8_t* ip = data + off;
    if ((ip[0] >> 4) != 4) return false;
    const size_t ihl = static_cast<size_t>(ip[0] & 0x0f) * 4;
    if (ihl < 20 || caplen < off + ihl + 20 || ip[9] != 6) return false;  // TCP only
    if ((be16(ip + 6) & 0x1fff) != 0) return false;                     // not the first fragment
    const uint16_t totalLen = be16(ip + 2);
    const uint8_t* tcp = ip + ihl;
    const size_t thl = static_cast<size_t>(tcp[12] >> 4) * 4;
    if (thl < 20 || totalLen < ihl + thl) return false;
    out.srcIp = be32(ip + 12);
    out.dstIp = be32(ip + 16);
    out.srcPort = be16(tcp);
    out.dstPort = be16(tcp + 2);
    out.seq = be32(tcp + 4);
    out.ack = be32(tcp + 8);
    out.flags = tcp[13];
    out.payloadLen = static_cast<uint32_t>(totalLen - ihl - thl);
    const size_t payloadOff = off + ihl + thl;
    out.tls = out.payloadLen > 0 && caplen > payloadOff ? classifyTls(data + payloadOff, caplen - payloadOff) : Tls::kNone;
    return true;
}

PcapResult parsePcap(const std::string& bytes) {
    PcapResult r;
    const auto* b = reinterpret_cast<const uint8_t*>(bytes.data());
    if (bytes.size() < 24) {
        r.error = "shorter than a pcap header";
        return r;
    }
    uint32_t magic;
    std::memcpy(&magic, b, 4);
    bool swap = false;
    bool nano = false;
    if (magic == 0xa1b2c3d4u) {
    } else if (magic == 0xd4c3b2a1u) {
        swap = true;
    } else if (magic == 0xa1b23c4du) {
        nano = true;
    } else if (magic == 0x4d3cb2a1u) {
        swap = nano = true;
    } else {
        r.error = "not a classic pcap file (pcapng is not supported)";
        return r;
    }
    r.linkType = rd32(b + 20, swap) & 0x0fffffff;
    size_t pos = 24;
    while (pos + 16 <= bytes.size()) {
        const uint32_t sec = rd32(b + pos, swap);
        const uint32_t frac = rd32(b + pos + 4, swap);
        const uint32_t caplen = rd32(b + pos + 8, swap);
        if (caplen > 262144 || pos + 16 + caplen > bytes.size()) break;  // truncated tail
        ++r.stats.records;
        Packet p;
        if (decodeFrame(r.linkType, b + pos + 16, caplen, p)) {
            p.tsUs = static_cast<int64_t>(sec) * 1000000 + (nano ? frac / 1000 : frac);
            r.packets.push_back(p);
            ++r.stats.tcp;
        } else {
            ++r.stats.skipped;
        }
        pos += 16 + caplen;
    }
    r.ok = true;
    return r;
}

PcapResult readPcapFile(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    if (!f) {
        PcapResult r;
        r.error = "cannot open " + path;
        return r;
    }
    std::ostringstream ss;
    ss << f.rdbuf();
    return parsePcap(ss.str());
}

}  // namespace edgeagent::netcap
