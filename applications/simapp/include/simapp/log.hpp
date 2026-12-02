#pragma once

// Logging (log4cplus). Every product line carries a stable code in the MDC, so a baseline can
// be built from codes and timings while the text stays readable:
//   2026-12-02 14:20:01.932 INFO  [init] simapp.init code=I049 - sim0 up 10.99.0.2/24 (812 ms)
//
// Two appenders, as a product has: console (journald) and a size-capped rolling file (the file
// an engineer would ask a customer to send back). A properties file, if present, replaces the
// default product configuration. The ground-truth logger simapp.fault is always configured here,
// writes only to its own file and never reaches the product log.

#include <log4cplus/logger.h>
#include <log4cplus/loglevel.h>

#include <string>

namespace simapp {

struct Config;

namespace logs {

// Before the config is read: console only, so a config error is still logged.
void setupBootstrap();
// After the config: the product appenders and the fault logger. Returns a warning (empty if
// none) to log once the product logger works.
std::string setup(const Config& config);

log4cplus::Logger get(const char* name);  // "simapp.init", ...

// Writes one product line with `code` in the MDC.
void line(const log4cplus::Logger& logger, log4cplus::LogLevel level, const char* code, const std::string& message);

inline void info(const log4cplus::Logger& l, const char* code, const std::string& m) { line(l, log4cplus::INFO_LOG_LEVEL, code, m); }
inline void warn(const log4cplus::Logger& l, const char* code, const std::string& m) { line(l, log4cplus::WARN_LOG_LEVEL, code, m); }
inline void error(const log4cplus::Logger& l, const char* code, const std::string& m) { line(l, log4cplus::ERROR_LOG_LEVEL, code, m); }
inline void debug(const log4cplus::Logger& l, const char* code, const std::string& m) { line(l, log4cplus::DEBUG_LOG_LEVEL, code, m); }

// Ground truth: one line per injected fault, to the fault log only.
void groundTruth(const std::string& message);

void nameThread(const char* name);

}  // namespace logs
}  // namespace simapp
