/* tests/windows/include/run_self.h: Windows has no fork. A test whose case ends the process runs its own program again, as a
 * child that comes to the same case by itself. */
#ifndef LOGOS_SDK_TESTS_WINDOWS_RUN_SELF_H
#define LOGOS_SDK_TESTS_WINDOWS_RUN_SELF_H

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <stdio.h>

/* What `abort()` ends a process with: the UCRT raises the fail-fast exception. */
#define RUN_SELF_ABORTED 0xC0000409ul
/* The child did not begin. */
#define RUN_SELF_FAILED 0xFFFFFFFFul

/* Runs this program with `args` (UTF-8, as a command line has them) and waits for its end. With `err`, what it
 * writes to standard error goes there, cut to its size and ended by a NUL, and its standard output nowhere;
 * without, both go where this program's go. Answers the child's exit code. */
static inline unsigned long run_self(const char* args, char* err, size_t err_size) {
    static wchar_t self[4096], line[32768];
    SECURITY_ATTRIBUTES inherit = {sizeof inherit, NULL, TRUE};
    STARTUPINFOW start;
    PROCESS_INFORMATION child;
    HANDLE from = NULL, to = NULL;
    unsigned long code = RUN_SELF_FAILED;
    int n;
    BOOL ok;

    ZeroMemory(&start, sizeof start);
    start.cb = sizeof start;
    if (GetModuleFileNameW(NULL, self, 4096) == 0) return RUN_SELF_FAILED;
    n = swprintf(line, 16384, L"\"%ls\" ", self);
    if (n < 0 || MultiByteToWideChar(CP_UTF8, 0, args, -1, line + n, 32768 - n) == 0) return RUN_SELF_FAILED;
    if (err != NULL) {
        if (!CreatePipe(&from, &to, &inherit, 0)) return RUN_SELF_FAILED;
        SetHandleInformation(from, HANDLE_FLAG_INHERIT, 0);
        start.dwFlags = STARTF_USESTDHANDLES;
        start.hStdError = to;
    }
    fflush(stdout);
    fflush(stderr);
    ok = CreateProcessW(self, line, NULL, NULL, TRUE, 0, NULL, NULL, &start, &child);
    if (to != NULL) CloseHandle(to);
    if (err != NULL) {
        size_t have = 0;
        DWORD got = 0;
        char rest[256];
        while (ok) {
            const size_t room = err_size - 1 - have;
            if (!ReadFile(from, room > 0 ? err + have : rest, (DWORD)(room > 0 ? room : sizeof rest), &got, NULL) || got == 0) break;
            if (room > 0) have += got;
        }
        err[have] = '\0';
        CloseHandle(from);
    }
    if (ok) {
        WaitForSingleObject(child.hProcess, INFINITE);
        GetExitCodeProcess(child.hProcess, &code);
        CloseHandle(child.hThread);
        CloseHandle(child.hProcess);
    }
    return code;
}

#endif
