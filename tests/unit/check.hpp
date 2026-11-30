#pragma once

// Tiny dependency-free assertion helpers for the unit tests.

#include <cmath>
#include <iostream>
#include <string>

namespace edgeagent::test {

inline int& failures() {
    static int count = 0;
    return count;
}

inline void fail(const char* file, int line, const std::string& what) {
    ++failures();
    std::cerr << file << ':' << line << ": FAILED: " << what << '\n';
}

inline int finish() {
    if (failures() == 0) return 0;
    std::cerr << failures() << " check(s) failed\n";
    return 1;
}

}  // namespace edgeagent::test

#define CHECK(cond)                                                     \
    do {                                                                \
        if (!(cond)) ::edgeagent::test::fail(__FILE__, __LINE__, #cond); \
    } while (0)

#define CHECK_EQ(a, b)                                                                  \
    do {                                                                                \
        const auto& va_ = (a);                                                          \
        const auto& vb_ = (b);                                                          \
        if (!(va_ == vb_)) {                                                            \
            std::cerr << "  left:  " << va_ << "\n  right: " << vb_ << '\n';            \
            ::edgeagent::test::fail(__FILE__, __LINE__, #a " == " #b);                  \
        }                                                                               \
    } while (0)

#define CHECK_NEAR(a, b, eps)                                                           \
    do {                                                                                \
        double va_ = (a), vb_ = (b);                                                    \
        if (std::fabs(va_ - vb_) > (eps)) {                                             \
            std::cerr << "  left:  " << va_ << "\n  right: " << vb_ << '\n';            \
            ::edgeagent::test::fail(__FILE__, __LINE__, #a " ~= " #b);                  \
        }                                                                               \
    } while (0)
