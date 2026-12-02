#include "simapp/log.hpp"

#include "simapp/config.hpp"

#include <log4cplus/configurator.h>
#include <log4cplus/consoleappender.h>
#include <log4cplus/fileappender.h>
#include <log4cplus/layout.h>
#include <log4cplus/mdc.h>
#include <log4cplus/nullappender.h>
#include <log4cplus/thread/threads.h>

#include <sys/stat.h>

#include <cerrno>
#include <cstring>
#include <memory>

namespace simapp::logs {

namespace {

const char* const kPattern = "%D{%Y-%m-%d %H:%M:%S.%q} %-5p [%t] %c code=%X{code} - %m%n";

log4cplus::tstring T(const std::string& s) { return LOG4CPLUS_STRING_TO_TSTRING(s); }

// mkdir -p for the parent directory of `path`; returns "" or an error text.
std::string makeParent(const std::string& path) {
    const auto slash = path.rfind('/');
    if (slash == std::string::npos || slash == 0) return "";
    const std::string dir = path.substr(0, slash);
    std::string cur;
    for (size_t i = 1; i <= dir.size(); ++i) {
        if (i == dir.size() || dir[i] == '/') {
            cur = dir.substr(0, i);
            if (mkdir(cur.c_str(), 0750) != 0 && errno != EEXIST) return cur + ": " + std::strerror(errno);
        }
    }
    return "";
}

log4cplus::SharedAppenderPtr console() {
    log4cplus::SharedAppenderPtr a(new log4cplus::ConsoleAppender(false, true));  // stdout, immediate flush
    a->setName(LOG4CPLUS_TEXT("console"));
    a->setLayout(std::unique_ptr<log4cplus::Layout>(new log4cplus::PatternLayout(LOG4CPLUS_TEXT(kPattern))));
    return a;
}

}  // namespace

void setupBootstrap() {
    auto root = log4cplus::Logger::getRoot();
    root.removeAllAppenders();
    root.addAppender(console());
    root.setLogLevel(log4cplus::INFO_LOG_LEVEL);
}

std::string setup(const Config& config) {
    std::string warning;
    auto root = log4cplus::Logger::getRoot();
    struct stat st {};
    if (!config.logProperties.empty() && stat(config.logProperties.c_str(), &st) == 0) {
        root.removeAllAppenders();
        log4cplus::PropertyConfigurator::doConfigure(T(config.logProperties));
    } else {
        root.removeAllAppenders();
        root.addAppender(console());
        const std::string err = makeParent(config.logFile);
        if (err.empty()) {
            log4cplus::SharedAppenderPtr file(new log4cplus::RollingFileAppender(
                T(config.logFile), 1024 * 1024, 3, true, true));  // 4 x 1 MiB, immediate flush, create dirs
            file->setName(LOG4CPLUS_TEXT("file"));
            file->setLayout(std::unique_ptr<log4cplus::Layout>(new log4cplus::PatternLayout(LOG4CPLUS_TEXT(kPattern))));
            root.addAppender(file);
        } else {
            warning = "log file disabled: " + err;
        }
        root.setLogLevel(log4cplus::INFO_LOG_LEVEL);
    }

    // Ground truth: its own file only, whatever the properties say.
    auto fault = log4cplus::Logger::getInstance(LOG4CPLUS_TEXT("simapp.fault"));
    fault.removeAllAppenders();
    fault.setAdditivity(false);
    fault.setLogLevel(log4cplus::INFO_LOG_LEVEL);
    const std::string err = makeParent(config.faultLog);
    if (err.empty()) {
        log4cplus::SharedAppenderPtr file(new log4cplus::FileAppender(T(config.faultLog), std::ios_base::app, true, true));
        file->setName(LOG4CPLUS_TEXT("ground-truth"));
        file->setLayout(std::unique_ptr<log4cplus::Layout>(
            new log4cplus::PatternLayout(LOG4CPLUS_TEXT("%D{%Y-%m-%d %H:%M:%S.%q} [%t] %m%n"))));
        fault.addAppender(file);
    } else {
        fault.addAppender(log4cplus::SharedAppenderPtr(new log4cplus::NullAppender()));
        if (!warning.empty()) warning += "; ";
        warning += "fault log disabled: " + err;
    }
    return warning;
}

log4cplus::Logger get(const char* name) { return log4cplus::Logger::getInstance(LOG4CPLUS_C_STR_TO_TSTRING(name)); }

void line(const log4cplus::Logger& logger, log4cplus::LogLevel level, const char* code, const std::string& message) {
    if (!logger.isEnabledFor(level)) return;
    auto& mdc = log4cplus::getMDC();
    mdc.put(LOG4CPLUS_TEXT("code"), LOG4CPLUS_C_STR_TO_TSTRING(code));
    logger.forcedLog(level, T(message));
    mdc.remove(LOG4CPLUS_TEXT("code"));
}

void groundTruth(const std::string& message) {
    static const auto fault = log4cplus::Logger::getInstance(LOG4CPLUS_TEXT("simapp.fault"));
    fault.forcedLog(log4cplus::INFO_LOG_LEVEL, T(message));
}

void nameThread(const char* name) { log4cplus::thread::setCurrentThreadName(LOG4CPLUS_C_STR_TO_TSTRING(name)); }

}  // namespace simapp::logs
