/* tests/probe/host.c: loads two copies of C1's probe library, built from the same source under two
 * names, as a host loads two C++ modules into one process, and checks C1's building blocks across
 * the C ABI:
 * - statuses and diagnostics: a valid failure passes, an invalid one is MODULE_ERROR without
 *   diagnostics, the message is cut at 512 bytes, detail is the encoded invalid_params_detail;
 * - diagnostics live until the next entry on the same thread, are per thread, and per library: the
 *   second copy's entries never clear the first copy's storage (each module has its own SDK, G617);
 * - dispatch responses and typed responses' owners are released on threads other than the caller's,
 *   and an arena that failed leaves no block behind;
 * - with exceptions on, a throw answers MODULE_ERROR with fixed text, fails the instance, leaves one
 *   report due, and every later call answers MODULE_ERROR (G611, G612);
 * - 8 threads x 1000 calls on one instance;
 * - with exceptions on, one that meets std::terminate in guarded code ends the process with fixed text,
 *   never its own (IF l.375), with both copies loaded and after the second is closed; on a thread of the
 *   module's own the handler before the SDK's runs;
 * - a third copy stays mapped when it is closed, though only threads that have ended used it: its handler
 *   may still be the process's. One of them, the host's, called it before the close and ended after; another is
 *   the library's own and ran on after the close.
 * The first copy is loaded RTLD_GLOBAL, the worst case for symbol binding; the others RTLD_LOCAL.
 *
 * Usage: host LIB_A LIB_B LIB_C */
#include "probe.h"

#include <dlfcn.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#include <run_self.h>
#else
#include <sched.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

typedef c1probe_t* (*create_fn)(void);
typedef void (*destroy_fn)(c1probe_t*);
typedef logos_result_t (*call_fn)(c1probe_t*, const char*, const uint8_t*, size_t, uint8_t**, size_t*);
typedef void (*free_fn)(c1probe_t*, void*);
typedef logos_result_t (*typed_fn)(c1probe_t*, const char*, size_t, c1probe_outputs_t*, logos_response_owner_t*);
typedef long (*blocks_fn)(void);
typedef int (*report_fn)(c1probe_t*);
typedef int (*exceptions_fn)(void);

typedef struct {
    const char* name;
    void* handle;
    create_fn create;
    destroy_fn destroy;
    call_fn call;
    free_fn free_response;
    typed_fn typed;
    blocks_fn live_blocks;
    report_fn report_due;
    exceptions_fn exceptions;
} lib_t;

static int failures = 0;
static int checks = 0;

#define CHECK(cond)                                                          \
    do {                                                                     \
        ++checks;                                                            \
        if (!(cond)) {                                                       \
            ++failures;                                                      \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);           \
            fflush(stdout);                                                  \
        }                                                                    \
    } while (0)

static void* sym(void* h, const char* name) {
    void* p = dlsym(h, name);
    if (p == NULL) {
        printf("FAIL dlsym %s: %s\n", name, dlerror());
        exit(1);
    }
    return p;
}

/* dlsym gives an object pointer; ISO C has no conversion to a function pointer, so the bits are
 * copied (POSIX guarantees they are the same). */
_Static_assert(sizeof(void*) == sizeof(create_fn), "function and object pointers differ in size");
#define LOAD(field, name)                       \
    do {                                        \
        void* p_ = sym(l.handle, name);         \
        memcpy(&l.field, &p_, sizeof p_);       \
    } while (0)

static lib_t load(const char* name, const char* path, int mode) {
    lib_t l;
    memset(&l, 0, sizeof l);
    l.name = name;
    l.handle = dlopen(path, mode);
    if (l.handle == NULL) {
        printf("FAIL dlopen %s: %s\n", path, dlerror());
        exit(1);
    }
    LOAD(create, "c1probe_create");
    LOAD(destroy, "c1probe_destroy");
    LOAD(call, "c1probe_call");
    LOAD(free_response, "c1probe_free");
    LOAD(typed, "c1probe_typed");
    LOAD(live_blocks, "c1probe_live_blocks");
    LOAD(report_due, "c1probe_report_due");
    LOAD(exceptions, "c1probe_exceptions");
    return l;
}

