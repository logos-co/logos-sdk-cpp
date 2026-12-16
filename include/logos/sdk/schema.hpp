// logos/sdk/schema.hpp: a schema document as the tables a generated header holds, and the validator
// over them (COMMITMENT §3.1, §9.1; INTERFACE §4.5, §5.1).
//
// The tables are the description's (stepSDK-plan.md §2.2, G601): `logos-cpp-gen` writes each
// document's nodes, fields, plans and declarations as constant data, in the description's order. It
// resolves nothing but names: a local reference holds its target's declaration index, an imported one
// the importing slot and the target's declaration index there. The validator follows them.
//
// The validator is the kit's `commitment/choice.nim` (`enterValidate`, `validateAt`, `select`,
// `observe`, `primitiveAccepts`) at core 639fa04, rule for rule and in the same order, so the two give
// the same verdict and the same path (the differential run in `tests/` holds them to it):
// - references and choice arms are followed first; a choice takes the one arm its plan leads the value
//   to, and the whole value is then validated against that arm;
// - maps are closed: an entry whose key is not one of the map's field names fails at that key (in the
//   marked scope the path stops before it, G278); then the fields in canonical order, a required one
//   absent failing at the map itself;
// - members are validated depth first in order, with the frames on the heap, so the native stack does
//   not grow with the payload depth (INTERFACE §4.5.1; the kit's I51);
// - a map, list or tuple nested `kDefaultMaxDepth` containers deep fails.
// On failure the path leads from the value's root to the first offending item: a text key for a map
// entry, an index for an array element, and for an unknown key the key itself when it is valid UTF-8
// text without U+0000 (G1074). Any other unknown key stops the path at the map that holds it.
#ifndef LOGOS_SDK_SCHEMA_HPP
#define LOGOS_SDK_SCHEMA_HPP

#include "cbor.hpp"
#include "config.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <string_view>
#include <vector>

