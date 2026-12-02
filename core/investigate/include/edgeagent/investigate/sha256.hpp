#pragma once

// SHA-256 (FIPS 180-4) of a file, for tying a log baseline to the binary it was learned from.
// agentd links no crypto library; this is the plain algorithm, checked against the standard vectors.

#include <cstdint>
#include <string>

namespace edgeagent::investigate {

std::string sha256Hex(const std::string& data);
// "" when the file cannot be read.
std::string sha256File(const std::string& path);

}  // namespace edgeagent::investigate