static const uint8_t kEcho[] = {0xa2, 0x61, 0x61, 0x01, 0x61, 0x62, 0x82, 0xf4, 0xf5};
static const uint8_t kOutOfOrder[] = {0xa2, 0x61, 0x62, 0x01, 0x61, 0x61, 0x01};
/* {"reason": "non-deterministic-cbor"} */
static const uint8_t kNonDetDetail[] = {0xa1, 0x66, 'r', 'e', 'a', 's', 'o', 'n', 0x76, 'n', 'o', 'n', '-', 'd', 'e', 't',
                                        'e',  'r',  'm', 'i', 'n', 'i', 's', 't', 'i',  'c', '-', 'c', 'b', 'o', 'r'};

static logos_result_t call(const lib_t* l, c1probe_t* p, const char* op, const uint8_t* params, size_t len,
                           uint8_t** out, size_t* out_len) {
    *out = NULL;
    *out_len = 0;
    return l->call(p, op, params, len, out, out_len);
}

typedef struct {
    const lib_t* lib;
    c1probe_t* inst;
    uint8_t* response;
    logos_response_owner_t owner;
    int ok;
} job_t;

static void* free_on_thread(void* arg) {
    job_t* j = (job_t*)arg;
    j->lib->free_response(j->inst, j->response);
    return NULL;
}

static void* clear_on_thread(void* arg) {
    job_t* j = (job_t*)arg;
    logos_response_owner_clear(&j->owner);
    return NULL;
}

/* Another thread's entries do not touch this thread's diagnostics. */
static void* other_thread_calls(void* arg) {
    job_t* j = (job_t*)arg;
    uint8_t* out;
    size_t out_len;
    logos_result_t r = call(j->lib, j->inst, "nul", NULL, 0, &out, &out_len);
    logos_result_t e = call(j->lib, j->inst, "echo", kEcho, sizeof kEcho, &out, &out_len);
    j->ok = r.code == LOGOS_ERR_MODULE && r.message == NULL && e.code == LOGOS_OK;
    if (e.code == LOGOS_OK) j->lib->free_response(j->inst, out);
    return NULL;
}

static void run_thread(void* (*fn)(void*), job_t* j) {
    pthread_t t;
    if (pthread_create(&t, NULL, fn, j) != 0) {
        printf("FAIL pthread_create\n");
        exit(1);
    }
    pthread_join(t, NULL);
}

static void statuses(const lib_t* l) {
    c1probe_t* p = l->create();
    uint8_t* out;
    size_t out_len;
    CHECK(p != NULL);

    logos_result_t r = call(l, p, "echo", kEcho, sizeof kEcho, &out, &out_len);
    CHECK(r.code == LOGOS_OK && r.message == NULL && r.detail == NULL);
    CHECK(out != NULL && out_len == sizeof kEcho && memcmp(out, kEcho, sizeof kEcho) == 0);
    job_t j = {l, p, out, {0, 0}, 0};
    run_thread(free_on_thread, &j); /* freed on another thread (INTERFACE §2.8) */

    r = call(l, p, "echo", kOutOfOrder, sizeof kOutOfOrder, &out, &out_len);
    CHECK(r.code == LOGOS_ERR_INVALID_PARAMS);
    CHECK(r.message != NULL && strcmp(r.message, "params: non-deterministic-cbor") == 0);
    CHECK(r.detail != NULL && r.detail_len == sizeof kNonDetDetail &&
          memcmp(r.detail, kNonDetDetail, sizeof kNonDetDetail) == 0);
    CHECK(out == NULL && out_len == 0);

    r = call(l, p, "long", NULL, 0, &out, &out_len);
    CHECK(r.code == LOGOS_ERR_MODULE && r.message != NULL && strlen(r.message) == 512);
    r = call(l, p, "nul", NULL, 0, &out, &out_len);
    CHECK(r.code == LOGOS_ERR_MODULE && r.message == NULL && r.detail == NULL && r.detail_len == 0);
    r = call(l, p, "nothing", NULL, 0, &out, &out_len);
    CHECK(r.code == LOGOS_ERR_METHOD_NOT_FOUND && r.message != NULL && strcmp(r.message, "no such op") == 0);

    /* Diagnostics live until the next entry on this thread, which wipes them. */
    r = call(l, p, "long", NULL, 0, &out, &out_len);
    const char* kept = r.message;
    CHECK(kept != NULL && kept[0] == 'L');
    logos_result_t e = call(l, p, "echo", kEcho, sizeof kEcho, &out, &out_len);
    CHECK(e.code == LOGOS_OK);
    CHECK(kept != NULL && kept[0] == '\0');
    l->free_response(p, out);

    /* Per thread. */
    r = call(l, p, "long", NULL, 0, &out, &out_len);
    job_t t = {l, p, NULL, {0, 0}, 0};
    run_thread(other_thread_calls, &t);
    CHECK(t.ok);
    CHECK(r.message != NULL && strlen(r.message) == 512);

    l->destroy(p);
}