LOGOS_SDK_BEGIN
namespace schema {

inline constexpr std::uint32_t kNone = std::numeric_limits<std::uint32_t>::max();

enum class NodeKind : std::uint8_t { Primitive, Literal, Map, List, Tuple, Choice, LocalRef, ImportedRef };

enum class Scalar : std::uint8_t { Bool, Uint8, Uint16, Uint32, Uint64, Int8, Int16, Int32, Int64, Tstr, Bstr };

// A scalar as the CBOR item it encodes as: a literal node's value (a bool, uint64, int64 or tstr;
// a negative int64 is the Nint item -1 - arg) or a plan's literal.
struct Lit {
    cbor::Kind kind = cbor::Kind::Uint;
    std::uint64_t arg = 0;   // Uint, Nint, Bool (0, 1)
    std::string_view text{};  // Text
};

struct Field {
    std::string_view name{};
    bool optional = false;
    std::uint32_t node = kNone;
};

// One node of a document's table. Which members apply depends on `kind`:
// - Primitive: `scalar`, and `sized` with `min` and `max` for a tstr or bstr with `.size` bounds;
// - Literal: `literal`;
// - Map: `fields[first, first + count)` in canonical order, `indices[order, order + count)` the
//   encoding order;
// - List: `child`, the element;
// - Tuple: `indices[first, first + count)`, the items;
// - Choice: `indices[first, first + count)`, the arms in canonical order, and `child`, the plan;
// - LocalRef: `child`, the target's declaration index in this document;
// - ImportedRef: `child`, the import slot, and `target`, the declaration index in that document.
struct Node {
    NodeKind kind = NodeKind::Primitive;
    Scalar scalar = Scalar::Bool;
    bool sized = false;
    std::uint64_t min = 0;
    std::uint64_t max = 0;
    Lit literal{};
    std::uint32_t first = 0;
    std::uint32_t count = 0;
    std::uint32_t order = 0;
    std::uint32_t child = kNone;
    std::uint32_t target = kNone;
};

enum class Test : std::uint8_t { MajorType, ScalarLiteral, TupleLength, FieldLiteral };

enum class Outcome : std::uint8_t { Major, Literal, Length, Absent, Other, NotApplicable };

// A selection plan step (COMMITMENT §3.1): a leaf with its canonical arm, or a test over
// `branches[first, first + count)`.
struct Plan {
    bool leaf = true;
    std::uint32_t arm = 0;
    Test test = Test::MajorType;
    std::string_view field{};  // FieldLiteral
    std::uint32_t first = 0;
    std::uint32_t count = 0;
};

// One outcome of a test; `next` is the plan it leads to, or kNone when it keeps no candidate.
struct Branch {
    Outcome outcome = Outcome::Other;
    std::uint8_t major = 0;      // Major
    std::uint64_t length = 0;    // Length
    Lit literal{};               // Literal
    std::uint32_t next = kNone;
};

// A body declaration (not a method) and its body node.
struct Decl {
    std::string_view name{};
    std::uint32_t body = kNone;
};

struct Document {
    std::string_view name_space{};
    std::array<std::uint8_t, 32> root{};
    std::span<const Node> nodes{};
    std::span<const Field> fields{};
    std::span<const std::uint32_t> indices{};
    std::span<const Plan> plans{};
    std::span<const Branch> branches{};
    std::span<const Decl> decls{};  // by qualified name, as the description lists them
    std::span<const Document* const> imports{};
};

// The declaration named `name`, or kNone. Usable in constant expressions: a generated header finds a
// common declaration this way, so a missing one fails to compile.
constexpr std::uint32_t find_decl(const Document& d, std::string_view name) noexcept {
    for (std::size_t i = 0; i < d.decls.size(); ++i)
        if (d.decls[i].name == name) return static_cast<std::uint32_t>(i);
    return kNone;
}

// A node of a document: where generated code points a validator.
struct At {
    const Document* doc = nullptr;
    std::uint32_t node = kNone;
};

namespace detail {

inline std::uint8_t major_of(const cbor::Value& v) noexcept {
    switch (v.kind()) {
        case cbor::Kind::Uint: return 0;
        case cbor::Kind::Nint: return 1;
        case cbor::Kind::Bytes: return 2;
        case cbor::Kind::Text: return 3;
        case cbor::Kind::Array: return 4;
        case cbor::Kind::Map: return 5;
        case cbor::Kind::Bool: return 7;
    }
    return 7;
}

// The decoder admits no tags, floats or other simple values, so every item but an array or a map is
// a scalar (the kit's `isScalar`).
inline bool is_scalar(const cbor::Value& v) noexcept {
    return !v.is(cbor::Kind::Array) && !v.is(cbor::Kind::Map);
}

// Whether `v` encodes as `l` (the kit's `matches`, which compares encodings): the same major type and
// argument, and for text the same bytes. Nothing is copied, so there is nothing to wipe (G276).
inline bool matches(const cbor::Value& v, const Lit& l) noexcept {
    if (v.kind() != l.kind) return false;
    switch (l.kind) {
        case cbor::Kind::Uint:
        case cbor::Kind::Nint:
        case cbor::Kind::Bool: return v.arg() == l.arg;
        case cbor::Kind::Text: return v.text_view() == l.text;
        default: return false;
    }
}

inline std::uint64_t top_of(Scalar s) noexcept {
    switch (s) {
        case Scalar::Uint8: return std::numeric_limits<std::uint8_t>::max();
        case Scalar::Uint16: return std::numeric_limits<std::uint16_t>::max();
        case Scalar::Uint32: return std::numeric_limits<std::uint32_t>::max();
        case Scalar::Uint64: return std::numeric_limits<std::uint64_t>::max();
        case Scalar::Int8: return static_cast<std::uint64_t>(std::numeric_limits<std::int8_t>::max());
        case Scalar::Int16: return static_cast<std::uint64_t>(std::numeric_limits<std::int16_t>::max());
        case Scalar::Int32: return static_cast<std::uint64_t>(std::numeric_limits<std::int32_t>::max());
        case Scalar::Int64: return static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());
        default: return 0;
    }
}

// [SPEC COMMITMENT §9.1; INTERFACE §1.3 ranges] The kit's `primitiveAccepts`.
inline bool primitive_accepts(const Node& n, const cbor::Value& v) noexcept {
    const std::uint64_t lo = n.sized ? n.min : 0;
    const std::uint64_t hi = n.sized ? n.max : std::numeric_limits<std::uint64_t>::max();
    switch (n.scalar) {
        case Scalar::Bool: return v.is(cbor::Kind::Bool);
        case Scalar::Uint8:
        case Scalar::Uint16:
        case Scalar::Uint32:
        case Scalar::Uint64: return v.is(cbor::Kind::Uint) && v.arg() <= top_of(n.scalar);
        case Scalar::Int8:
        case Scalar::Int16:
        case Scalar::Int32:
        case Scalar::Int64: {
            const std::uint64_t top = top_of(n.scalar);
            return (v.is(cbor::Kind::Uint) && v.arg() <= top) || (v.is(cbor::Kind::Nint) && v.arg() <= top);
        }
        case Scalar::Tstr: {
            if (!v.is(cbor::Kind::Text) || !v.valid_utf8()) return false;
            const std::string_view t = v.text_view();
            if (t.find('\0') != std::string_view::npos) return false;
            return t.size() >= lo && t.size() <= hi;
        }
        case Scalar::Bstr: return v.is(cbor::Kind::Bytes) && v.data().size() >= lo && v.data().size() <= hi;
    }
    return false;
}

// The kit's `observe`: whether `v` falls in outcome `o` of the test.
inline bool observe(Test test, std::string_view field, const cbor::Value& v, Outcome o, const Lit* lit,
                    std::uint8_t major, std::uint64_t length) noexcept {
    switch (test) {
        case Test::MajorType: return o == Outcome::Major && major_of(v) == major;
        case Test::ScalarLiteral:
            switch (o) {
                case Outcome::Literal: return is_scalar(v) && matches(v, *lit);
                case Outcome::NotApplicable: return !is_scalar(v);
                default: return is_scalar(v);
            }
        case Test::TupleLength:
            switch (o) {
                case Outcome::Length: return v.is(cbor::Kind::Array) && v.items().size() == length;
                case Outcome::NotApplicable: return !v.is(cbor::Kind::Array);
                default: return v.is(cbor::Kind::Array);
            }
        case Test::FieldLiteral: {
            if (!v.is(cbor::Kind::Map)) return o == Outcome::NotApplicable;
            const cbor::Value* value = nullptr;
            for (const cbor::Entry& e : v.entries())
                if (e.key.is(cbor::Kind::Text) && e.key.text_view() == field) value = &e.value;
            switch (o) {
                case Outcome::Absent: return value == nullptr;
                case Outcome::Other: return value != nullptr;
                case Outcome::Literal: return value != nullptr && matches(*value, *lit);
                default: return false;
            }
        }
    }
    return false;
}

}  // namespace detail

