// Minimal test support: CHECK records failures, testResult() reports them.
#pragma once

#include <cstdio>

namespace macx::test {
inline int failures = 0;
inline int checks = 0;

inline int testResult() {
    std::printf("%d checks, %d failures\n", checks, failures);
    return failures == 0 && checks > 0 ? 0 : 1;
}
} // namespace macx::test

#define CHECK(condition)                                                                        \
    do {                                                                                        \
        ++macx::test::checks;                                                                   \
        if (!(condition)) {                                                                     \
            ++macx::test::failures;                                                             \
            std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #condition);  \
        }                                                                                       \
    } while (false)

#define CHECK_THROWS(expression, Exception)                                                     \
    do {                                                                                        \
        bool caught = false;                                                                    \
        try {                                                                                   \
            (void)(expression);                                                                 \
        } catch (const Exception&) {                                                            \
            caught = true;                                                                      \
        }                                                                                       \
        CHECK(caught && #expression " throws " #Exception);                                     \
    } while (false)
