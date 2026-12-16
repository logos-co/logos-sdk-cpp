// tests/c2/schema_check.cpp: C2's differential run over the generated validators and coders
// (stepSDK-plan.md §4.3, §7.1 C2).
//
//   schema_check gen DESCRIPTION-DIR CORPUS.tsv DESCRIPTIONS.txt
//       writes a seeded corpus of values for every body declaration of every document the goldens
//       render, and the list of their descriptions (`DESCRIPTION-DIR/<file>`, in the order of
//       `LOGOS_C2_DESCRIPTIONS`) for `tests/nim/c2_schema_verdict.nim`
//   schema_check check CORPUS.tsv KIT-VERDICTS.txt
//       validates every corpus value with the generated tables and compares each verdict and path
//       with the kit's, outside the marked scope and inside it; round-trips every valid value of a
//       declaration the goldens give a C++ type through its coder (the bytes must come back equal);
//       and holds the typed `decode` and `encode` to the same verdicts
//
// The corpus is generated from the tables, not from the kit: valid values over every node kind, with
// each optional field, list length and choice arm drawn from a seeded `std::mt19937_64` (its raw
// output only, which the standard fixes, so every platform writes the same corpus); the same values
// with one or two mutations (a wrong type, a key dropped or unknown, a string or byte string one
// longer or shorter, a NUL, invalid UTF-8, an integer past its range, a tuple one longer or shorter);
// and, for a recursive declaration, chains around the depth limit.
#include "goldens.hpp"
#include "hex.hpp"

#include <logos/sdk/cbor.hpp>
#include <logos/sdk/codec.hpp>
#include <logos/sdk/schema.hpp>

#include <algorithm>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <map>
#include <random>
#include <set>
#include <span>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace {

namespace cbor = ::logos::sdk::cbor;
namespace schema = ::logos::sdk::schema;
namespace gen = ::logos::sdk::gen;
using cbor::Value;
using schema::At;
using schema::Document;
using schema::Node;
using schema::NodeKind;
using schema::Scalar;

struct DescInfo {
    const char* file;
    std::span<const Document* const> docs;
};

const std::vector<DescInfo>& descriptions() {
    static const std::vector<DescInfo> all = {
#define C2_INFO(stem, file) DescInfo{file, ::logos::sdk::gen::desc_##stem::documents},
        LOGOS_C2_DESCRIPTIONS(C2_INFO)
#undef C2_INFO
    };
    return all;
}

// --- the tables' shape ---------------------------------------------------------------------------

constexpr std::uint64_t kInf = std::uint64_t{1} << 40;
constexpr std::uint64_t kDeep = 4096;

// Through references to the node a value is validated against.
At follow(At a) {
    for (;;) {
        const Node& n = a.doc->nodes[a.node];
        if (n.kind != NodeKind::LocalRef && n.kind != NodeKind::ImportedRef) return a;
        a = schema::resolve(*a.doc, n);
    }
}

// Per node: the size of its smallest value (kInf when it has none), and how deeply its values can
// nest containers (kDeep standing for unbounded).
class Shape {
public:
    explicit Shape(const std::vector<const Document*>& docs) {
        for (const Document* d : docs) {
            cost_[d].assign(d->nodes.size(), kInf);
            depth_[d].assign(d->nodes.size(), 0);
        }
        for (bool changed = true; changed;) {
            changed = false;
            for (const Document* d : docs)
                for (std::uint32_t i = 0; i < d->nodes.size(); ++i) changed = step(At{d, i}) || changed;
        }
    }
    std::uint64_t cost(At a) const { return cost_.at(a.doc)[a.node]; }
    std::uint64_t depth(At a) const { return depth_.at(a.doc)[a.node]; }

private:
    static std::uint64_t add(std::uint64_t a, std::uint64_t b) { return std::min(kInf, a + b); }