// [SPEC COMMITMENT §3.1] The one candidate arm plan `p` of `d` leads `v` to, or kNone (the kit's
// `select`). The caller then validates all of `v` against that arm.
inline std::uint32_t select(const Document& d, std::uint32_t p, const cbor::Value& v) noexcept {
    std::uint32_t at = p;
    while (!d.plans[at].leaf) {
        const Plan& step = d.plans[at];
        bool found = false;
        std::uint32_t next = kNone;
        std::uint32_t other = kNone;
        for (std::uint32_t i = 0; i < step.count; ++i) {
            const Branch& b = d.branches[step.first + i];
            if (b.outcome == Outcome::Other) {
                other = b.next;
            } else if (detail::observe(step.test, step.field, v, b.outcome, &b.literal, b.major, b.length)) {
                next = b.next;
                found = true;
                break;
            }
        }
        if (!found && detail::observe(step.test, step.field, v, Outcome::Other, nullptr, 0, 0)) next = other;
        if (next == kNone) return kNone;
        at = next;
    }
    return d.plans[at].arm;
}

// The body of the declaration a reference names, as the kit's `resolve`.
inline At resolve(const Document& d, const Node& n) noexcept {
    if (n.kind == NodeKind::LocalRef) return At{&d, d.decls[n.child].body};
    const Document* to = d.imports[n.child];
    return At{to, to->decls[n.target].body};
}

namespace detail {

struct Frame {
    const Document* doc;
    const Node* n;
    const cbor::Value* v;
    std::size_t depth;  // the maps and arrays above `v`
    std::uint32_t next; // the next schema field or array element
    bool member;        // entered as a member: its segment is the last one on the path
};

enum class Entered : std::uint8_t { Failed, Valid, Pushed };

// The kit's `enterValidate`: follows references and choice arms from `at`, then validates a scalar or
// checks a container's own shape and pushes its frame.
inline Entered enter(std::vector<Frame>& stack, At at, const cbor::Value& v, std::size_t depth, bool member,
                     std::vector<cbor::Value>& path, bool marked) {
    const Document* doc = at.doc;
    const Node* n = &doc->nodes[at.node];
    std::vector<const Node*> followed;  // since the last container, to refuse a cycle
    while (n->kind == NodeKind::Choice || n->kind == NodeKind::LocalRef || n->kind == NodeKind::ImportedRef) {
        for (const Node* f : followed)
            if (f == n) return Entered::Failed;  // references and arms that cycle without a container
        followed.push_back(n);
        if (n->kind == NodeKind::Choice) {
            const std::uint32_t arm = select(*doc, n->child, v);
            if (arm == kNone) return Entered::Failed;
            n = &doc->nodes[doc->indices[n->first + arm]];
        } else {
            const At t = resolve(*doc, *n);
            doc = t.doc;
            n = &doc->nodes[t.node];
        }
    }
    const bool container = n->kind == NodeKind::Map || n->kind == NodeKind::List || n->kind == NodeKind::Tuple;
    if (container && depth >= cbor::kDefaultMaxDepth) return Entered::Failed;
    switch (n->kind) {
        case NodeKind::Primitive: return primitive_accepts(*n, v) ? Entered::Valid : Entered::Failed;
        case NodeKind::Literal: return is_scalar(v) && matches(v, n->literal) ? Entered::Valid : Entered::Failed;
        case NodeKind::Map: {
            if (!v.is(cbor::Kind::Map)) return Entered::Failed;
            for (const cbor::Entry& e : v.entries()) {
                bool known = false;
                if (e.key.is(cbor::Kind::Text))
                    for (std::uint32_t i = 0; i < n->count && !known; ++i)
                        known = doc->fields[n->first + i].name == e.key.text_view();
                if (!known) {
                    // [DECISIONS G278] The unknown key comes from the payload: for a marked one the
                    // path stops before it. [DECISIONS G1074] (A429-SC-03 item 1) Otherwise it enters the
                    // path only as valid UTF-8 text without U+0000: a path segment is a text or an
                    // unsigned integer, which names an array index [SPEC INTERFACE l.3183, l.3304], so
                    // any other key would make the detail invalid, an integer one would read as an index,
                    // and copying a nested key would recurse once per level. Every SDK writes these bytes.
                    if (!marked && e.key.is(cbor::Kind::Text) && e.key.valid_utf8() &&
                        e.key.text_view().find('\0') == std::string_view::npos)
                        path.push_back(e.key);
                    return Entered::Failed;
                }
            }
            stack.push_back(Frame{doc, n, &v, depth, 0, member});
            return Entered::Pushed;
        }
        case NodeKind::List:
            if (!v.is(cbor::Kind::Array)) return Entered::Failed;
            stack.push_back(Frame{doc, n, &v, depth, 0, member});
            return Entered::Pushed;
        case NodeKind::Tuple:
            if (!v.is(cbor::Kind::Array) || v.items().size() != n->count) return Entered::Failed;
            stack.push_back(Frame{doc, n, &v, depth, 0, member});
            return Entered::Pushed;
        default: return Entered::Failed;
    }
}

inline const cbor::Value* field_value(const cbor::Value& v, std::string_view name) noexcept {
    for (const cbor::Entry& e : v.entries())
        if (e.key.is(cbor::Kind::Text) && e.key.text_view() == name) return &e.value;
    return nullptr;
}

}  // namespace detail

