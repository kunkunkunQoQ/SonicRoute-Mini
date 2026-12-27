#pragma once

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <exception>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace sr::test {

struct RequireAbort {};

struct TestCase {
    const char* suite = "";
    const char* name  = "";
    void (*fn)()      = nullptr;
};

inline std::vector<TestCase>& Registry() {
    static std::vector<TestCase> cases;
    return cases;
}

struct TestRegistrar {
    TestRegistrar(const char* suite, const char* name, void (*fn)()) {
        Registry().push_back(TestCase{suite, name, fn});
    }
};

inline int& CurrentTestFailures() noexcept {
    static int failures = 0;
    return failures;
}

template <typename A, typename B>
[[nodiscard]] bool ValuesEqual(const A& a, const B& b) noexcept {
    if constexpr (std::is_integral_v<A> && std::is_integral_v<B> &&
                  !std::is_same_v<A, bool> && !std::is_same_v<B, bool> &&
                  (std::is_signed_v<A> != std::is_signed_v<B>)) {
        return std::cmp_equal(a, b);
    } else {
        return a == b;
    }
}

template <typename T>
std::string FormatVal(const T& v) {
    char buf[64]{};
    if constexpr (std::is_same_v<T, bool>) {
        return v ? "true" : "false";
    } else if constexpr (std::is_same_v<T, std::string> || std::is_same_v<T, std::string_view>) {
        return std::string("\"") + std::string(v) + "\"";
    } else if constexpr (std::is_same_v<T, const char*> || std::is_same_v<T, char*>) {
        return v ? (std::string("\"") + v + "\"") : std::string("nullptr");
    } else if constexpr (std::is_same_v<T, std::wstring> || std::is_same_v<T, std::wstring_view> ||
                         std::is_same_v<T, const wchar_t*> || std::is_same_v<T, wchar_t*>) {
        std::wstring_view wsv;
        if constexpr (std::is_pointer_v<T>) {
            if (!v) return "nullptr";
            wsv = v;
        } else {
            wsv = v;
        }
        std::string out = "L\"";
        for (wchar_t c : wsv) {
            if (c >= 0x20 && c < 0x7F) {
                out.push_back(static_cast<char>(c));
            } else {
                _snprintf_s(buf, sizeof(buf), _TRUNCATE, "\\u%04X", static_cast<unsigned>(static_cast<uint16_t>(c)));
                out.append(buf);
            }
        }
        out.push_back('"');
        return out;
    } else if constexpr (std::is_enum_v<T>) {
        using U = std::underlying_type_t<T>;
        return FormatVal(static_cast<U>(v));
    } else if constexpr (std::is_integral_v<T>) {
        if constexpr (std::is_signed_v<T>) {
            _snprintf_s(buf, sizeof(buf), _TRUNCATE, "%lld", static_cast<long long>(v));
        } else {
            _snprintf_s(buf, sizeof(buf), _TRUNCATE, "%llu", static_cast<unsigned long long>(v));
        }
        return buf;
    } else if constexpr (std::is_floating_point_v<T>) {
        _snprintf_s(buf, sizeof(buf), _TRUNCATE, "%.6g", static_cast<double>(v));
        return buf;
    } else if constexpr (std::is_same_v<T, std::nullptr_t>) {
        return "nullptr";
    } else if constexpr (std::is_pointer_v<T>) {
        _snprintf_s(buf, sizeof(buf), _TRUNCATE, "%p", static_cast<const void*>(v));
        return buf;
    } else {
        return "{object}";
    }
}

inline void RecordFailure(const char* file, int line, const char* expr, const std::string& detail = {}) {
    ++CurrentTestFailures();
    if (detail.empty()) {
        std::fprintf(stderr, "  %s(%d): assertion failed: %s\n", file, line, expr);
    } else {
        std::fprintf(stderr, "  %s(%d): assertion failed: %s [%s]\n", file, line, expr, detail.c_str());
    }
}

inline void CheckBool(const char* file, int line, const char* expr, bool cond, bool expected, bool fatal) {
    if (cond != expected) {
        RecordFailure(file, line, expr, expected ? "expected true" : "expected false");
        if (fatal) throw RequireAbort{};
    }
}

template <typename A, typename B>
inline void CheckEq(const char* file, int line, const char* ea, const char* eb, const A& a, const B& b, bool fatal) {
    if (!ValuesEqual(a, b)) {
        std::string detail = "actual=" + FormatVal(a) + ", expected=" + FormatVal(b);
        std::string expr = std::string(ea) + " == " + eb;
        RecordFailure(file, line, expr.c_str(), detail);
        if (fatal) throw RequireAbort{};
    }
}

template <typename A, typename B>
inline void CheckNe(const char* file, int line, const char* ea, const char* eb, const A& a, const B& b, bool fatal) {
    if (ValuesEqual(a, b)) {
        std::string detail = "both=" + FormatVal(a);
        std::string expr = std::string(ea) + " != " + eb;
        RecordFailure(file, line, expr.c_str(), detail);
        if (fatal) throw RequireAbort{};
    }
}

inline void CheckNear(const char* file, int line, const char* ea, const char* eb, double a, double b, double eps) {
    const double diff = std::fabs(a - b);
    if (!(diff <= eps)) {
        char buf[128]{};
        _snprintf_s(buf, sizeof(buf), _TRUNCATE, "actual=%.6g, expected=%.6g, diff=%.6g > eps=%.6g", a, b, diff, eps);
        std::string expr = std::string("|") + ea + " - " + eb + "| <= eps";
        RecordFailure(file, line, expr.c_str(), buf);
    }
}

inline int RunAllTests(int argc, char** argv, void (*after_each_test)() = nullptr) {
    std::string_view filter;
    bool list_only = false;
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg = argv[i] ? argv[i] : "";
        if (arg == "--list") {
            list_only = true;
        } else if (arg.rfind("--filter=", 0) == 0) {
            filter = arg.substr(9);
        } else if (!arg.empty() && arg[0] != '-') {
            filter = arg;
        }
    }

    const auto& tests = Registry();
    int total = 0;
    int passed = 0;
    int failed = 0;

    for (const auto& tc : tests) {
        const std::string full_name = std::string(tc.suite) + "." + tc.name;
        if (!filter.empty() && full_name.find(filter) == std::string::npos) {
            continue;
        }
        if (list_only) {
            std::printf("%s\n", full_name.c_str());
            continue;
        }
        ++total;
        CurrentTestFailures() = 0;
        std::printf("[ RUN      ] %s\n", full_name.c_str());
        std::fflush(stdout);

        const std::clock_t t0 = std::clock();
        try {
            tc.fn();
        } catch (const RequireAbort&) {
            // Failure already recorded
        } catch (const std::exception& e) {
            RecordFailure(__FILE__, __LINE__, "uncaught std::exception", e.what() ? e.what() : "");
        } catch (...) {
            RecordFailure(__FILE__, __LINE__, "uncaught exception");
        }
        if (after_each_test) {
            after_each_test();
        }
        const std::clock_t t1 = std::clock();
        const double ms = (static_cast<double>(t1 - t0) * 1000.0) / static_cast<double>(CLOCKS_PER_SEC);

        if (CurrentTestFailures() == 0) {
            ++passed;
            std::printf("[       OK ] %s (%.1f ms)\n", full_name.c_str(), ms);
        } else {
            ++failed;
            std::printf("[  FAILED  ] %s (%.1f ms, %d failure(s))\n", full_name.c_str(), ms, CurrentTestFailures());
        }
    }

    if (!list_only) {
        std::printf("[==========] %d/%d tests passed (%d failed)\n", passed, total, failed);
    }
    return failed == 0 ? 0 : 1;
}

} // namespace sr::test