    bool step(At a) {
        const Document& d = *a.doc;
        const Node& n = d.nodes[a.node];
        std::uint64_t c = 1, h = 0;
        switch (n.kind) {
            case NodeKind::Primitive:
            case NodeKind::Literal: break;
            case NodeKind::Map:
                for (std::uint32_t j = 0; j < n.count; ++j) {
                    const schema::Field& f = d.fields[n.first + j];
                    if (!f.optional) c = add(c, cost(At{a.doc, f.node}));
                    h = std::max(h, depth(At{a.doc, f.node}));
                }
                h = std::min(kDeep, h + 1);
                break;
            case NodeKind::List: h = std::min(kDeep, depth(At{a.doc, n.child}) + 1); break;
            case NodeKind::Tuple:
                for (std::uint32_t j = 0; j < n.count; ++j) {
                    const At x{a.doc, d.indices[n.first + j]};
                    c = add(c, cost(x));
                    h = std::max(h, depth(x));
                }
                h = std::min(kDeep, h + 1);
                break;
            case NodeKind::Choice:
                c = kInf;
                for (std::uint32_t j = 0; j < n.count; ++j) {
                    const At x{a.doc, d.indices[n.first + j]};
                    c = std::min(c, cost(x));
                    h = std::max(h, depth(x));
                }
                break;
            case NodeKind::LocalRef:
            case NodeKind::ImportedRef: {
                const At x = schema::resolve(d, n);
                c = cost(x);
                h = depth(x);
                break;
            }
        }
        bool changed = false;
        std::uint64_t& oc = cost_[a.doc][a.node];
        std::uint64_t& oh = depth_[a.doc][a.node];
        if (c < oc) {
            oc = c;
            changed = true;
        }
        if (h > oh) {
            oh = h;
            changed = true;
        }
        return changed;
    }

    std::map<const Document*, std::vector<std::uint64_t>> cost_, depth_;
};

// --- values --------------------------------------------------------------------------------------

class Rng {
public:
    explicit Rng(std::uint64_t seed) : g_(seed) {}
    std::uint64_t next() { return g_(); }
    std::uint64_t below(std::uint64_t n) { return n == 0 ? 0 : g_() % n; }
    bool coin() { return (g_() & 1) != 0; }

private:
    std::mt19937_64 g_;
};

class Generator {
public:
    Generator(Rng& r, const Shape& s) : r_(r), s_(s) {}

    // A value of `at`: below `budget` levels optional fields are left out, lists are empty and a
    // choice takes its smallest arm.
    Value value(At at, int budget) {
        const Document& d = *at.doc;
        const Node& n = d.nodes[at.node];
        switch (n.kind) {
            case NodeKind::Primitive: return primitive(n);
            case NodeKind::Literal: return literal(n.literal);
            case NodeKind::Map: {
                std::vector<cbor::Entry> es;
                for (std::uint32_t j = 0; j < n.count; ++j) {
                    const schema::Field& f = d.fields[n.first + j];
                    if (f.optional && (budget <= 0 || !r_.coin())) continue;
                    es.push_back(cbor::Entry{Value::text(f.name), value(At{at.doc, f.node}, budget - 1)});
                }
                return Value::map(std::move(es));
            }
            case NodeKind::List: {
                std::vector<Value> items;
                const std::uint64_t k = budget > 0 ? r_.below(4) : 0;
                for (std::uint64_t j = 0; j < k; ++j) items.push_back(value(At{at.doc, n.child}, budget - 1));
                return Value::array(std::move(items));
            }
            case NodeKind::Tuple: {
                std::vector<Value> items;
                for (std::uint32_t j = 0; j < n.count; ++j)
                    items.push_back(value(At{at.doc, d.indices[n.first + j]}, budget - 1));
                return Value::array(std::move(items));
            }
            case NodeKind::Choice: return value(arm(at, budget > 0), budget);
            case NodeKind::LocalRef:
            case NodeKind::ImportedRef: return value(schema::resolve(d, n), budget);
        }
        return Value::uint(0);
    }

