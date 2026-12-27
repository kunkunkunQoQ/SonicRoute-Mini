#include "sr_test_kit.hpp"

#include <cstdint>
#include <cstdio>

extern "C" int sr_run_c11_abi_tests(void);

namespace sr::test {
void     ResetRtAllocViolations() noexcept;
uint64_t GetRtAllocViolations() noexcept;
} // namespace sr::test

SR_TEST(C11Abi, QueryAndDspExports) {
    SR_EXPECT_EQ(sr_run_c11_abi_tests(), 0);
}

int main(int argc, char** argv) {
    sr::test::ResetRtAllocViolations();

    // Check and reset RT alloc violations after EVERY test so later ResetRtAllocViolations()
    // calls can never mask violations recorded by earlier tests.
    auto check_rt_after_test = []() {
        const uint64_t rt_violations = sr::test::GetRtAllocViolations();
        if (rt_violations != 0u) {
            sr::test::RecordFailure(
                __FILE__,
                __LINE__,
                "GetRtAllocViolations() == 0",
                "leaked RT heap allocation(s) during test");
            sr::test::ResetRtAllocViolations();
        }
    };

    const int rc = sr::test::RunAllTests(argc, argv, check_rt_after_test);
    return rc;
}