using sr::test::RunAllTests;

#define SR_TEST_CONCAT_IMPL(a, b) a##b
#define SR_TEST_CONCAT(a, b) SR_TEST_CONCAT_IMPL(a, b)

#define SR_TEST(suite, name)                                                                  \
    static void SR_TEST_CONCAT(SrTestFn_##suite##_, name)();                                  \
    static const ::sr::test::TestRegistrar SR_TEST_CONCAT(SrTestReg_##suite##_, name)(        \
        #suite, #name, &SR_TEST_CONCAT(SrTestFn_##suite##_, name));                           \
    static void SR_TEST_CONCAT(SrTestFn_##suite##_, name)()

#define SR_EXPECT_TRUE(expr)                                                                  \
    ::sr::test::CheckBool(__FILE__, __LINE__, #expr, static_cast<bool>(expr), true, false)

#define SR_EXPECT_FALSE(expr)                                                                 \
    ::sr::test::CheckBool(__FILE__, __LINE__, #expr, static_cast<bool>(expr), false, false)

#define SR_EXPECT_EQ(actual, expected)                                                        \
    ::sr::test::CheckEq(__FILE__, __LINE__, #actual, #expected, (actual), (expected), false)

#define SR_EXPECT_NE(actual, expected)                                                        \
    ::sr::test::CheckNe(__FILE__, __LINE__, #actual, #expected, (actual), (expected), false)

#define SR_EXPECT_NEAR(actual, expected, eps)                                                 \
    ::sr::test::CheckNear(__FILE__, __LINE__, #actual, #expected,                             \
                          static_cast<double>(actual), static_cast<double>(expected),         \
                          static_cast<double>(eps))

#define SR_REQUIRE(expr)                                                                      \
    ::sr::test::CheckBool(__FILE__, __LINE__, #expr, static_cast<bool>(expr), true, true)

#define SR_REQUIRE_EQ(actual, expected)                                                       \
    ::sr::test::CheckEq(__FILE__, __LINE__, #actual, #expected, (actual), (expected), true)