    // A value of `at` nesting as deeply as it can, up to `rem` containers below its own.
    Value deep(At at, std::uint64_t rem) {
        const Document& d = *at.doc;
        const Node& n = d.nodes[at.node];
        switch (n.kind) {
            case NodeKind::Map: {
                if (rem == 0) return value(at, 0);
                std::uint32_t best = n.count;
                for (std::uint32_t j = 0; j < n.count; ++j) {
                    const At x{at.doc, d.fields[n.first + j].node};
                    if (s_.cost(x) < kInf && (best == n.count || s_.depth(x) > s_.depth(At{at.doc, d.fields[n.first + best].node})))
                        best = j;
                }
                std::vector<cbor::Entry> es;
                for (std::uint32_t j = 0; j < n.count; ++j) {
                    const schema::Field& f = d.fields[n.first + j];
                    if (j == best)
                        es.push_back(cbor::Entry{Value::text(f.name), deep(At{at.doc, f.node}, rem - 1)});
                    else if (!f.optional)
                        es.push_back(cbor::Entry{Value::text(f.name), value(At{at.doc, f.node}, 0)});
                }
                return Value::map(std::move(es));
            }
            case NodeKind::List: {
                std::vector<Value> items;
                if (rem > 0) items.push_back(deep(At{at.doc, n.child}, rem - 1));
                return Value::array(std::move(items));
            }
            case NodeKind::Tuple: {
                if (rem == 0) return value(at, 0);
                std::uint32_t best = 0;
                for (std::uint32_t j = 1; j < n.count; ++j)
                    if (s_.depth(At{at.doc, d.indices[n.first + j]}) > s_.depth(At{at.doc, d.indices[n.first + best]}))
                        best = j;
                std::vector<Value> items;
                for (std::uint32_t j = 0; j < n.count; ++j) {
                    const At x{at.doc, d.indices[n.first + j]};
                    items.push_back(j == best ? deep(x, rem - 1) : value(x, 0));
                }
                return Value::array(std::move(items));
            }
            case NodeKind::Choice: {
                At best{};
                for (std::uint32_t j = 0; j < n.count; ++j) {
                    const At x{at.doc, d.indices[n.first + j]};
                    if (s_.cost(x) < kInf && (best.doc == nullptr || s_.depth(x) > s_.depth(best))) best = x;
                }
                return deep(best, rem);
            }
            case NodeKind::LocalRef:
            case NodeKind::ImportedRef: return deep(schema::resolve(d, n), rem);
            default: return value(at, 0);
        }
    }

