#pragma once

// Synthetic classic pcap files for the connection tests (F14): host 10.0.0.2 serves port 8443,
// the peer is 10.0.0.9.

#include <cstdint>
#include <string>

#include "edgeagent/netcap/pcap.hpp"

namespace edgeagent::test {

constexpr uint32_t kHost = 0x0a000002;
constexpr uint32_t kPeer = 0x0a000009;

inline void put16(std::string& s, uint16_t v) {
    s.push_back(static_cast<char>(v >> 8));
    s.push_back(static_cast<char>(v & 0xff));
}
inline void put32(std::string& s, uint32_t v) {
    put16(s, static_cast<uint16_t>(v >> 16));
    put16(s, static_cast<uint16_t>(v & 0xffff));
}
inline void le32(std::string& s, uint32_t v) {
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


}  // namespace edgeagent::test
