// SPDX-License-Identifier: Apache-2.0
// Minimal GoogleTest-compatible test harness.
//
// Used ONLY when GoogleTest is neither installed nor downloadable (offline
// builds). It implements the subset of the GoogleTest API used by the
// StateFlow test suite: TEST, TEST_F, EXPECT_* / ASSERT_* comparisons,
// EXPECT_NEAR, EXPECT_THROW / EXPECT_NO_THROW and streamed failure messages.
// CI builds against real GoogleTest (see tests/CMakeLists.txt).
#pragma once

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <iostream>
#include <optional>
#include <sstream>
#include <string>
#include <type_traits>
#include <vector>

namespace testing {

class Test {
public:
    virtual ~Test() = default;
    virtual void SetUp() {}
    virtual void TearDown() {}
    virtual void TestBody() = 0;
};

struct Message {
    std::ostringstream ss;
    Message() = default;
    Message(const Message& o) { ss << o.ss.str(); }
    template <class T>
    Message& operator<<(const T& v) {
        ss << v;
        return *this;
    }
};

namespace internal {

struct TestInfo {
    std::string suite, name;
    std::function<void()> fn;
};

inline std::vector<TestInfo>& registry() {
    static std::vector<TestInfo> r;
    return r;
}

inline bool& current_failed() {
    static bool f = false;
    return f;
}

struct Registrar {
    Registrar(const char* suite, const char* name, std::function<void()> fn) {
        registry().push_back({suite, name, std::move(fn)});
    }
};

struct AssertHelper {
    const char* file;
    int line;
    std::string msg;
    AssertHelper(const char* f, int l, std::string m) : file(f), line(l), msg(std::move(m)) {}
    void operator=(const Message& m) const {
        current_failed() = true;
        std::cerr << file << ":" << line << ": Failure\n" << msg;
        std::string extra = m.ss.str();
        if (!extra.empty()) std::cerr << "\n" << extra;
        std::cerr << "\n";
    }
};

template <class T>
std::string print(const T& v) {
    if constexpr (std::is_same_v<T, std::nullptr_t>) {
        return "nullptr";
    } else if constexpr (std::is_enum_v<T>) {
        return std::to_string(static_cast<long long>(v));
    } else if constexpr (requires(std::ostream& os, const T& x) { os << x; }) {
        std::ostringstream ss;
        ss << v;
        return ss.str();
    } else {
        return "<unprintable value>";
    }
}

struct CheckResult {
    bool ok = true;
    std::string msg;
};

template <class A, class B, class Pred>
CheckResult binary(const char* ea, const char* eb, const A& a, const B& b, Pred pred, const char* op) {
    if (pred(a, b)) return {};
    return {false, std::string("Expected: (") + ea + ") " + op + " (" + eb + "), actual: " + print(a) + " vs " + print(b)};
}

inline CheckResult boolean(bool v, const char* expr, bool expected) {
    if (v == expected) return {};
    return {false, std::string("Value of: ") + expr + "\n  Actual: " + (v ? "true" : "false") +
                       "\nExpected: " + (expected ? "true" : "false")};
}

inline CheckResult near(double a, double b, double tol, const char* ea, const char* eb) {
    if (std::fabs(a - b) <= tol) return {};
    std::ostringstream ss;
    ss << "The difference between " << ea << " and " << eb << " is " << std::fabs(a - b) << ", which exceeds " << tol
       << " (" << a << " vs " << b << ")";
    return {false, ss.str()};
}

}  // namespace internal

inline void InitGoogleTest(int*, char**) {}

}  // namespace testing

#define SF_TEST_CHECK_(result_expr, on_fail)                                                    \
    switch (0)                                                                                  \
    case 0:                                                                                     \
    default:                                                                                    \
        if (const ::testing::internal::CheckResult sf_r_ = (result_expr); sf_r_.ok)             \
            ;                                                                                   \
        else                                                                                    \
            on_fail ::testing::internal::AssertHelper(__FILE__, __LINE__, sf_r_.msg) = ::testing::Message()

#define SF_NONFATAL_
#define SF_FATAL_ return

