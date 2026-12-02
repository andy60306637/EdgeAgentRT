#pragma once

// Classic pcap reading and TCP/IPv4 header decoding for the connection analyser (F14).
// No libpcap: the format is small, and agentd must not need capture privileges to read files
// the capture daemon wrote. Link types: Ethernet, Linux cooked v1/v2 ("any" device), raw IPv4.
// Only IPv4 TCP is decoded; anything else is counted and skipped.

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace edgeagent::netcap {

enum TcpFlag : uint8_t { kFin = 0x01, kSyn = 0x02, kRst = 0x04, kPsh = 0x08, kAck = 0x10 };

// What the first payload bytes say about TLS (a record header, and for handshakes the type).
enum class Tls : uint8_t { kNone, kClientHello, kServerHello, kHandshakeOther, kAppData, kAlert, kChangeCipher, kOther };

struct Packet {
    int64_t tsUs = 0;  // capture timestamp (CLOCK_REALTIME), microseconds
    uint32_t srcIp = 0;  // host byte order
    uint32_t dstIp = 0;
    uint16_t srcPort = 0;
    uint16_t dstPort = 0;
    uint8_t flags = 0;
    uint32_t seq = 0;
    uint32_t ack = 0;
    uint32_t payloadLen = 0;  // from the IP total length, not the captured bytes (snaplen)
    Tls tls = Tls::kNone;
};

struct PcapStats {
    size_t records = 0;
    size_t tcp = 0;
    size_t skipped = 0;  // not IPv4/TCP, or truncated headers
};

struct PcapResult {
    bool ok = false;
    std::string error;
    uint32_t linkType = 0;
    std::vector<Packet> packets;
    PcapStats stats;
};

// Decodes a whole pcap file held in memory. Stops (ok=false) on a bad global header; a truncated
// last record is ignored (a capture file that is still being written).
PcapResult parsePcap(const std::string& bytes);
PcapResult readPcapFile(const std::string& path);

// Decodes one link-layer frame; false if it is not IPv4/TCP with complete headers.
bool decodeFrame(uint32_t linkType, const uint8_t* data, size_t caplen, Packet& out);

std::string ipText(uint32_t ip);

}  // namespace edgeagent::netcap
