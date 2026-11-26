// The layout of every type in logos_types.h as the C++ compiler lays it out, through the SDK's
// abi.hpp (fields.inc); each record is also one the SDK treats as a C struct (kCStruct).
#include <logos/sdk/abi.hpp>

#include <cstddef>
#include <cstdio>

#define MEMBER_SIZE(T, m) sizeof(static_cast<T*>(nullptr)->m)

int main() {
    const char* record = "";
#define LAYOUT_SCALAR(T) std::printf("scalar %s size=%zu align=%zu\n", #T, sizeof(T), alignof(T));
#define LAYOUT_RECORD(T, tag)                                                               \
    static_assert(logos::sdk::kCStruct<T>, #T " is a C struct to the SDK");                  \
    record = #tag;                                                                          \
    std::printf("record %s size=%zu align=%zu\n", record, sizeof(T), alignof(T));
#define LAYOUT_FIELD(T, m) \
    std::printf("field %s %s offset=%zu size=%zu\n", record, #m, offsetof(T, m), MEMBER_SIZE(T, m));
#include "fields.inc"
    return 0;
}