    // One mutation at a node of `v` drawn at random.
    void mutate(Value& v) {
        std::vector<Value*> all;
        std::vector<Value*> todo{&v};
        while (!todo.empty()) {
            Value* x = todo.back();
            todo.pop_back();
            all.push_back(x);
            for (Value& i : x->items()) todo.push_back(&i);
            for (cbor::Entry& e : x->entries()) todo.push_back(&e.value);
        }
        Value& x = *all[r_.below(all.size())];
        if (r_.below(4) == 0) {
            x = other_kind(x);
            return;
        }
        switch (x.kind()) {
            case cbor::Kind::Uint:
                switch (r_.below(4)) {
                    case 0: x = x.arg() == UINT64_MAX ? Value::nint(0) : Value::uint(x.arg() + 1); break;
                    case 1: x = x.arg() == 0 ? Value::nint(0) : Value::uint(x.arg() - 1); break;
                    case 2: x = Value::nint(x.arg()); break;
                    default: x = Value::uint(UINT64_MAX); break;
                }
                break;
            case cbor::Kind::Nint:
                switch (r_.below(4)) {
                    case 0: x = x.arg() == UINT64_MAX ? Value::uint(0) : Value::nint(x.arg() + 1); break;
                    case 1: x = x.arg() == 0 ? Value::uint(0) : Value::nint(x.arg() - 1); break;
                    case 2: x = Value::uint(x.arg()); break;
                    default: x = Value::nint(UINT64_MAX); break;
                }
                break;
            case cbor::Kind::Bool: x = Value::boolean(!x.as_bool()); break;
            case cbor::Kind::Text: {
                std::vector<std::uint8_t> b(x.data().begin(), x.data().end());
                switch (r_.below(5)) {
                    case 0: b.push_back('a'); break;
                    case 1:
                        if (b.empty())
                            b.push_back('a');
                        else
                            b.pop_back();
                        break;
                    case 2: b.push_back(0); break;
                    case 3: b.assign(1, 0xff); break;
                    default: b.push_back(0xc3); break;
                }
                x = Value::text_bytes(b, false);
                break;
            }
            case cbor::Kind::Bytes: {
                std::vector<std::uint8_t> b(x.data().begin(), x.data().end());
                if (b.empty() || r_.coin())
                    b.push_back(static_cast<std::uint8_t>(r_.next()));
                else
                    b.pop_back();
                x = Value::bytes(std::move(b));
                break;
            }
            case cbor::Kind::Array: {
                std::vector<Value>& items = x.items();
                switch (r_.below(4)) {
                    case 0: items.push_back(items.empty() ? Value::uint(0) : items[r_.below(items.size())]); break;
                    case 1:
                        if (items.empty())
                            items.push_back(Value::uint(0));
                        else
                            items.pop_back();
                        break;
                    case 2:
                        if (items.size() >= 2)
                            std::swap(items.front(), items.back());
                        else
                            items.push_back(Value::text("x"));
                        break;
                    default: items.clear(); break;
                }
                break;
            }
            case cbor::Kind::Map: {
                std::vector<cbor::Entry>& es = x.entries();
                switch (r_.below(5)) {
                    case 0:
                        if (!es.empty()) {
                            es.erase(es.begin() + static_cast<std::ptrdiff_t>(r_.below(es.size())));
                            break;
                        }
                        [[fallthrough]];
                    case 1: {
                        std::string k = "Zz";
                        k += static_cast<char>('a' + r_.below(26));
                        es.push_back(cbor::Entry{Value::text(k), Value::uint(0)});
                        break;
                    }
                    case 2: es.push_back(cbor::Entry{Value::uint(r_.below(3)), Value::uint(0)}); break;
                    case 3:
                        if (!es.empty())
                            es[r_.below(es.size())].key = Value::text("Zz");
                        else
                            es.push_back(cbor::Entry{Value::text("Zz"), Value::text("x")});
                        break;
                    default:
                        if (!es.empty()) {
                            Value& y = es[r_.below(es.size())].value;
                            y = other_kind(y);
                        } else {
                            es.push_back(cbor::Entry{Value::boolean(true), Value::uint(0)});
                        }
                        break;
                }
                break;
            }
        }
    }

private:
    static Value other_kind(const Value& v) {
        switch (v.kind()) {
            case cbor::Kind::Uint: return Value::text("x");
            case cbor::Kind::Nint: return Value::boolean(true);
            case cbor::Kind::Bool: return Value::uint(1);
            case cbor::Kind::Bytes: return Value::text("x");
            case cbor::Kind::Text: return Value::uint(7);
            case cbor::Kind::Array: return Value::map({});
            case cbor::Kind::Map: return Value::array({});
        }
        return Value::uint(0);
    }

    static Value literal(const schema::Lit& l) {
        switch (l.kind) {
            case cbor::Kind::Uint: return Value::uint(l.arg);
            case cbor::Kind::Nint: return Value::nint(l.arg);
            case cbor::Kind::Bool: return Value::boolean(l.arg != 0);
            case cbor::Kind::Text: return Value::text(l.text);
            default: return Value::uint(0);
        }
    }

