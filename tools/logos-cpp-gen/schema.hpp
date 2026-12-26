// The `logos.schema_response` of a description's primary contract (Step 12 of the Basecamp port review).
//
// [SPEC INTERFACE §5.1] A route that selects a contract carries the schema response the Runtime's
// `materialize_route` checks: the primary concrete contract's document, its interfaces and the supporting
// schemas validated for the set. The bytes are logos-sdk-common's `schemaResponse` (iface/surface.nim)
// for the description's primary root, encoded as its encoder does (deterministic: map keys in the bytewise
// order of their encodings). The identifiers and roots come from the description, never from a constant
// here (CLAUDE.md: pinned ids and roots are data). `nix/c2.nix`'s `schemaResponses` compares every
// description's bytes with common's own.
#ifndef LOGOS_CPP_GEN_SCHEMA_HPP
#define LOGOS_CPP_GEN_SCHEMA_HPP

#include "model.hpp"

#include <logos/sdk/cbor.hpp>

#include <algorithm>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace lcg {

// [SPEC INTERFACE §5.1] A schema response larger than this cannot be exposed through a route.
inline constexpr std::size_t kMaxSchemaResponseBytes = 8u * 1024u * 1024u;

namespace schema_detail {

// A CBOR map whose entries are written in the bytewise order of their encoded keys.
class SortedMap {
public:
    void add(std::string_view key, Bytes value) {
        Bytes k;
        logos::sdk::cbor::Writer(k).text(key);
        entries_.emplace_back(std::move(k), std::move(value));
    }
    Bytes encode() {
        std::sort(entries_.begin(), entries_.end(),
                  [](const auto& a, const auto& b) { return a.first < b.first; });
        Bytes out;
        logos::sdk::cbor::Writer(out).map(entries_.size());
        for (const auto& [k, v] : entries_) {
            out.insert(out.end(), k.begin(), k.end());
            out.insert(out.end(), v.begin(), v.end());
        }
        return out;
    }

private:
    std::vector<std::pair<Bytes, Bytes>> entries_;
};

inline Bytes text(std::string_view s) {
    Bytes out;
    logos::sdk::cbor::Writer(out).text(s);
    return out;
}

inline Bytes byte_string(const Bytes& b) {
    Bytes out;
    logos::sdk::cbor::Writer(out).bytes(b);
    return out;
}

// [SPEC INTERFACE §5.1] `logos.schema_commitment` (common's `schemaCommitment`).
inline Bytes commitment(const Context& ctx, const Bytes& root) {
    if (root.size() != 32) throw std::runtime_error("a schema root is not 32 bytes");
    SortedMap m;
    m.add("commitment_model", text(ctx.commitment_model));
    m.add("hash_profile", text(ctx.hash_profile));
    m.add("hash_suite", text(ctx.hash_suite));
    m.add("schema_root", byte_string(root));
    return m.encode();
}

// An interface or supporting entry (common's `supportingEntry`).
inline Bytes entry(const Context& ctx, const Document& d) {
    SortedMap m;
    m.add("commitment", commitment(ctx, d.root));
    m.add("document", text(d.source));
    m.add("namespace", text(d.name_space));
    return m.encode();
}

inline Bytes entries(const Context& ctx, const std::vector<const Document*>& docs) {
    Bytes out;
    logos::sdk::cbor::Writer(out).array(docs.size());
    for (const Document* d : docs) {
        const Bytes e = entry(ctx, *d);
        out.insert(out.end(), e.begin(), e.end());
    }
    return out;
}

}  // namespace schema_detail

// [DECISIONS G1416] The contract that a route to the description selects and its client is for: the primary
// document, when that is a module's or an interface's. A supporting schema and the common schema are no
// contracts, and a module binding may have interfaces only (INTERFACE l.572); then there is none.
inline const Document* routable_primary(const Description& d) {
    for (const Document& x : d.documents)
        if (x.place == "primary") return x.role == "module" || x.role == "interface" ? &x : nullptr;
    return nullptr;
}
inline bool has_routable_primary(const Description& d) { return routable_primary(d) != nullptr; }

// Why there is none, and which descriptions have a client instead.
inline std::string no_contract(const Description& d) {
    for (const Document& x : d.documents)
        if (x.place == "primary")
            return x.role == "common" ? "the common schema is no contract, so it has no client"
                                      : x.name_space + " is a supporting schema and no contract, so it has no client";
    std::string interfaces;
    for (const Document& x : d.documents)
        if (x.place == "interface") interfaces += (interfaces.empty() ? "" : ", ") + x.name_space;
    const std::string why = "the module has no contract of its own, so it has no client";
    if (interfaces.empty()) return why;
    return why + ". Its interfaces have one each, rendered from the interface's own description: " + interfaces;
}

inline const Document& primary_document(const Description& d) {
    const Document* p = routable_primary(d);
    if (p == nullptr) throw std::runtime_error(no_contract(d));
    return *p;
}

// [SPEC INTERFACE §5.1] The schema response of a route that selects the primary contract: its document,
// every interface in (namespace, root) order, and every supporting schema in the description's order,
// which is the binding's (common's `schemaResponse(ContractSet, primary root)`; an earlier contract the
// binding keeps is not part of it).
inline Bytes schema_response(const Description& d) {
    const Document& primary = primary_document(d);
    std::vector<const Document*> interfaces, supporting;
    for (const Document& x : d.documents) {
        if (x.place == "interface") interfaces.push_back(&x);
        if (x.place == "supporting") supporting.push_back(&x);
    }
    std::stable_sort(interfaces.begin(), interfaces.end(), [](const Document* a, const Document* b) {
        if (a->name_space != b->name_space) return a->name_space < b->name_space;
        return a->root < b->root;
    });
    schema_detail::SortedMap m;
    m.add("interface_schemas", schema_detail::entries(d.context, interfaces));
    m.add("schema", schema_detail::text(primary.source));
    m.add("supporting_schemas", schema_detail::entries(d.context, supporting));
    Bytes out = m.encode();
    if (out.size() > kMaxSchemaResponseBytes) throw std::runtime_error("the schema response is larger than 8 MiB");
    return out;
}

}  // namespace lcg

#endif  // LOGOS_CPP_GEN_SCHEMA_HPP
