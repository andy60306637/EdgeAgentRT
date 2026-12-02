#include "edgeagent/investigate/connwatch.hpp"

#include <sstream>

namespace edgeagent::investigate {

int64_t outRstsFromSnmp(const std::string& snmp) {
    std::istringstream in(snmp);
    std::string header, values;
    while (std::getline(in, header)) {
        if (header.rfind("Tcp:", 0) != 0) continue;
        if (!std::getline(in, values) || values.rfind("Tcp:", 0) != 0) return -1;
        std::istringstream h(header), v(values);
        std::string name, val;
        while (h >> name && v >> val)
            if (name == "OutRsts") return std::strtoll(val.c_str(), nullptr, 10);
        return -1;
    }
    return -1;
}

std::vector<Json> ConnAnomalyDetector::feed(const Json& trace, int port, const std::string& unit, int64_t readyBootMs) {
    std::vector<Json> out;
    const Json* fs = trace.find("findings");
    const std::string* base = trace.findString("time_base");
    const bool boot = base && *base == "boot";
    if (!fs || !fs->isArray()) return out;
    auto num = [](const Json& j, const char* k) {
        const Json* v = j.find(k);
        return v && v->isNumber() ? v->asDouble() : -1.0;
    };
    for (const Json& f : fs->items()) {
        const std::string* kind = f.findString("kind");
        const std::string* peer = f.findString("peer");
        if (!kind || !peer) continue;
        std::string key;
        if (*kind == "stale_connection_reset") {
            key = *kind + "|" + *peer + "|" + std::to_string(static_cast<int64_t>(num(f, "peer_port"))) + "|" +
                  std::to_string(static_cast<int64_t>(num(f, "stale_first_s") * 1000));
        } else if (*kind == "connection_refused") {
            const double last = num(f, "last_s");
            if (!boot || readyBootMs < 0 || last < 0 || last * 1000 <= static_cast<double>(readyBootMs) + 1000) continue;
            key = *kind + "|" + *peer + "|after_ready|" + std::to_string(readyBootMs);
        } else {
            continue;
        }
        if (!reported_.insert(key).second) continue;
        Json data = Json::object();
        data.set("port", Json::integer(port));
        data.set("finding", f);
        if (*kind == "connection_refused") data.set("after_ready", Json::boolean(true)).set("ready_boot_ms", Json::integer(readyBootMs));
        Json ev = Json::object();
        ev.set("type", Json::string("peer_connection_anomaly"));
        ev.set("source", Json::string("connection_monitor"));
        ev.set("severity", Json::string("warning"));
        ev.set("resource_id", Json::string(unit));
        ev.set("data", std::move(data));
        out.push_back(std::move(ev));
    }
    return out;
}

}  // namespace edgeagent::investigate
