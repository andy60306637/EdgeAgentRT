#include "simapp/http.hpp"

#include <cctype>
#include <cerrno>
#include <cstdlib>
#include <sstream>

namespace simapp::http {

namespace {

std::string lower(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

}  // namespace

Parse take(std::string& buffer, Request& out, size_t maxBody) {
    const auto end = buffer.find("\r\n\r\n");
    if (end == std::string::npos) return buffer.size() > 16 * 1024 ? Parse::Bad : Parse::Incomplete;
    std::istringstream head(buffer.substr(0, end));
    std::string line;
    if (!std::getline(head, line)) return Parse::Bad;
    if (!line.empty() && line.back() == '\r') line.pop_back();
    std::istringstream rl(line);
    std::string version;
    if (!(rl >> out.method >> out.path >> version) || version.rfind("HTTP/1.", 0) != 0) return Parse::Bad;
    size_t length = 0;
    while (std::getline(head, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const auto colon = line.find(':');
        if (colon == std::string::npos) return Parse::Bad;
        if (lower(line.substr(0, colon)) == "content-length") {
            const std::string v = line.substr(colon + 1);
            char* e = nullptr;
            errno = 0;
            const unsigned long long n = std::strtoull(v.c_str(), &e, 10);
            if (errno || e == v.c_str() || n > maxBody) return Parse::Bad;
            length = static_cast<size_t>(n);
        }
    }
    const size_t total = end + 4 + length;
    if (buffer.size() < total) return Parse::Incomplete;
    out.body = buffer.substr(end + 4, length);
    buffer.erase(0, total);
    return Parse::Ok;
}

std::string response(int code, const std::string& json) {
    const char* reason = code == 200 ? "OK" : code == 404 ? "Not Found" : code == 400 ? "Bad Request" : "Error";
    return "HTTP/1.1 " + std::to_string(code) + " " + reason +
           "\r\nContent-Type: application/json\r\nContent-Length: " + std::to_string(json.size()) +
           "\r\nConnection: keep-alive\r\n\r\n" + json;
}

}  // namespace simapp::http
