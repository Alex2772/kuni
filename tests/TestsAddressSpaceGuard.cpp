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

// Alex2772 (11 Dec 2026): a sanitizer build needs terabytes of address space (ASan/TSan/MSan shadow memory),
// so under it the cap would fail every allocation and kill the suite at start — skip the cap entirely.
#ifdef __has_feature
#define KUNI_TESTS_HAS_FEATURE(f) __has_feature(f)
#else
#define KUNI_TESTS_HAS_FEATURE(f) 0   // compilers without __has_feature (GCC) compile this to "no"
#endif

namespace {

constexpr bool kSanitizerBuild = KUNI_TESTS_HAS_FEATURE(address_sanitizer) ||
                                 KUNI_TESTS_HAS_FEATURE(thread_sanitizer) ||
                                 KUNI_TESTS_HAS_FEATURE(memory_sanitizer)
#ifdef __SANITIZE_ADDRESS__   // GCC spells the ASan feature this way
                                 || true
#endif
#ifdef __SANITIZE_THREAD__   // and the TSan one this way
                                 || true
#endif
    ;

// Alex2772 (11 Dec 2026): several times the measured peak of a normal full run (5.6 GB of address space): a
// legit suite fits, a runaway allocation dies with bad_alloc the moment it crosses the line.
constexpr rlim_t TESTS_ADDRESS_SPACE_CAP = 16ull * 1024 * 1024 * 1024;

const bool kAddressSpaceCapped = kSanitizerBuild ? false
                                                 : [] {
                                                     rlimit limit {};
                                                     if (getrlimit(RLIMIT_AS, &limit) != 0) {
                                                         return false;
                                                     }
                                                     limit.rlim_cur = TESTS_ADDRESS_SPACE_CAP;
                                                     if (limit.rlim_max != RLIM_INFINITY &&
                                                         limit.rlim_max < limit.rlim_cur) {
                                                         limit.rlim_cur = limit.rlim_max;   // a hard limit below the cap wins
                                                     }
                                                     return setrlimit(RLIMIT_AS, &limit) == 0;
                                                 }();

}

TEST(TestsMemoryGuard, AddressSpaceCapIsInForce) {
    if (kSanitizerBuild) {
        GTEST_SKIP() << "a sanitizer build maps terabytes of address space; the cap is off";
    }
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
