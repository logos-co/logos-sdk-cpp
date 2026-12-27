/* tests/windows/include/dlfcn.h: the loader calls of the tests, on Windows. Only the Windows build of the tests
 * has this directory on its include path. RTLD_LOCAL and RTLD_GLOBAL mean nothing here: Windows binds an import to
 * the library that it names. */
#ifndef LOGOS_SDK_TESTS_WINDOWS_DLFCN_H
#define LOGOS_SDK_TESTS_WINDOWS_DLFCN_H

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <stdio.h>
#include <string.h>

#define RTLD_LAZY 0x1
#define RTLD_NOW 0x2
#define RTLD_LOCAL 0x0
#define RTLD_GLOBAL 0x100
#define RTLD_NOLOAD 0x4

static inline void* dlopen(const char* path, int mode) {
    wchar_t wide[4096];
    HMODULE h;
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, wide, 4096) == 0) return NULL;
    h = (mode & RTLD_NOLOAD) != 0 ? GetModuleHandleW(wide) : LoadLibraryW(wide);
    return (void*)h;
}

static inline void* dlsym(void* handle, const char* name) {
    void* p = NULL;
    const FARPROC f = GetProcAddress((HMODULE)handle, name);
    memcpy(&p, &f, sizeof p);
    return p;
}

static inline int dlclose(void* handle) { return FreeLibrary((HMODULE)handle) ? 0 : 1; }

/* Unlike POSIX's, it says something also when nothing failed. */
static inline const char* dlerror(void) {
    static char text[48];
    snprintf(text, sizeof text, "Windows error %lu", GetLastError());
    return text;
}

#endif
