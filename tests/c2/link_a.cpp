// tests/c2/link_a.cpp, link_b.cpp: every golden in two translation units of one program, so a
// definition that is not inline, or one that differs between them, fails to link or to run; and an
// inline table is one object in the program.
#include "goldens.hpp"

#include <cstddef>

std::size_t c2_documents_b();
const void* c2_common_b();

std::size_t c2_documents_a() {
    std::size_t n = 0;
#define C2_COUNT(stem, file) n += ::logos::sdk::gen::desc_##stem::documents.size();
    LOGOS_C2_DESCRIPTIONS(C2_COUNT)
#undef C2_COUNT
    return n;
}

int main() {
    const void* common = &::logos::sdk::gen::doc_logos::document;
    return c2_documents_a() > 0 && c2_documents_a() == c2_documents_b() && common == c2_common_b() ? 0 : 1;
}