#define SF_BIN_(a, b, op, fatal) \
    SF_TEST_CHECK_(::testing::internal::binary(#a, #b, (a), (b), [](const auto& x, const auto& y) { return x op y; }, #op), fatal)

#define EXPECT_EQ(a, b) SF_BIN_(a, b, ==, SF_NONFATAL_)
#define EXPECT_NE(a, b) SF_BIN_(a, b, !=, SF_NONFATAL_)
#define EXPECT_LT(a, b) SF_BIN_(a, b, <, SF_NONFATAL_)
#define EXPECT_LE(a, b) SF_BIN_(a, b, <=, SF_NONFATAL_)
#define EXPECT_GT(a, b) SF_BIN_(a, b, >, SF_NONFATAL_)
#define EXPECT_GE(a, b) SF_BIN_(a, b, >=, SF_NONFATAL_)
#define ASSERT_EQ(a, b) SF_BIN_(a, b, ==, SF_FATAL_)
#define ASSERT_NE(a, b) SF_BIN_(a, b, !=, SF_FATAL_)
#define ASSERT_LT(a, b) SF_BIN_(a, b, <, SF_FATAL_)
#define ASSERT_LE(a, b) SF_BIN_(a, b, <=, SF_FATAL_)
#define ASSERT_GT(a, b) SF_BIN_(a, b, >, SF_FATAL_)
#define ASSERT_GE(a, b) SF_BIN_(a, b, >=, SF_FATAL_)
#define EXPECT_TRUE(c) SF_TEST_CHECK_(::testing::internal::boolean(static_cast<bool>(c), #c, true), SF_NONFATAL_)
#define EXPECT_FALSE(c) SF_TEST_CHECK_(::testing::internal::boolean(static_cast<bool>(c), #c, false), SF_NONFATAL_)
#define ASSERT_TRUE(c) SF_TEST_CHECK_(::testing::internal::boolean(static_cast<bool>(c), #c, true), SF_FATAL_)
#define ASSERT_FALSE(c) SF_TEST_CHECK_(::testing::internal::boolean(static_cast<bool>(c), #c, false), SF_FATAL_)
#define EXPECT_NEAR(a, b, tol) SF_TEST_CHECK_(::testing::internal::near((a), (b), (tol), #a, #b), SF_NONFATAL_)
#define ASSERT_NEAR(a, b, tol) SF_TEST_CHECK_(::testing::internal::near((a), (b), (tol), #a, #b), SF_FATAL_)
#define EXPECT_DOUBLE_EQ(a, b) EXPECT_NEAR(a, b, 1e-9 * (1.0 + std::fabs(static_cast<double>(b))))

#define SF_THROW_(stmt, exc, fatal)                                                                  \
    SF_TEST_CHECK_(([&]() -> ::testing::internal::CheckResult {                                      \
                       try {                                                                         \
                           stmt;                                                                     \
                       } catch (const exc&) {                                                        \
                           return {};                                                                \
                       } catch (...) {                                                               \
                           return {false, "Expected: " #stmt " throws " #exc "; threw another type"}; \
                       }                                                                             \
                       return {false, "Expected: " #stmt " throws " #exc "; threw nothing"};          \
                   })(),                                                                             \
                   fatal)
#define EXPECT_THROW(stmt, exc) SF_THROW_(stmt, exc, SF_NONFATAL_)
#define ASSERT_THROW(stmt, exc) SF_THROW_(stmt, exc, SF_FATAL_)
#define EXPECT_NO_THROW(stmt)                                                                         \
    SF_TEST_CHECK_(([&]() -> ::testing::internal::CheckResult {                                       \
                       try {                                                                          \
                           stmt;                                                                      \
                       } catch (const std::exception& e) {                                            \
                           return {false, std::string("Expected no throw; got: ") + e.what()};        \
                       } catch (...) {                                                                \
                           return {false, "Expected no throw; got unknown exception"};                \
                       }                                                                              \
                       return {};                                                                     \
                   })(),                                                                              \
                   SF_NONFATAL_)
#define ADD_FAILURE() ::testing::internal::AssertHelper(__FILE__, __LINE__, "Failure") = ::testing::Message()
#define FAIL() return ADD_FAILURE()
#define SUCCEED() (void)0

#define SF_CONCAT_(a, b) a##b
#define TEST(suite, name)                                                                                    \
    static void SF_CONCAT_(sf_test_##suite##_, name)();                                                      \
    static ::testing::internal::Registrar SF_CONCAT_(sf_reg_##suite##_, name)(#suite, #name,                 \
                                                                              &SF_CONCAT_(sf_test_##suite##_, name)); \
    static void SF_CONCAT_(sf_test_##suite##_, name)()

#define TEST_F(fixture, name)                                                                     \
    class fixture##_##name##_Test : public fixture {                                              \
    public:                                                                                       \
        void TestBody() override;                                                                 \
    };                                                                                            \
    static ::testing::internal::Registrar sf_reg_##fixture##_##name(#fixture, #name, [] {         \
        fixture##_##name##_Test t;                                                                \
        t.SetUp();                                                                                \
        if (!::testing::internal::current_failed()) t.TestBody();                                 \
        t.TearDown();                                                                             \
    });                                                                                           \
    void fixture##_##name##_Test::TestBody()

inline int RUN_ALL_TESTS() {
    auto& reg = ::testing::internal::registry();
    int failed = 0;
    std::vector<std::string> failures;
    std::printf("[==========] Running %zu tests (minitest fallback harness)\n", reg.size());
    for (auto& t : reg) {
        std::string full = t.suite + "." + t.name;
        const char* filter = std::getenv("SF_TEST_FILTER");
        if (filter && full.find(filter) == std::string::npos) continue;
        std::printf("[ RUN      ] %s\n", full.c_str());
        std::fflush(stdout);
        ::testing::internal::current_failed() = false;
        try {
            t.fn();
        } catch (const std::exception& e) {
            std::cerr << "uncaught exception: " << e.what() << "\n";
            ::testing::internal::current_failed() = true;
        }
        if (::testing::internal::current_failed()) {
            ++failed;
            failures.push_back(full);
            std::printf("[  FAILED  ] %s\n", full.c_str());
        } else {
            std::printf("[       OK ] %s\n", full.c_str());
        }
    }
    std::printf("[==========] %zu tests ran. %d failed.\n", reg.size(), failed);
    for (const auto& f : failures) std::printf("[  FAILED  ] %s\n", f.c_str());
    return failed ? 1 : 0;
}