static void typed(const lib_t* l) {
    c1probe_t* p = l->create();
    const long before = l->live_blocks();
    c1probe_outputs_t o;
    logos_response_owner_t owner = {0, 0};
    memset(&o, 0, sizeof o);
    logos_result_t r = l->typed(p, "arena", 3, &o, &owner);
    CHECK(r.code == LOGOS_OK);
    CHECK(o.text != NULL && strcmp(o.text, "arena") == 0);
    CHECK(o.blob_len == 5 && memcmp(o.blob, "arena", 5) == 0);
    CHECK(o.list_count == 3 && o.list[0] == 3 && o.list[2] == 5);
    CHECK(owner.release != NULL);
    CHECK(l->live_blocks() - before == 3);
    job_t j = {l, p, NULL, owner, 0};
    run_thread(clear_on_thread, &j); /* cleared on another thread (INTERFACE §2.7.1) */
    CHECK(j.owner.release == NULL && j.owner.state == NULL);
    CHECK(l->live_blocks() == before);

    /* Nothing allocated for an empty list: the static storage, not null. */
    memset(&o, 0, sizeof o);
    r = l->typed(p, "", 0, &o, &owner);
    CHECK(r.code == LOGOS_OK && o.list != NULL && o.list_count == 0 && o.blob != NULL && o.blob_len == 0);
    logos_response_owner_clear(&owner);
    CHECK(l->live_blocks() == before);

    /* A failed arena leaves nothing behind and the outputs untouched. */
    memset(&o, 0, sizeof o);
    r = l->typed(p, "fail", 2, &o, &owner);
    CHECK(r.code == LOGOS_ERR_MODULE);
    CHECK(o.text == NULL && owner.release == NULL);
    CHECK(l->live_blocks() == before);
    l->destroy(p);
}

static void separate(const lib_t* a, const lib_t* b) {
    c1probe_t* pa = a->create();
    c1probe_t* pb = b->create();
    uint8_t* out;
    size_t out_len;
    /* B's entries clear B's storage only. */
    logos_result_t ra = call(a, pa, "long", NULL, 0, &out, &out_len);
    logos_result_t rb = call(b, pb, "nul", NULL, 0, &out, &out_len);
    CHECK(rb.code == LOGOS_ERR_MODULE && rb.message == NULL);
    rb = call(b, pb, "echo", kEcho, sizeof kEcho, &out, &out_len);
    CHECK(rb.code == LOGOS_OK);
    b->free_response(pb, out);
    CHECK(ra.message != NULL && strlen(ra.message) == 512);
    /* And each copy counts its own arenas. */
    const long a0 = a->live_blocks(), b0 = b->live_blocks();
    c1probe_outputs_t o;
    logos_response_owner_t owner = {0, 0};
    logos_result_t r = a->typed(pa, "x", 1, &o, &owner);
    CHECK(r.code == LOGOS_OK);
    CHECK(a->live_blocks() == a0 + 3 && b->live_blocks() == b0);
    logos_response_owner_clear(&owner);
    CHECK(a->live_blocks() == a0);
    a->destroy(pa);
    b->destroy(pb);
}

