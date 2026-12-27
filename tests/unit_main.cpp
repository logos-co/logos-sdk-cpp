// The unit suites, linked into one program: every `TEST` in every `test_*.cpp`.
#include "check.hpp"

#if defined(_WIN32)
// The tests poll with sleeps of a millisecond or two. Windows rounds each up to its clock's tick, 15.6 ms, unless a
// process asks for a finer one. (winmm: MMRESULT timeBeginPeriod(UINT))
extern "C" __declspec(dllimport) unsigned int __stdcall timeBeginPeriod(unsigned int milliseconds);
int main() {
    (void)timeBeginPeriod(1);
    return ::check::run_all("unit");
}
#else
CHECK_MAIN("unit")
#endif