    // A byte length within the node's bounds, at an edge more often than not.
    std::uint64_t length(const Node& n) {
        if (!n.sized) return r_.below(7);
        const std::uint64_t hi = std::min(n.max, n.min + 64);
        switch (r_.below(3)) {
            case 0: return n.min;
            case 1: return hi;
            default: return n.min + r_.below(hi - n.min + 1);
        }
    }

    Value primitive(const Node& n) {
        const std::uint64_t top = schema::detail::top_of(n.scalar);
        switch (n.scalar) {
            case Scalar::Bool: return Value::boolean(r_.coin());
            case Scalar::Uint8:
            case Scalar::Uint16:
            case Scalar::Uint32:
            case Scalar::Uint64: {
                const std::uint64_t k = r_.below(4);
                if (k == 0) return Value::uint(0);
                if (k == 1) return Value::uint(top);
                return Value::uint(top == UINT64_MAX ? r_.next() : r_.below(top + 1));
            }
            case Scalar::Int8:
            case Scalar::Int16:
            case Scalar::Int32:
            case Scalar::Int64: {
                std::uint64_t m = 0;
                switch (r_.below(3)) {
                    case 0: m = 0; break;
                    case 1: m = top; break;
                    default: m = r_.below(top + 1); break;
                }
                return r_.coin() ? Value::nint(m) : Value::uint(m);
            }
            case Scalar::Tstr: {
                const std::uint64_t len = length(n);
                std::string s;
                while (s.size() < len) {
                    const std::uint64_t k = r_.below(10);
                    if (k == 0 && len - s.size() >= 2)
                        s += "\xc3\xa9";
                    else if (k == 1 && len - s.size() >= 3)
                        s += "\xe2\x82\xac";
                    else
                        s += static_cast<char>('a' + r_.below(26));
                }
                return Value::text(s);
            }
            case Scalar::Bstr: {
                std::vector<std::uint8_t> b(length(n));
                for (std::uint8_t& x : b) x = static_cast<std::uint8_t>(r_.next());
                return Value::bytes(std::move(b));
            }
        }
        return Value::uint(0);
    }

    // A choice arm with a finite value: any of them when `any`, else the smallest.
    At arm(At at, bool any) {
        const Document& d = *at.doc;
        const Node& n = d.nodes[at.node];
        std::vector<At> arms;
        for (std::uint32_t j = 0; j < n.count; ++j) {
            const At x{at.doc, d.indices[n.first + j]};
            if (s_.cost(x) < kInf) arms.push_back(x);
        }
        if (any) return arms[r_.below(arms.size())];
        return *std::min_element(arms.begin(), arms.end(),
                                 [&](const At& a, const At& b) { return s_.cost(a) < s_.cost(b); });
    }

    Rng& r_;
    const Shape& s_;
};

std::vector<const Document*> all_documents() {
    std::vector<const Document*> out;
    std::vector<const Document*> todo;
    for (const DescInfo& di : descriptions())
        for (const Document* d : di.docs)
            if (d != nullptr) todo.push_back(d);
    while (!todo.empty()) {
        const Document* d = todo.back();
        todo.pop_back();
        if (std::find(out.begin(), out.end(), d) != out.end()) continue;
        out.push_back(d);
        for (const Document* i : d->imports) todo.push_back(i);
    }
    return out;
}