// Whether `v` is valid under node `at` (the kit's `validateAt` from depth 0). On failure `path` holds
// the path to the first offending item; on success it is empty. `marked`: the value is a marked
// payload's (INTERFACE §1.4.1), whose unknown keys stay off the path (G278).
inline bool validate(At at, const cbor::Value& v, std::vector<cbor::Value>& path, bool marked = false) {
    path.clear();
    std::vector<detail::Frame> stack;
    if (detail::enter(stack, at, v, 0, false, path, marked) == detail::Entered::Failed) return false;
    while (!stack.empty()) {
        const std::size_t t = stack.size() - 1;
        const Document* d = stack[t].doc;
        const Node* c = stack[t].n;
        const cbor::Value& cv = *stack[t].v;
        const std::uint32_t i = stack[t].next;
        bool found = false;
        std::uint32_t child = kNone;
        const cbor::Value* x = nullptr;
        switch (c->kind) {
            case NodeKind::Map: {
                // The next present field in schema order; a required one must be present.
                std::uint32_t j = i;
                while (j < c->count && x == nullptr) {
                    const Field& f = d->fields[c->first + j];
                    x = detail::field_value(cv, f.name);
                    if (x == nullptr && !f.optional) return false;
                    ++j;
                }
                stack[t].next = j;
                if (x != nullptr) {
                    found = true;
                    const Field& f = d->fields[c->first + j - 1];
                    child = f.node;
                    path.push_back(cbor::Value::text(f.name));
                }
                break;
            }
            case NodeKind::List:
                if (i < cv.items().size()) {
                    found = true;
                    child = c->child;
                    x = &cv.items()[i];
                    path.push_back(cbor::Value::uint(i));
                }
                stack[t].next = i + 1;
                break;
            case NodeKind::Tuple:
                if (i < cv.items().size()) {
                    found = true;
                    child = d->indices[c->first + i];
                    x = &cv.items()[i];
                    path.push_back(cbor::Value::uint(i));
                }
                stack[t].next = i + 1;
                break;
            default: return false;
        }
        if (!found) {
            // Every member is valid: the container is, and its own segment goes.
            const bool member = stack[t].member;
            stack.pop_back();
            if (member) path.pop_back();
            continue;
        }
        const std::size_t depth = stack[t].depth + 1;
        switch (detail::enter(stack, At{d, child}, *x, depth, true, path, marked)) {
            case detail::Entered::Failed: return false;
            case detail::Entered::Valid: path.pop_back(); break;
            case detail::Entered::Pushed: break;
        }
    }
    return true;
}

// The declaration `name` of `d` as a node, or an empty `At` when `d` declares no such body.
inline At declaration(const Document& d, std::string_view name) noexcept {
    const std::uint32_t i = find_decl(d, name);
    if (i == kNone) return At{};
    return At{&d, d.decls[i].body};
}

}  // namespace schema
LOGOS_SDK_END

#endif  // LOGOS_SDK_SCHEMA_HPP
