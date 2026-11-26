// tests/c2/link_b.cpp: the second translation unit of link_a.cpp's program.
#include "goldens.hpp"

#include <cstddef>

std::size_t c2_documents_b() {
    std::size_t n = 0;
#define C2_COUNT(stem, file) n += ::logos::sdk::gen::desc_##stem::documents.size();
    LOGOS_C2_DESCRIPTIONS(C2_COUNT)
#undef C2_COUNT
    return n;
}

const void* c2_common_b() { return &::logos::sdk::gen::doc_logos::document; }