int generate(const std::string& dir, const std::string& corpus_path, const std::string& list_path) {
    std::ofstream list(list_path, std::ios::binary);
    for (const DescInfo& di : descriptions()) list << dir << "/" << di.file << "\n";
    const Shape shape(all_documents());
    Rng rng(0x4c4f474f53433200ULL);  // "LOGOSC2"
    Generator g(rng, shape);
    std::ofstream out(corpus_path, std::ios::binary);
    std::size_t lines = 0;
    for (std::uint32_t i = 0; i < descriptions().size(); ++i) {
        const DescInfo& di = descriptions()[i];
        for (std::uint32_t doc = 0; doc < di.docs.size(); ++doc) {
            const Document* d = di.docs[doc];
            if (d == nullptr) continue;
            for (const schema::Decl& decl : d->decls) {
                if (decl.body == schema::kNone) continue;
                const At at{d, decl.body};
                std::set<std::string> seen;
                auto emit = [&](const Value& v) {
                    const std::string h = test::hex(cbor::encode(v));
                    if (!seen.insert(h).second) return;
                    out << i << '\t' << doc << '\t' << decl.name << '\t' << h << '\n';
                    ++lines;
                };
                for (const Value& v : {Value::uint(0), Value::nint(0), Value::boolean(false), Value::text(""),
                                       Value::bytes(std::vector<std::uint8_t>{}), Value::array({}), Value::map({})})
                    emit(v);
                if (shape.cost(at) >= kInf) continue;
                for (int budget = 0; budget <= 4; ++budget)
                    for (int k = 0; k < 3; ++k) emit(g.value(at, budget));
                for (int k = 0; k < 30; ++k) {
                    Value v = g.value(at, static_cast<int>(rng.below(4)));
                    g.mutate(v);
                    if (rng.coin()) g.mutate(v);
                    emit(v);
                }
                if (shape.depth(at) >= kDeep)
                    for (std::uint64_t rem = 1018; rem <= 1028; ++rem) {
                        Value v = g.deep(at, rem);
                        emit(v);
                        g.mutate(v);
                        emit(v);
                    }
            }
        }
    }
    std::cout << "schema_check: " << lines << " values over " << descriptions().size() << " descriptions\n";
    return out && list ? 0 : 1;
}

// --- the check -----------------------------------------------------------------------------------

struct Case {
    std::span<const std::uint8_t> bytes;
    const Value* value = nullptr;  // null: no deterministic-CBOR item
    bool ok = false, marked_ok = false;
    const std::vector<Value>* path = nullptr;
    const std::vector<Value>* marked_path = nullptr;
};

template <class C>
struct RefOf {
    static constexpr bool value = false;
};
template <class T>
struct RefOf<gen::Ref<T>> {
    static constexpr bool value = requires { gen::Codec<T>::at(); };
    using type = T;
};

// The coder of one declaration against one corpus value; an empty result is a pass.
template <class C>
std::string check_coder(const Case& c) {
    if constexpr (RefOf<C>::value) {
        using T = typename RefOf<C>::type;
        for (const bool marked : {false, true}) {
            auto x = ::logos::sdk::decode<T>(c.bytes, marked);
            const bool ok = marked ? c.marked_ok : c.ok;
            if (c.value == nullptr) {
                if (x.has_value() || x.error().kind != ::logos::sdk::CodecError::Kind::Cbor)
                    return "typed decode took an item the decoder refuses";
                continue;
            }
            if (x.has_value() != ok) return std::string("typed decode disagrees with the validator") + (marked ? " (marked)" : "");
            if (!ok) {
                if (x.error().kind != ::logos::sdk::CodecError::Kind::Schema ||
                    x.error().path != *(marked ? c.marked_path : c.path))
                    return std::string("typed decode's path differs") + (marked ? " (marked)" : "");
                continue;
            }
            auto y = ::logos::sdk::encode(*x);
            if (!y.has_value()) return "typed encode refuses a decoded value";
            if (!std::equal(y->begin(), y->end(), c.bytes.begin(), c.bytes.end())) return "typed encode changes the bytes";
        }
    }
    if (c.value == nullptr || !c.ok) return {};
    typename C::type x{};
    gen::DecWork dw;
    C::read(dw, *c.value, x);
    gen::run(dw);
    std::vector<std::uint8_t> out;
    gen::EncWork ew(out);
    C::write(ew, x);
    gen::run(ew);
    if (!std::equal(out.begin(), out.end(), c.bytes.begin(), c.bytes.end()))
        return "the coder's round trip changes the bytes: " + test::hex(out);
    return {};
}

