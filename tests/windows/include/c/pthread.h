/* tests/windows/include/c/pthread.h: a thread and its join, for the tests written in C. The C++ tests do not see it:
 * the compiler's own library may bring a <pthread.h>. */
#ifndef LOGOS_SDK_TESTS_WINDOWS_PTHREAD_H
#define LOGOS_SDK_TESTS_WINDOWS_PTHREAD_H

#include <process.h>
#include <stdint.h>
#include <stdlib.h>
#include <windows.h>

typedef HANDLE pthread_t;

typedef struct {
    void* (*fn)(void*);
    void* arg;
} logos_test_thread_t;

static inline unsigned __stdcall logos_test_thread(void* p) {
    const logos_test_thread_t t = *(logos_test_thread_t*)p;
    free(p);
    t.fn(t.arg);
    return 0;
}

static inline int pthread_create(pthread_t* out, const void* attributes, void* (*fn)(void*), void* arg) {
    logos_test_thread_t* t = malloc(sizeof *t);
    (void)attributes;
    if (t == NULL) return 1;
    t->fn = fn;
    t->arg = arg;
    *out = (HANDLE)_beginthreadex(NULL, 0, logos_test_thread, t, 0, NULL);
    if (*out != NULL) return 0;
    free(t);
    return 1;
}

static inline int pthread_join(pthread_t t, void** result) {
    if (result != NULL) *result = NULL;
    if (WaitForSingleObject(t, INFINITE) != WAIT_OBJECT_0) return 1;
    return CloseHandle(t) ? 0 : 1;
}

#endif
