/* tests/windows/include/threads_of.h: the threads of this process that began in a library whose path has `part` in it. Windows'
 * loader has helper threads that come and go, so the number of all threads says nothing. */
#ifndef LOGOS_SDK_TESTS_WINDOWS_THREADS_OF_H
#define LOGOS_SDK_TESTS_WINDOWS_THREADS_OF_H

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <string.h>
#include <tlhelp32.h>

/* -1 when Windows does not say. */
static inline int threads_of(const char* part) {
    typedef LONG(WINAPI * query_t)(HANDLE, int, void*, ULONG, ULONG*);
    const FARPROC f = GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtQueryInformationThread");
    const HANDLE all = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    query_t query = NULL;
    THREADENTRY32 t;
    int n = 0;
    memcpy(&query, &f, sizeof query);
    if (query == NULL || all == INVALID_HANDLE_VALUE) return -1;
    memset(&t, 0, sizeof t);
    t.dwSize = sizeof t;
    for (BOOL more = Thread32First(all, &t); more; more = Thread32Next(all, &t)) {
        HANDLE h;
        void* began = NULL;
        HMODULE in = NULL;
        char path[1024];
        if (t.th32OwnerProcessID != GetCurrentProcessId()) continue;
        h = OpenThread(THREAD_QUERY_INFORMATION, FALSE, t.th32ThreadID);
        if (h == NULL) continue; /* it ended */
        /* 9: ThreadQuerySetWin32StartAddress */
        if (query(h, 9, &began, sizeof began, NULL) == 0 &&
            GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               (const char*)began, &in) &&
            GetModuleFileNameA(in, path, sizeof path) > 0 && strstr(path, part) != NULL) {
            ++n;
        }
        CloseHandle(h);
    }
    CloseHandle(all);
    return n;
}

#endif
