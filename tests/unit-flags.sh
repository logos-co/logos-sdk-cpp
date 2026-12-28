# tests/unit-flags.sh: the flags of every compile of the unit suites. `tests/run-leg.sh` reads them from here, and so
# do the two sanitizer steps of `.github/workflows/nightly.yml`.

# The SDK's own warnings, which the rest of a leg has too.
warnflags="-Wall -Wextra -Wpedantic -Werror -pthread"

# LOGOS_SDK_TEST_PAUSES: the places where a unit test stops a thread (`Pause` in `tests/lease_mock.hpp`). For every
# file of them, or the program would have two definitions of one inline function.
unitflags="$warnflags -DLOGOS_SDK_TEST_PAUSES"