using Key = std::tuple<std::uint32_t, std::uint32_t, std::uint32_t>;

struct Coder {
    std::string (*check)(const Case&) = nullptr;
    std::size_t ok_values = 0;
};

struct Registry {
    std::map<Key, Coder> coders;
    std::vector<std::string> errors;

    template <class C>
    void add(std::uint32_t desc, std::uint32_t doc, const Document& d, std::uint32_t decl) {
        coders[Key{desc, doc, decl}].check = &check_coder<C>;
        if constexpr (RefOf<C>::value) {
            const At a = follow(gen::Codec<typename RefOf<C>::type>::at());
            const At b = follow(At{&d, d.decls[decl].body});
            if (a.doc != b.doc || a.node != b.node)
                errors.push_back(std::string(d.decls[decl].name) + ": its type's at() names another node");
        }
    }
};

Registry registry() {
    Registry reg;
    std::uint32_t desc = 0;
#define C2_REGISTER(stem, file)                                                                          \
    ::logos::sdk::gen::desc_##stem::for_each_document([&](std::uint32_t doc, const Document& d, auto visit) { \
        visit([&]<class C>(std::uint32_t decl) { reg.add<C>(desc, doc, d, decl); });                     \
    });                                                                                                  \
    ++desc;
    LOGOS_C2_DESCRIPTIONS(C2_REGISTER)
#undef C2_REGISTER
    return reg;
}

std::vector<std::string> split(const std::string& line) {
    std::vector<std::string> f;
    std::size_t at = 0;
    for (;;) {
        const std::size_t tab = line.find('\t', at);
        f.push_back(line.substr(at, tab == std::string::npos ? std::string::npos : tab - at));
        if (tab == std::string::npos) return f;
        at = tab + 1;
    }
}

std::string verdict(bool ok, const std::vector<Value>& path) {
    return ok ? std::string("ok") : "fail " + test::hex(cbor::encode(Value::array(path)));
}

// [DECISIONS G1074] Until logos-sdk-common pins G1074 (v0.1.13), the kit puts every unknown map key on the
// path, and this validator only valid UTF-8 text without U+0000. So the one difference allowed: outside the
// marked scope, the kit's path is this one's and one key more, which is not such a text; inside it, the
// verdicts are equal. Remove this with the re-pin.
bool kit_path_has_a_key_more(const std::string& mine, const std::string& theirs) {
    const std::size_t a = mine.find('\t'), b = theirs.find('\t');
    if (a == std::string::npos || b == std::string::npos || mine.substr(a) != theirs.substr(b)) return false;
    if (!mine.starts_with("fail ") || !theirs.starts_with("fail ")) return false;
    auto m = cbor::decode(test::unhex(mine.substr(5, a - 5)));
    cbor::DecodeOptions o;
    o.keep_invalid_utf8 = true;
    auto t = cbor::decode(test::unhex(theirs.substr(5, b - 5)), o);
    if (!m || !t || m->items().size() + 1 != t->items().size()) return false;
    for (std::size_t i = 0; i < m->items().size(); ++i)
        if (!(m->items()[i] == t->items()[i])) return false;
    const Value& key = t->items().back();
    return !(key.is(cbor::Kind::Text) && key.valid_utf8() && key.text_view().find('\0') == std::string::npos);
}