static void policy(const lib_t* l) {
    if (!l->exceptions()) {
        printf("     %s: built with -fno-exceptions, no throw to catch\n", l->name);
        return;
    }
    c1probe_t* p = l->create();
    uint8_t* out;
    size_t out_len;
    logos_result_t r = call(l, p, "throw", NULL, 0, &out, &out_len);
    CHECK(r.code == LOGOS_ERR_MODULE);
    CHECK(r.message != NULL && strcmp(r.message, "panic in `throw`") == 0);
    CHECK(r.detail == NULL);
    CHECK(l->report_due(p) == 1);
    CHECK(l->report_due(p) == 0);
    r = call(l, p, "echo", kEcho, sizeof kEcho, &out, &out_len);
    CHECK(r.code == LOGOS_ERR_MODULE);
    CHECK(r.message != NULL && strcmp(r.message, "the module instance has failed") == 0);
    CHECK(out == NULL);
    l->destroy(p);
    /* Another instance is not failed. */
    c1probe_t* q = l->create();
    r = call(l, q, "echo", kEcho, sizeof kEcho, &out, &out_len);
    CHECK(r.code == LOGOS_OK);
    l->free_response(q, out);
    l->destroy(q);
}

typedef struct {
    const lib_t* lib;
    c1probe_t* inst;
    int bad;
} stress_t;

static void* stress_thread(void* arg) {
    stress_t* s = (stress_t*)arg;
    for (int i = 0; i < 1000; ++i) {
        uint8_t* out;
        size_t out_len;
        if (i % 2 == 0) {
            logos_result_t r = call(s->lib, s->inst, "echo", kEcho, sizeof kEcho, &out, &out_len);
            if (r.code != LOGOS_OK || out_len != sizeof kEcho || memcmp(out, kEcho, sizeof kEcho) != 0) ++s->bad;
            if (r.code == LOGOS_OK) s->lib->free_response(s->inst, out);
        } else {
            logos_result_t r = call(s->lib, s->inst, "long", NULL, 0, &out, &out_len);
            if (r.code != LOGOS_ERR_MODULE || r.message == NULL || strlen(r.message) != 512) ++s->bad;
        }
    }
    return NULL;
}

static void stress(const lib_t* l) {
    c1probe_t* p = l->create();
    pthread_t ts[8];
    stress_t ss[8];
    for (int i = 0; i < 8; ++i) {
        ss[i].lib = l;
        ss[i].inst = p;
        ss[i].bad = 0;
        CHECK(pthread_create(&ts[i], NULL, stress_thread, &ss[i]) == 0);
    }
    int bad = 0;
    for (int i = 0; i < 8; ++i) {
        pthread_join(ts[i], NULL);
        bad += ss[i].bad;
    }
    CHECK(bad == 0);
    l->destroy(p);
}

static char** paths; /* the three copies' */

/* How far the process is: both copies loaded, the second closed, the third used and closed. */
enum { BOTH_LOADED, SECOND_CLOSED, THIRD_CLOSED };
static int stage = BOTH_LOADED;

static void call_planted(const lib_t* l, const char* op) {
    static const char token[] = "PLANTED-TOKEN";
    uint8_t* out;
    size_t out_len;
    call(l, l->create(), op, (const uint8_t*)token, sizeof token - 1, &out, &out_len);
}

/* What a child that calls `op` with a planted text writes to standard error; it must end by an abort. */
#if defined(_WIN32)
/* No fork: the child is this program again, and comes to the parent's stage first (`child`). */
static void ends(const lib_t* l, const char* op, char* err, size_t err_size) {
    char args[4096];
    snprintf(args, sizeof args, "--child %s %s %d \"%s\" \"%s\" \"%s\"", l->name, op, stage, paths[0], paths[1], paths[2]);
    CHECK(run_self(args, err, err_size) == RUN_SELF_ABORTED);
}
#else
static void ends(const lib_t* l, const char* op, char* err, size_t err_size) {
    int fds[2];
    int status = 0;
    size_t n = 0;
    ssize_t got;
    CHECK(pipe(fds) == 0);
    fflush(stdout);
    const pid_t pid = fork();
    CHECK(pid >= 0);
    if (pid == 0) {
        close(fds[0]);
        dup2(fds[1], 2);
        call_planted(l, op);
        _exit(0);
    }
    close(fds[1]);
    while (n + 1 < err_size && (got = read(fds[0], err + n, err_size - 1 - n)) > 0) n += (size_t)got;
    err[n] = '\0';
    close(fds[0]);
    waitpid(pid, &status, 0);
    CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT);
}
#endif

