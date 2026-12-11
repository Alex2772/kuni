//
// The Tests binary caps its own address space before any test runs: a runaway test must die with bad_alloc in
// seconds, not eat the machine (on 11 Dec 2026 one OOM'd the host at 35 GB resident inside the agent's cgroup).
// Measured peak of a normal full run: 5.6 GB of address space, 0.7 GB resident; the cap is several times the
// peak. Static initialisation runs before main, so AUI's generated test main (aui_enable_tests, which offers no
// hook of its own — checked in the pinned checkout) stays as it is.
//

#include <gtest/gtest.h>

#ifdef __linux

#include <sys/resource.h>

namespace {

// Alex2772 (11 Dec 2026): several times the measured peak of a normal full run (5.6 GB of address space): a
// legit suite fits, a runaway allocation dies with bad_alloc the moment it crosses the line.
constexpr rlim_t TESTS_ADDRESS_SPACE_CAP = 16ull * 1024 * 1024 * 1024;

const bool kAddressSpaceCapped = [] {
    rlimit limit {};
    if (getrlimit(RLIMIT_AS, &limit) != 0) {
        return false;
    }
    limit.rlim_cur = TESTS_ADDRESS_SPACE_CAP;
    if (limit.rlim_max != RLIM_INFINITY && limit.rlim_max < limit.rlim_cur) {
        limit.rlim_cur = limit.rlim_max;   // a hard limit below the cap wins
    }
    return setrlimit(RLIMIT_AS, &limit) == 0;
}();

}

TEST(TestsMemoryGuard, AddressSpaceCapIsInForce) {
    ASSERT_TRUE(kAddressSpaceCapped);
    rlimit limit {};
    ASSERT_EQ(getrlimit(RLIMIT_AS, &limit), 0);
    EXPECT_EQ(limit.rlim_cur, TESTS_ADDRESS_SPACE_CAP);
}

#else

// the guard is Linux-only; nothing to cap or to assert on other platforms
int testsAddressSpaceGuardPlaceholder();

int testsAddressSpaceGuardPlaceholder() { return 0; }

#endif