int check(const std::string& corpus_path, const std::string& kit_path) {
    Registry reg = registry();
    std::ifstream corpus(corpus_path, std::ios::binary), kit(kit_path, std::ios::binary);
    if (!corpus || !kit) {
        std::cerr << "schema_check: cannot read the corpus or the kit's verdicts\n";
        return 2;
    }
    std::size_t n = 0, valid = 0, invalid = 0, refused = 0, round_trips = 0, mismatches = 0, key_more = 0;
    std::string line, theirs;
    auto report = [&](std::size_t at, const std::string& what) {
        if (++mismatches <= 30) std::cerr << "line " << at << ": " << what << "\n";
    };
    while (std::getline(corpus, line)) {
        ++n;
        if (!std::getline(kit, theirs)) {
            std::cerr << "schema_check: the kit's verdicts end at line " << n << "\n";
            return 1;
        }
        const std::vector<std::string> f = split(line);
        if (f.size() != 4) {
            std::cerr << "schema_check: line " << n << " is not description, document, declaration and hex\n";
            return 2;
        }
        const std::uint32_t desc = static_cast<std::uint32_t>(std::stoul(f[0]));
        const std::uint32_t doc = static_cast<std::uint32_t>(std::stoul(f[1]));
        const Document* d = descriptions().at(desc).docs[doc];
        const std::uint32_t decl = schema::find_decl(*d, f[2]);
        if (decl == schema::kNone) {
            std::cerr << "schema_check: line " << n << ": " << f[2] << " is not declared\n";
            return 2;
        }
        const At at{d, d->decls[decl].body};
        const std::vector<std::uint8_t> bytes = test::unhex(f[3]);
        cbor::DecodeOptions o;
        o.keep_invalid_utf8 = true;
        auto v = cbor::decode(bytes, o);
        Case c;
        c.bytes = bytes;
        std::vector<Value> path, marked_path;
        std::string mine;
        if (!v) {
            mine = "cbor";
            ++refused;
        } else {
            c.value = &*v;
            c.ok = schema::validate(at, *v, path, false);
            c.marked_ok = schema::validate(at, *v, marked_path, true);
            mine = verdict(c.ok, path) + "\t" + verdict(c.marked_ok, marked_path);
            c.path = &path;
            c.marked_path = &marked_path;
            (c.ok ? valid : invalid) += 1;
        }
        if (mine != theirs && kit_path_has_a_key_more(mine, theirs))
            ++key_more;
        else if (mine != theirs)
            report(n, std::string(descriptions()[desc].file) + " " + f[2] + " " + f[3].substr(0, 120) + ": kit `" + theirs +
                          "`, C++ `" + mine + "`");
        auto it = reg.coders.find(Key{desc, doc, decl});
        if (it == reg.coders.end()) continue;
        const std::string why = it->second.check(c);
        if (!why.empty()) report(n, f[2] + ": " + why);
        if (c.ok) {
            ++it->second.ok_values;
            ++round_trips;
        }
    }
    if (std::getline(kit, theirs)) {
        std::cerr << "schema_check: the kit gave more verdicts than the corpus has values\n";
        return 1;
    }
    for (const auto& [key, coder] : reg.coders)
        if (coder.ok_values == 0) {
            const auto [desc, doc, decl] = key;
            reg.errors.push_back(std::string(descriptions()[desc].file) + ": " +
                                 std::string(descriptions()[desc].docs[doc]->decls[decl].name) +
                                 ": no valid value in the corpus");
        }
    for (const std::string& e : reg.errors) std::cerr << e << "\n";
    std::cout << "schema_check: " << n << " values (" << valid << " valid, " << invalid << " invalid, " << refused
              << " not CBOR), " << reg.coders.size() << " coders, " << round_trips << " round trips, " << mismatches
              << " mismatches, " << key_more << " kit paths with an unknown key G1074 leaves off\n";
    return mismatches == 0 && reg.errors.empty() ? 0 : 1;
}

}  // namespace

int main(int argc, char** argv) {
    const std::vector<std::string> a(argv + 1, argv + argc);
    if (a.size() == 4 && a[0] == "gen") return generate(a[1], a[2], a[3]);
    if (a.size() == 3 && a[0] == "check") return check(a[1], a[2]);
    std::cerr << "usage: schema_check gen DESCRIPTION-DIR CORPUS.tsv DESCRIPTIONS.txt\n"
                 "       schema_check check CORPUS.tsv KIT-VERDICTS.txt\n";
    return 2;
}