static void terminates(const lib_t* l) {
    char err[4096];
    if (!l->exceptions()) return;
    ends(l, "terminate", err, sizeof err);
    CHECK(strstr(err, "logos-sdk-cpp: fatal: ") != NULL);
    CHECK(strstr(err, "PLANTED-TOKEN") == NULL);
    ends(l, "terminate_own_thread", err, sizeof err);
    CHECK(strstr(err, "PLANTED-TOKEN") != NULL);
}

static void yield(void) {
#if defined(_WIN32)
    Sleep(1);
#else
    sched_yield();
#endif
}

static void wait_for(const int* flag) {
    while (__atomic_load_n(flag, __ATOMIC_ACQUIRE) == 0) yield();
}

typedef struct {
    const lib_t* lib;
    int called;     /* this thread has the library's thread storage */
    int closed;     /* the host has closed the library */
    int lingered;   /* the library's own thread is at its end */
} outlive_t;

static void* call_then_outlive(void* arg) {
    outlive_t* o = arg;
    int* lingered = &o->lingered;
    uint8_t* out;
    size_t out_len;
    c1probe_t* p = o->lib->create();
    CHECK(call(o->lib, p, "long", NULL, 0, &out, &out_len).code == LOGOS_ERR_MODULE);
    CHECK(call(o->lib, p, "linger", (const uint8_t*)&lingered, sizeof lingered, &out, &out_len).code == LOGOS_OK);
    o->lib->destroy(p);
    __atomic_store_n(&o->called, 1, __ATOMIC_RELEASE);
    wait_for(&o->closed);
    return NULL;
}

/* The third copy is closed while a thread of the host still holds its storage and a thread of its own runs. Both
 * end before the copy is looked for: a thread's destructors keep a library mapped as well, on Linux. */
static void use_and_close(const char* path) {
    pthread_t t;
    lib_t c = load("C", path, RTLD_NOW | RTLD_LOCAL);
    outlive_t o = {&c, 0, 0, 0};
    CHECK(pthread_create(&t, NULL, call_then_outlive, &o) == 0);
    wait_for(&o.called);
    CHECK(dlclose(c.handle) == 0);
    __atomic_store_n(&o.closed, 1, __ATOMIC_RELEASE);
    pthread_join(t, NULL);
    wait_for(&o.lingered);
    stage = THIRD_CLOSED;
}

static void stays_mapped(const lib_t* other, const char* path) {
    use_and_close(path);
    CHECK(dlopen(path, RTLD_NOW | RTLD_NOLOAD) != NULL);
    terminates(other);
}

#if defined(_WIN32)
/* --child LIB OP STAGE LIB_A LIB_B LIB_C */
static int child(char** argv) {
    lib_t a = load("A", argv[5], RTLD_NOW | RTLD_GLOBAL);
    lib_t b = load("B", argv[6], RTLD_NOW | RTLD_LOCAL);
    const int wanted = atoi(argv[4]);
    /* As in the parent, both copies have an instance before one is closed. */
    a.destroy(a.create());
    b.destroy(b.create());
    if (wanted >= SECOND_CLOSED) dlclose(b.handle);
    if (wanted >= THIRD_CLOSED) use_and_close(argv[7]);
    call_planted(strcmp(argv[2], "A") == 0 ? &a : &b, argv[3]);
    return 0;
}
#endif

int main(int argc, char** argv) {
#if defined(_WIN32)
    if (argc == 8 && strcmp(argv[1], "--child") == 0) return child(argv);
#endif
    if (argc != 4) {
        fprintf(stderr, "usage: host LIB_A LIB_B LIB_C\n");
        return 2;
    }
    paths = argv + 1;
    lib_t a = load("A", argv[1], RTLD_NOW | RTLD_GLOBAL);
    lib_t b = load("B", argv[2], RTLD_NOW | RTLD_LOCAL);
    const lib_t* libs[2] = {&a, &b};
    for (int i = 0; i < 2; ++i) {
        statuses(libs[i]);
        typed(libs[i]);
        policy(libs[i]);
        stress(libs[i]);
    }
    separate(&a, &b);
    separate(&b, &a);
    terminates(&a);
    terminates(&b);
    CHECK(dlclose(b.handle) == 0);
    stage = SECOND_CLOSED;
    terminates(&a);
    stays_mapped(&a, argv[3]);
    printf("%s host: %d checks, %d failed\n", failures == 0 ? "PASSED" : "FAILED", checks, failures);
    return failures == 0 ? 0 : 1;
}
