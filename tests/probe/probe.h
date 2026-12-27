/* tests/probe/probe.h: the C ABI of C1's probe library, a stand-in module library built as C6's
 * modules will be (hidden visibility, the export list, the C++ runtime linked statically on Linux, where
 * a second set shares the process's), loaded by host.c. Not a Logos module interface: only C1's building
 * blocks behind exported entries. */
#ifndef C1PROBE_H
#define C1PROBE_H

#include <logos_types.h>

#ifdef __cplusplus
#define C1PROBE_NOEXCEPT noexcept
extern "C" {
#else
#define C1PROBE_NOEXCEPT
#endif

typedef struct c1probe c1probe_t;

/* A typed response's outputs: a text, a byte string and a list, all in the call's arena. */
typedef struct {
    const char* text;
    const uint8_t* blob;
    size_t blob_len;
    const uint64_t* list;
    size_t list_count;
} c1probe_outputs_t;

c1probe_t* c1probe_create(void) C1PROBE_NOEXCEPT;
void c1probe_destroy(c1probe_t* p) C1PROBE_NOEXCEPT;
/* op: "echo" (decode the params and answer them re-encoded), "long" (a 600-byte message), "nul" (a
 * message holding a NUL), "linger" (a thread of the library's own that runs on for a while after the call and
 * then sets the host's int, whose address the params are, to 1); with exceptions on "throw", "terminate" and "terminate_own_thread" (an
 * exception with the params as its text meets a noexcept, here or on a thread the SDK knows nothing
 * of); anything else METHOD_NOT_FOUND. */
logos_result_t c1probe_call(c1probe_t* p, const char* op, const uint8_t* params, size_t params_len,
                            uint8_t** out_response, size_t* out_response_len) C1PROBE_NOEXCEPT;
void c1probe_free(c1probe_t* p, void* response) C1PROBE_NOEXCEPT;
/* The text, its bytes as the blob and the list {count, count + 1, ...}; "fail" fails the arena's
 * second allocation. */
logos_result_t c1probe_typed(c1probe_t* p, const char* text, size_t list_count, c1probe_outputs_t* out,
                             logos_response_owner_t* owner) C1PROBE_NOEXCEPT;
long c1probe_live_blocks(void) C1PROBE_NOEXCEPT;
int c1probe_report_due(c1probe_t* p) C1PROBE_NOEXCEPT;
int c1probe_exceptions(void) C1PROBE_NOEXCEPT;

#ifdef __cplusplus
}
#endif

#endif
