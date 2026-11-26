/* The layout of every type in logos_types.h as the C compiler lays it out (fields.inc). */
#include <logos_types.h>

#include <stddef.h>
#include <stdio.h>

#define MEMBER_SIZE(T, m) sizeof(((T*)0)->m)

int main(void) {
    const char* record = "";
#define LAYOUT_SCALAR(T) printf("scalar %s size=%zu align=%zu\n", #T, sizeof(T), (size_t)_Alignof(T));
#define LAYOUT_RECORD(T, tag)                                                                 \
    record = #tag;                                                                           \
    printf("record %s size=%zu align=%zu\n", record, sizeof(T), (size_t)_Alignof(T));
#define LAYOUT_FIELD(T, m) \
    printf("field %s %s offset=%zu size=%zu\n", record, #m, (size_t)offsetof(T, m), MEMBER_SIZE(T, m));
#include "fields.inc"
    return 0;
}
