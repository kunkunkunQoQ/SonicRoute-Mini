#include "sr_test_kit.hpp"

#include <cstdint>
#include <cstdio>

extern "C" int sr_run_c11_abi_tests(void);

namespace sr::test {
void     ResetRtAllocViolations() noexcept;
uint64_t GetRtAllocViolations() noexcept;
} // namespace sr::test

int main(int argc, char** argv) {
    sr::test::ResetRtAllocViolations();

    const int cpp_rc = sr::test::RunAllTests(argc, argv);
    const int c11_rc = sr_run_c11_abi_tests();

    const uint64_t rt_violations = sr::test::GetRtAllocViolations();
    if (rt_violations != 0u) {
        std::fprintf(stderr, "[RT-ALLOC-TRAP] Unexpected leftover RT alloc violations: %llu\n",
                     static_cast<unsigned long long>(rt_violations));
        return 1;
    }

    return (cpp_rc == 0 && c11_rc == 0) ? 0 : 1;
}
