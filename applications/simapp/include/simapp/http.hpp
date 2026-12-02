#pragma once

// Minimal HTTP/1.1 request framing for the app's peer API (keep-alive, Content-Length bodies).
//   POST /register   the peer announces itself (init stage 8 waits for it)
//   GET  /status     state, frame rate, uptime
//   POST /data       a payload from the peer; acknowledged

#include <cstddef>
#include <string>

namespace simapp::http {

struct Request {
    std::string method;
    std::string path;
    std::string body;
};

enum class Parse { Incomplete, Ok, Bad };

// Takes one complete request off the front of `buffer`. Bodies above `maxBody` are Bad.
Parse take(std::string& buffer, Request& out, size_t maxBody = 64 * 1024);

std::string response(int code, const std::string& json);

}  // namespace simapp::http
