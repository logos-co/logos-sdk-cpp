// render.hpp: a description as `<stem>.hpp`, its documents' C++ types, codec and validators
// (stepSDK-plan.md §4.1, §4.3; C2), and for a module binding its export lists.
//
// The C++ mapping is the SDK's own [IMPL]; INTERFACE fixes only the C one, which the C++ includes and
// never redeclares. It follows the C mapping's names, as nimgen does:
// - A named map, tuple or choice, each inline one and each map-valued method half is a type named by
//   its C def's or half's `local_stem`, INTERFACE §2.1's stem after `<c_namespace>_` (`shapes::Tree`,
//   `shapes::Entry_AR_Dir`, `shapes::Reflect_request`); the common document's are its fixed names, as
//   `logos_types.h` has them (`logos::schema_commitment`). Any other named declaration is an alias of
//   its type (`using Leaf = std::string;`). Types live in the C++ namespace of their
//   document's namespace (`lcn.storage_fetch` → `lcn::storage_fetch`), a C++ keyword or `std` gaining
//   a trailing `_`.
// - A map is a struct of its fields in canonical order, named as their C members. A required literal
//   field has no member, an optional one is a `bool` (present); an optional field is a
//   `std::optional`. A tuple is a struct of its items. Lists are `std::vector`; `tstr` is
//   `std::string`; `bstr` is `std::vector<std::uint8_t>`, or `std::array` for an exact size; integers
//   are the fixed-width types; `[]` is `std::tuple<>`.
// - A choice of literals only is an `enum class` of its C arm labels in C discriminant order. Any other
//   choice is a struct holding `std::variant<...> arm` in that order, a literal arm being
//   `std::monostate`, with `kind()` and the enum `<local_stem>_KIND` [IMPL]. Cases are named from
//   their C case's `label`: a word as it is, a label of decimal digits (an indexed choice) as
//   `Arm_<label>`; values are the case's `value`.
// - A reference on a recursive by-value edge (the C mapping's `recursive` members) is a
//   `logos::sdk::Box`. `logos.error_code` (the common description's enum def) is
//   `logos::sdk::ErrorCode`, and the common header checks each of its enumerators against it.
// - Each document's schema is a set of constant tables in `logos::sdk::gen::doc_<c_namespace>`, and
//   each type specializes `logos::sdk::gen::Codec`. Each document's block is guarded by its C
//   namespace and root, as the C header's is, so two headers may carry one document.
// The renderer reads names, it does not make them: a type the description gives no C name is an
// error naming it, and so is any C name that does not have the form above.
#ifndef LOGOS_CPP_GEN_RENDER_HPP
#define LOGOS_CPP_GEN_RENDER_HPP

#include "model.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace lcg {

struct RenderError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

inline const std::set<std::string_view>& cpp_keywords() {
    static const std::set<std::string_view> k = {
        "alignas", "alignof", "and", "and_eq", "asm", "auto", "bitand", "bitor", "bool", "break", "case",
        "catch", "char", "char8_t", "char16_t", "char32_t", "class", "co_await", "co_return", "co_yield",
        "compl", "concept", "const", "const_cast", "consteval", "constexpr", "constinit", "continue",
        "decltype", "default", "delete", "do", "double", "dynamic_cast", "else", "enum", "explicit",
        "export", "extern", "false", "float", "for", "friend", "goto", "if", "inline", "int", "long",
        "mutable", "namespace", "new", "noexcept", "not", "not_eq", "nullptr", "operator", "or", "or_eq",
        "private", "protected", "public", "register", "reinterpret_cast", "requires", "return", "short",
        "signed", "sizeof", "static", "static_assert", "static_cast", "struct", "switch", "template",
        "this", "thread_local", "throw", "true", "try", "typedef", "typeid", "typename", "union",
        "unsigned", "using", "virtual", "void", "volatile", "wchar_t", "while", "xor", "xor_eq",
        // reserved namespace names
        "std", "posix"};
    return k;
}

inline bool is_identifier(std::string_view s) {
    if (s.empty()) return false;
    auto alpha = [](char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_'; };
    if (!alpha(s[0])) return false;
    for (char c : s)
        if (!alpha(c) && !(c >= '0' && c <= '9')) return false;
    return true;
}

inline std::string hex(const Bytes& b) {
    static const char* d = "0123456789abcdef";
    std::string s;
    for (std::uint8_t x : b) {
        s += d[x >> 4];
        s += d[x & 15];
    }
    return s;
}

// A C++ string literal holding exactly `s`'s bytes: printable ASCII as itself, the rest as three-digit
// octal escapes, which never take a following digit.
inline std::string quoted(std::string_view s) {
    std::string out = "\"";
    for (unsigned char c : s) {
        if (c == '"' || c == '\\') {
            out += '\\';
            out += static_cast<char>(c);
        } else if (c >= 0x20 && c < 0x7f && c != '?') {
            out += static_cast<char>(c);
        } else {
            char buf[5];
            std::snprintf(buf, sizeof buf, "\\%03o", c);
            out += buf;
        }
    }
    return out + "\"";
}

inline std::string bytes_init(const Bytes& b) {
    std::string s = "{";
    for (std::size_t i = 0; i < b.size(); ++i) {
        if (i) s += ", ";
        char buf[8];
        std::snprintf(buf, sizeof buf, "0x%02x", b[i]);
        s += buf;
    }
    return s + "}";
}

struct Rendered {
    std::string header_name, header;
    // For a module binding: its export lists, and `<stem>_module.cpp` defining what they list.
    std::optional<std::string> map_name, map, exp_name, exp, module_name, module;
};

class Renderer {
public:
    explicit Renderer(const Description& d, std::string source_name) : d_(d), source_(std::move(source_name)) {}

    Rendered run() {
        index();
        Rendered r;
        r.header_name = header_name();
        r.header = header();
        if (d_.binding) {
            r.map_name = d_.c.stem + ".map";
            r.exp_name = d_.c.stem + ".exp";
            render_exports(r);
            r.module_name = d_.c.stem + "_module.cpp";
            r.module = module_source(r.header_name);
        }
        return r;
    }

    // For tests only: definitions of every hook `<stem>_module.cpp` forwards to, each failing, so a
    // module library links (`-z defs`) before C3 implements them.
    std::string stubs() {
        index();
        if (!d_.binding) throw RenderError("the description binds no module, so it has no hooks");
        std::string b = "// " + d_.c.stem + "_stubs.cpp: generated by logos-cpp-gen stubs from " + source_ +
                        ". Do not edit.\n// For tests: every hook " + d_.c.stem +
                        "_module.cpp forwards to, each failing (logos/sdk/hooks.hpp).\n";
        b += "#include \"" + header_name() + "\"\n#include <logos/sdk/hooks.hpp>\n\n";
        b += "namespace {\nlogos_result_t stub_failure() noexcept {\n"
             "    return logos_result_t{LOGOS_ERR_MODULE, \"not implemented: a C2 test stub\", nullptr, 0};\n}\n"
             "}  // namespace\n\n";
        b += "namespace logos::sdk::hooks {\n\n";
        b += "logos_result_t init(const logos_module_init_input_t*, logos_module_context_t** out_context) noexcept {\n"
             "    if (out_context != nullptr) *out_context = nullptr;\n    return stub_failure();\n}\n";
        b += "logos_result_t apply_configuration(logos_module_context_t*, const std::uint8_t*, std::size_t) noexcept {\n"
             "    return stub_failure();\n}\n";
        b += "void destroy(logos_module_context_t*) noexcept {}\n";
        b += "void free(logos_module_context_t*, void*) noexcept {}\n";
        b += "logos_result_t dispatch(logos_module_context_t*, const char*, const std::uint8_t*, std::size_t, "
             "std::uint8_t**, std::size_t*) noexcept {\n    return stub_failure();\n}\n\n";
        b += "}  // namespace logos::sdk::hooks\n";
        const std::vector<const CMethod*> calls = call_methods();
        if (!calls.empty()) {
            b += "\nnamespace logos::sdk::gen::desc_" + d_.c.stem + "::calls {\n\n";
            for (const CMethod* m : calls)
                b += "logos_result_t " + *m->call + params_text(*m, false) + " noexcept { return stub_failure(); }\n";
            b += "\n}  // namespace logos::sdk::gen::desc_" + d_.c.stem + "::calls\n";
        }
        return b;
    }

private:
    enum class TKind { Struct, Tuple, Choice, Enum, Alias };

    struct TypeInfo {
        TKind kind = TKind::Alias;
        std::string name;  // the C++ name, unqualified
        std::uint32_t doc = 0, node = 0;
        std::string owner;  // the owning declaration
        std::vector<Segment> path;
        const CDef* def = nullptr;
        const Half* half = nullptr;
        std::string kind_name;  // a choice struct's `<local_stem>_KIND`
    };

    using NodeKey = std::pair<std::uint32_t, std::uint32_t>;  // (doc, node)

    const Description& d_;
    std::string source_;
    std::vector<std::uint32_t> docs_;                      // the documents rendered, in emit order
    std::map<NodeKey, TypeInfo> types_;                    // by node
    std::map<std::pair<std::string, std::vector<std::string>>, const CDef*> defs_;  // (owner, path key)
    std::map<std::string, const Half*> halves_;
    std::map<std::pair<std::uint32_t, std::string>, std::uint32_t> decl_index_;  // (doc, name) → index
    std::set<std::pair<std::uint32_t, std::string>> unrendered_;                // common declarations without a C type
    const CDef* error_code_ = nullptr;                                          // the common description's enum def (F7)
    std::map<NodeKey, bool> finite_;  // whether a type's default value is finite (see `find_defaults`)
    // The inline tuples the C layout gives no def: at a map field or a tuple position, each is
    // flattened into the members of the type that holds it, as C flattens it (see `flat_items`).
    std::set<NodeKey> flat_;

    static std::string seg_key(const Segment& s) {
        switch (s.kind) {
            case Segment::Kind::Field: return "f:" + s.field;
            case Segment::Kind::ListElement: return "l";
            case Segment::Kind::TuplePosition: return "t" + std::to_string(s.index);
            case Segment::Kind::ChoiceArm: return "c" + std::to_string(s.index);
        }
        return "";
    }
    static std::vector<std::string> path_key(const std::vector<Segment>& p) {
        std::vector<std::string> k;
        for (const Segment& s : p) k.push_back(seg_key(s));
        return k;
    }
    static std::string path_text(const std::vector<Segment>& p) {
        std::string s;
        for (const Segment& g : p) s += "/" + seg_key(g);
        return s.empty() ? "/" : s;
    }

    bool is_common_description() const {
        return d_.documents.size() == 1 && d_.documents[0].role == "common" && !d_.binding;
    }

    std::string header_name() const {
        // [IMPL] as `lcn-gen describe --common` names the common description `logos_common.lcnbd`
        if (is_common_description()) return "logos_common.hpp";
        return d_.c.stem + ".hpp";
    }

    const Document& doc(std::uint32_t i) const { return d_.documents.at(i); }

    std::string ns_of(const Document& x) const {
        std::string out;
        std::size_t at = 0;
        while (true) {
            const std::size_t dot = x.name_space.find('.', at);
            std::string part = x.name_space.substr(at, dot == std::string::npos ? std::string::npos : dot - at);
            if (!is_identifier(part)) throw RenderError("namespace " + x.name_space + ": component \"" + part + "\" is not an identifier");
            if (cpp_keywords().count(part)) part += "_";
            out += (out.empty() ? "" : "::") + part;
            if (dot == std::string::npos) break;
            at = dot + 1;
        }
        return out;
    }

    std::string tables_ns(std::uint32_t di) const { return "::logos::sdk::gen::doc_" + doc(di).c_namespace; }

    // A C++ type's name: the `local_stem` the description gives its C def or half (F8), as it is.
    static std::string type_name_of(const std::string& local_stem, const std::string& key) {
        if (!is_identifier(local_stem) || cpp_keywords().count(local_stem))
            throw RenderError(key + ": local_stem \"" + local_stem + "\" is not usable as a C++ name");
        return local_stem;
    }

    // --- indexing --------------------------------------------------------------------------------

    void index() {
        for (const CDef& def : d_.c.defs) {
            const std::size_t hash = def.key.find('#');
            const std::string owner = hash == std::string::npos ? def.key : def.key.substr(0, hash);
            if (def.def != "alias" && (hash == std::string::npos) != def.path.empty())
                throw RenderError("C def " + def.key + ": its key and its path disagree");
            defs_[{owner, path_key(def.path)}] = &def;
        }
        for (const Half& h : d_.c.halves) halves_[h.name] = &h;
        for (std::uint32_t di = 0; di < d_.documents.size(); ++di) {
            const Document& x = doc(di);
            for (std::uint32_t i = 0; i < x.declarations.size(); ++i) decl_index_[{di, x.declarations[i].name}] = i;
        }
        order_documents();
        for (std::uint32_t di : docs_) {
            const Document& x = doc(di);
            for (const Declaration& decl : x.declarations) {
                if (!decl.body) continue;
                name_declaration(di, decl);
            }
        }
        find_defaults();
    }

    // [IMPL] A `Box` allocates its value, so a default-constructed type must not reach itself: a
    // choice's default arm (`arm`'s) is its first arm in C discriminant order whose default value is
    // finite, rather than `std::variant`'s first. Least fixed point over the types: a struct or tuple
    // is finite when each required member is, a choice when one arm is.
    bool finite_node(std::uint32_t di, std::uint32_t ni) const {
        const Node& n = doc(di).nodes[ni];
        switch (n.kind) {
            case NodeKind::Primitive:
            case NodeKind::Literal:
            case NodeKind::List: return true;
            case NodeKind::Map:
            case NodeKind::Tuple:
            case NodeKind::Choice: {
                if (flat_.count({di, ni})) return items_finite(di, ni);
                auto it = finite_.find({di, ni});
                return it == finite_.end() || it->second;
            }
            case NodeKind::LocalRef:
            case NodeKind::ImportedRef: {
                const Target tg = target_of(di, n);
                if (tg.common || doc(tg.doc).role == "common") return true;
                const TypeInfo* ti = type_of_target(tg);
                if (ti->kind == TKind::Alias) return finite_node(ti->doc, ti->node);
                return finite_.at({ti->doc, ti->node});
            }
        }
        return true;
    }

    // A flattened tuple's items are members of their own, present when the tuple is absent too.
    bool items_finite(std::uint32_t di, std::uint32_t ni) const {
        for (std::uint32_t i : doc(di).nodes[ni].items)
            if (!finite_node(di, i)) return false;
        return true;
    }

    bool finite_type(const TypeInfo& t) const {
        const Node& n = doc(t.doc).nodes[t.node];
        switch (t.kind) {
            case TKind::Struct:
                for (const Field& f : n.fields)
                    if ((!f.optional || flat_.count({t.doc, f.node})) && !finite_node(t.doc, f.node)) return false;
                return true;
            case TKind::Tuple:
                for (std::uint32_t i : n.items)
                    if (!finite_node(t.doc, i)) return false;
                return true;
            case TKind::Choice:
                for (std::uint32_t i : n.items)
                    if (finite_node(t.doc, i)) return true;
                return false;
            default: return true;
        }
    }

    void find_defaults() {
        for (const auto& [k, t] : types_)
            if (t.kind != TKind::Alias) finite_[k] = t.kind == TKind::Enum;
        for (bool changed = true; changed;) {
            changed = false;
            for (const auto& [k, t] : types_) {
                if (t.kind == TKind::Alias || finite_[k]) continue;
                if (finite_type(t)) {
                    finite_[k] = true;
                    changed = true;
                }
            }
        }
        for (const auto& [k, t] : types_)
            if (t.kind != TKind::Alias && !finite_[k])
                throw RenderError("type " + t.name + " has no finite value to default to");
    }

    // The index in `arm` of a choice's default arm.
    std::size_t default_arm(const TypeInfo& t) const {
        const auto arms = arms_of(t);
        for (std::size_t i = 0; i < arms.size(); ++i)
            if (arms[i].literal || finite_node(t.doc, arms[i].node)) return i;
        throw RenderError("choice " + t.name + " has no finite arm");
    }

    // [IMPL] Every document but an earlier contract (`extends`), each after those it imports from, in
    // the order the C header has them: supporting, then interfaces, then the primary document.
    void order_documents() {
        std::vector<int> state(d_.documents.size(), 0);
        std::vector<std::uint32_t> start;
        for (std::uint32_t i = static_cast<std::uint32_t>(d_.documents.size()); i > 0; --i) start.push_back(i - 1);
        std::function<void(std::uint32_t)> visit;
        visit = [&](std::uint32_t di) {
            if (state[di] == 2) return;
            if (state[di] == 1) throw RenderError("documents import from each other in a cycle at " + doc(di).name_space);
            state[di] = 1;
            for (const Node& n : doc(di).nodes)
                if (n.kind == NodeKind::ImportedRef && !n.common) {
                    if (n.document >= d_.documents.size()) throw RenderError("an imported reference to document " + std::to_string(n.document) + ", which is not listed");
                    visit(n.document);
                }
            state[di] = 2;
            docs_.push_back(di);
        };
        for (std::uint32_t di : start)
            if (doc(di).place != "extends") visit(di);
        for (std::uint32_t di : docs_)
            if (doc(di).place == "extends") throw RenderError("document " + doc(di).name_space + " is an earlier contract another document imports from");
    }

    bool all_literal(const Document& x, const Node& n) const {
        if (n.items.empty()) return false;
        for (std::uint32_t a : n.items)
            if (x.nodes[a].kind != NodeKind::Literal) return false;
        return true;
    }

    void name_declaration(std::uint32_t di, const Declaration& decl) {
        const Document& x = doc(di);
        const Node& n = x.nodes[*decl.body];
        TypeInfo t;
        t.doc = di;
        t.node = *decl.body;
        t.owner = decl.name;
        auto it = defs_.find({decl.name, {}});
        const bool aggregate = n.kind == NodeKind::Map || n.kind == NodeKind::Tuple || n.kind == NodeKind::Choice;
        if (it != defs_.end() && it->second->def == "enum") {
            // F7: `logos.error_code` is the fixed status enum, `logos::sdk::ErrorCode`.
            if (x.role != "common" || decl.name != "logos.error_code" || n.kind != NodeKind::Choice || !all_literal(x, n))
                throw RenderError("C enum def " + it->second->key + ": only the common document's logos.error_code is one");
            if (it->second->doc != di || it->second->cases.size() != n.items.size())
                throw RenderError("C enum def " + it->second->key + ": not one case per arm of its document's declaration");
            error_code_ = it->second;
            unrendered_.insert({di, decl.name});
            return;
        } else if (it != defs_.end()) {
            t.def = it->second;
            if (t.def->doc != di) throw RenderError("C def " + t.def->key + " names document " + std::to_string(t.def->doc));
            t.name = type_name_of(t.def->local_stem, "C def " + t.def->key);
        } else if (auto h = halves_.find(decl.name); h != halves_.end() && aggregate) {
            // A map-valued method half, named by its `local_stem` (F8).
            if (n.kind != NodeKind::Map) throw RenderError("C half " + decl.name + " is not a map");
            if (h->second->doc != di) throw RenderError("C half " + decl.name + " names document " + std::to_string(h->second->doc));
            t.half = h->second;
            t.name = type_name_of(t.half->local_stem, "C half " + decl.name);
        } else if (x.role == "common") {
            // `logos.error_code` is `logos::sdk::ErrorCode`; `logos.schema_request` and
            // `logos.schema_response` have no C declaration, and no C++ type.
            unrendered_.insert({di, decl.name});
            return;
        } else {
            throw RenderError("declaration " + decl.name + " has no C declaration in the description");
        }
        switch (n.kind) {
            case NodeKind::Map: t.kind = TKind::Struct; break;
            case NodeKind::Tuple: t.kind = TKind::Tuple; break;
            case NodeKind::Choice: t.kind = all_literal(x, n) ? TKind::Enum : TKind::Choice; break;
            default: t.kind = TKind::Alias; break;
        }
        if (t.kind == TKind::Choice || t.kind == TKind::Enum) check_choice_def(t, n);
        if (t.kind == TKind::Choice) t.kind_name = t.name + "_KIND";
        types_[{di, t.node}] = t;
        walk_inline(di, decl.name, n, {});
    }

    void check_choice_def(const TypeInfo& t, const Node& n) const {
        if (t.def == nullptr || t.def->def != "choice")
            throw RenderError("choice " + t.owner + path_text(t.path) + " has no C choice def");
        if (t.def->cases.size() != n.items.size())
            throw RenderError("C def " + t.def->key + ": " + std::to_string(t.def->cases.size()) + " cases for " + std::to_string(n.items.size()) + " arms");
        std::vector<bool> value(n.items.size()), arm(n.items.size());
        for (const Case& c : t.def->cases) {
            if (c.value >= n.items.size() || c.arm >= n.items.size() || value[c.value] || arm[c.arm])
                throw RenderError("C def " + t.def->key + ": its cases are not one per arm and value");
            value[c.value] = arm[c.arm] = true;
            if (indexed_label(c.label) != indexed_label(t.def->cases.front().label))
                throw RenderError("C def " + t.def->key + ": some cases are indexed and some are words");
        }
        // An enum's C def has no members; a choice's has one for each arm that is not a literal.
        if (all_literal(doc(t.doc), n) != t.def->members.empty())
            throw RenderError("C def " + t.def->key + ": its members disagree with its arms' literals");
    }

    void walk_inline(std::uint32_t di, const std::string& owner, const Node& n, std::vector<Segment> path) {
        const Document& x = doc(di);
        auto child = [&](std::uint32_t ni, Segment s) {
            std::vector<Segment> p = path;
            p.push_back(std::move(s));
            const Node& c = x.nodes[ni];
            const bool aggregate = c.kind == NodeKind::Map || c.kind == NodeKind::Choice ||
                                   (c.kind == NodeKind::Tuple && !c.items.empty());
            if (aggregate) {
                auto it = defs_.find({owner, path_key(p)});
                if (it == defs_.end() && c.kind == NodeKind::Tuple &&
                    (p.back().kind == Segment::Kind::Field || p.back().kind == Segment::Kind::TuplePosition)) {
                    // [IMPL] C flattens it into the members of the type holding it (`flat_items`).
                    flat_.insert({di, ni});
                    walk_inline(di, owner, c, p);
                    return;
                }
                if (it == defs_.end()) throw RenderError("inline type " + owner + path_text(p) + " has no C def");
                TypeInfo t;
                t.doc = di;
                t.node = ni;
                t.owner = owner;
                t.path = p;
                t.def = it->second;
                if (t.def->def == "enum" || t.def->def == "alias") throw RenderError("C def " + t.def->key + " is not an inline aggregate");
                t.name = type_name_of(t.def->local_stem, "C def " + t.def->key);
                t.kind = c.kind == NodeKind::Map     ? TKind::Struct
                         : c.kind == NodeKind::Tuple ? TKind::Tuple
                         : all_literal(x, c)         ? TKind::Enum
                                                     : TKind::Choice;
                if (t.kind == TKind::Choice || t.kind == TKind::Enum) check_choice_def(t, c);
                if (t.kind == TKind::Choice) t.kind_name = t.name + "_KIND";
                types_[{di, ni}] = t;
            }
            walk_inline(di, owner, c, p);
        };
        switch (n.kind) {
            case NodeKind::Map:
                for (const Field& f : n.fields) child(f.node, Segment{Segment::Kind::Field, f.name, 0});
                break;
            case NodeKind::List: child(n.element, Segment{Segment::Kind::ListElement, "", 0}); break;
            case NodeKind::Tuple:
                for (std::uint32_t i = 0; i < n.items.size(); ++i) child(n.items[i], Segment{Segment::Kind::TuplePosition, "", i});
                break;
            case NodeKind::Choice:
                for (std::uint32_t i = 0; i < n.items.size(); ++i) child(n.items[i], Segment{Segment::Kind::ChoiceArm, "", i});
                break;
            default: break;
        }
    }

    // --- references ----------------------------------------------------------------------------

    struct Target {
        std::uint32_t doc = 0;     // when !common
        bool common = false;
        std::string name;
    };

    Target target_of(std::uint32_t di, const Node& n) const {
        if (n.kind == NodeKind::LocalRef) return Target{di, false, n.target};
        if (n.common) return Target{0, true, n.target};
        return Target{n.document, false, n.target};
    }

    const TypeInfo* type_of_target(const Target& t) const {
        if (t.common) return nullptr;
        auto it = decl_index_.find({t.doc, t.name});
        if (it == decl_index_.end()) throw RenderError("a reference to " + t.name + ", which document " + doc(t.doc).name_space + " does not declare");
        const Declaration& decl = doc(t.doc).declarations[it->second];
        if (!decl.body) throw RenderError("a reference to method " + t.name);
        auto ti = types_.find({t.doc, *decl.body});
        if (ti == types_.end()) {
            if (doc(t.doc).role == "common" && is_common_description()) return nullptr;
            throw RenderError("a reference to " + t.name + ", which has no C++ type");
        }
        return &ti->second;
    }

    // The common declarations a module's types may name, as the common header renders them.
    static std::string common_name(const std::string& name) {
        if (name == "logos.error_code") return "::logos::sdk::ErrorCode";
        if (name.rfind("logos.", 0) != 0) throw RenderError("a common reference to " + name);
        const std::string local = name.substr(6);
        if (local == "schema_request" || local == "schema_response")
            throw RenderError("a reference to " + name + ", which has no C++ type");
        return "::logos::" + local;
    }

    // A common declaration's coder, as the common header names it in `doc_logos::coder`.
    static std::string common_coder(const std::string& name) {
        if (name == "logos.error_code") return "::logos::sdk::gen::Ref<::logos::sdk::ErrorCode>";
        common_name(name);
        return "::logos::sdk::gen::doc_logos::coder::" + name.substr(6);
    }

    std::string qualified(const TypeInfo& t) const { return "::" + ns_of(doc(t.doc)) + "::" + t.name; }

    // --- type and coder expressions ---------------------------------------------------------------

    std::string scalar_type(const Node& n) const {
        const std::string& s = n.scalar;
        if (s == "bool") return "bool";
        if (s == "uint8" || s == "uint16" || s == "uint32" || s == "uint64") return "std::" + s + "_t";
        if (s == "int8" || s == "int16" || s == "int32" || s == "int64") return "std::" + s + "_t";
        if (s == "tstr") return "std::string";
        if (n.sized && n.min == n.max) return "std::array<std::uint8_t, " + std::to_string(n.min) + ">";
        return "std::vector<std::uint8_t>";
    }

    std::string scalar_coder(const Node& n) const {
        const std::string& s = n.scalar;
        if (s == "bool") return "::logos::sdk::gen::Bool";
        if (s[0] == 'u') return "::logos::sdk::gen::Uint<std::" + s + "_t>";
        if (s[0] == 'i') return "::logos::sdk::gen::Int<std::" + s + "_t>";
        if (s == "tstr") return "::logos::sdk::gen::Tstr";
        if (n.sized && n.min == n.max) return "::logos::sdk::gen::BstrN<" + std::to_string(n.min) + ">";
        return "::logos::sdk::gen::Bstr";
    }

    // The C++ type of node `ni` of document `di`.
    std::string type_expr(std::uint32_t di, std::uint32_t ni) const {
        const Document& x = doc(di);
        const Node& n = x.nodes[ni];
        switch (n.kind) {
            case NodeKind::Primitive: return scalar_type(n);
            case NodeKind::Literal: return "std::monostate";
            case NodeKind::Map:
            case NodeKind::Tuple:
            case NodeKind::Choice: {
                auto it = types_.find({di, ni});
                if (it != types_.end()) return qualified(it->second);
                if (n.kind == NodeKind::Tuple && n.items.empty()) return "std::tuple<>";
                throw RenderError("a node of " + x.name_space + " has no C++ type");
            }
            case NodeKind::List: return "std::vector<" + type_expr(di, n.element) + ">";
            case NodeKind::LocalRef:
            case NodeKind::ImportedRef: {
                const Target t = target_of(di, n);
                if (t.common || doc(t.doc).role == "common") return common_name(t.name);
                return qualified(*type_of_target(t));
            }
        }
        return "";
    }

    std::string coder_expr(std::uint32_t di, std::uint32_t ni) const {
        const Document& x = doc(di);
        const Node& n = x.nodes[ni];
        switch (n.kind) {
            case NodeKind::Primitive: return scalar_coder(n);
            case NodeKind::Literal: throw RenderError("a literal has no coder of its own");
            case NodeKind::Map:
            case NodeKind::Tuple:
            case NodeKind::Choice:
                if (n.kind == NodeKind::Tuple && n.items.empty() && !types_.count({di, ni})) return "::logos::sdk::gen::EmptyTuple";
                return "::logos::sdk::gen::Ref<" + type_expr(di, ni) + ">";
            case NodeKind::List: return "::logos::sdk::gen::List<" + coder_expr(di, n.element) + ">";
            case NodeKind::LocalRef:
            case NodeKind::ImportedRef: {
                const Target t = target_of(di, n);
                if (t.common || doc(t.doc).role == "common") return common_coder(t.name);
                const TypeInfo* ti = type_of_target(t);
                if (ti->kind == TKind::Alias && doc(ti->doc).nodes[ti->node].kind == NodeKind::Literal)
                    return tables_ns(ti->doc) + "::coder::" + ti->name;
                if (ti->kind == TKind::Alias) return coder_expr(ti->doc, ti->node);
                return "::logos::sdk::gen::Ref<" + qualified(*ti) + ">";
            }
        }
        return "";
    }

    // --- members ---------------------------------------------------------------------------------

    struct MemberOut {
        std::string name;    // the C++ member; a flattened tuple's presence member, when optional
        std::string type;    // with optional and box applied
        std::string coder;   // the value's coder, box applied
        bool optional = false;
        bool literal = false;  // a literal field or item: written from the table
        bool boxed = false;    // a recursive C member: held in a `Box`
        std::uint32_t node = 0;
        std::string key;       // a map field's name
        // A tuple C flattens (`flat_`): its items, each a member of its own (or a literal, or a
        // tuple flattened again).
        bool flat = false;
        std::vector<MemberOut> items;
    };

    const std::vector<Member>& members_of(const TypeInfo& t) const {
        static const std::vector<Member> none;
        if (t.def) return t.def->members;
        if (t.half) return t.half->members;
        return none;
    }

    // The C member holding the value at `p` (relative to `t`'s own path), or of role `role`.
    const Member* member_at(const TypeInfo& t, const std::vector<Segment>& p, std::string_view role = {}) const {
        for (const Member& m : members_of(t)) {
            if (m.path != p) continue;
            if (role.empty() ? (m.role != "presence" && m.role != "count" && m.role != "len") : m.role == role) return &m;
        }
        return nullptr;
    }

    // A member's value: its type and coder, boxed on a recursive edge (INTERFACE's recursive C
    // member: a reference, or an inline type on the cycle).
    struct Value {
        std::string type, coder;
        bool boxed = false;
    };
    Value value_of(const TypeInfo& t, const Member& cm, std::uint32_t ni) const {
        Value v{type_expr(t.doc, ni), coder_expr(t.doc, ni), cm.recursive};
        if (v.boxed) {
            v.type = "::logos::sdk::Box<" + v.type + ">";
            v.coder = "::logos::sdk::gen::Boxed<" + v.coder + ">";
        }
        return v;
    }

    const Member& member_or_throw(const TypeInfo& t, const std::vector<Segment>& p, const std::string& what) const {
        const Member* cm = member_at(t, p);
        if (!cm) throw RenderError(what + " " + t.owner + path_text(t.path) + path_text(p) + " has no C member");
        return *cm;
    }

    // The items of the flattened tuple `ni` at `p`: C's members at `p` and each tuple position.
    std::vector<MemberOut> flat_items(const TypeInfo& t, const std::vector<Segment>& p, std::uint32_t ni) const {
        const Node& n = doc(t.doc).nodes[ni];
        std::vector<MemberOut> out;
        for (std::uint32_t i = 0; i < n.items.size(); ++i) {
            std::vector<Segment> pi = p;
            pi.push_back(Segment{Segment::Kind::TuplePosition, "", i});
            out.push_back(item_member(t, pi, n.items[i]));
        }
        return out;
    }

    // A tuple's item at `p` (relative to `t`), flattened when C flattens it.
    MemberOut item_member(const TypeInfo& t, const std::vector<Segment>& p, std::uint32_t ni) const {
        MemberOut m;
        m.node = ni;
        if (doc(t.doc).nodes[ni].kind == NodeKind::Literal) {
            m.literal = true;
            return m;
        }
        if (flat_.count({t.doc, ni})) {
            m.flat = true;
            m.items = flat_items(t, p, ni);
            return m;
        }
        const Member& cm = member_or_throw(t, p, "item");
        m.name = cm.name;
        const Value v = value_of(t, cm, ni);
        m.type = v.type;
        m.coder = v.coder;
        m.boxed = v.boxed;
        return m;
    }

    std::vector<MemberOut> map_members(const TypeInfo& t) const {
        const Node& n = doc(t.doc).nodes[t.node];
        std::vector<MemberOut> out;
        for (const Field& f : n.fields) {
            const std::vector<Segment> p{Segment{Segment::Kind::Field, f.name, 0}};
            MemberOut m;
            m.key = f.name;
            m.node = f.node;
            m.optional = f.optional;
            if (doc(t.doc).nodes[f.node].kind == NodeKind::Literal) {
                m.literal = true;
                if (f.optional) {
                    m.name = member_or_throw(t, p, "field").name;
                    m.type = "bool";
                }
                out.push_back(m);
                continue;
            }
            if (flat_.count({t.doc, f.node})) {
                // C's presence member says whether an optional one is there.
                m.flat = true;
                if (f.optional) {
                    const Member* pm = member_at(t, p, "presence");
                    if (!pm) throw RenderError("field " + t.owner + path_text(t.path) + "/" + f.name + " has no C presence member");
                    m.name = pm->name;
                    m.type = "bool";
                }
                m.items = flat_items(t, p, f.node);
                out.push_back(m);
                continue;
            }
            const Member& cm = member_or_throw(t, p, "field");
            m.name = cm.name;
            const Value v = value_of(t, cm, f.node);
            m.type = f.optional ? "std::optional<" + v.type + ">" : v.type;
            m.coder = v.coder;
            m.boxed = v.boxed;
            out.push_back(m);
        }
        return out;
    }

    std::vector<MemberOut> tuple_members(const TypeInfo& t) const { return flat_items(t, {}, t.node); }

    // A choice's arms in C discriminant order: (case, arm node, type, coder).
    struct ArmOut {
        const Case* c = nullptr;
        std::uint32_t node = 0;
        bool literal = false, boxed = false;
        std::string type, coder;
    };

    std::vector<ArmOut> arms_of(const TypeInfo& t) const {
        const Node& n = doc(t.doc).nodes[t.node];
        std::vector<ArmOut> out(n.items.size());
        for (const Case& c : t.def->cases) {
            ArmOut& a = out[c.value];
            a.c = &c;
            a.node = n.items[c.arm];
            a.literal = doc(t.doc).nodes[a.node].kind == NodeKind::Literal;
            if (a.literal) {
                a.type = "std::monostate";
            } else {
                const Member& cm = member_or_throw(t, {Segment{Segment::Kind::ChoiceArm, "", c.arm}}, "arm");
                const Value v = value_of(t, cm, a.node);
                a.type = v.type;
                a.coder = v.coder;
                a.boxed = v.boxed;
            }
        }
        return out;
    }

    // F9: a label of decimal digits is an indexed choice's (`Arm_<label>`); any other is a word,
    // which starts with a letter, and is the case's name as it is.
    static bool indexed_label(const std::string& l) {
        return !l.empty() && std::all_of(l.begin(), l.end(), [](char ch) { return ch >= '0' && ch <= '9'; });
    }

    static std::string label_of(const Case& c) {
        const bool indexed = indexed_label(c.label);
        if (!indexed && (c.label.empty() || !((c.label[0] >= 'A' && c.label[0] <= 'Z') || (c.label[0] >= 'a' && c.label[0] <= 'z'))))
            throw RenderError("C case label \"" + c.label + "\" is neither decimal digits nor a word");
        const std::string l = indexed ? "Arm_" + c.label : c.label;
        if (!is_identifier(l) || cpp_keywords().count(l)) throw RenderError("C case label " + c.label + " is not usable");
        return l;
    }

    // --- emission order --------------------------------------------------------------------------

    // The types of document `di` a member of `t` holds by value, so `t`'s definition needs them first.
    void value_deps(const TypeInfo& t, std::vector<NodeKey>& deps) const {
        auto add_node = [&](std::uint32_t di, std::uint32_t ni, bool boxed) {
            if (boxed) return;
            std::function<void(std::uint32_t, std::uint32_t)> go = [&](std::uint32_t dj, std::uint32_t nj) {
                const Node& n = doc(dj).nodes[nj];
                if (n.kind == NodeKind::Map || n.kind == NodeKind::Tuple || n.kind == NodeKind::Choice) {
                    auto it = types_.find({dj, nj});
                    if (it != types_.end() && it->second.kind != TKind::Enum && dj == t.doc) deps.push_back({dj, nj});
                } else if (n.kind == NodeKind::LocalRef || n.kind == NodeKind::ImportedRef) {
                    const Target tg = target_of(dj, n);
                    if (tg.common) return;
                    const TypeInfo* ti = type_of_target(tg);
                    if (ti->kind == TKind::Alias)
                        go(ti->doc, ti->node);
                    else if (ti->kind != TKind::Enum && ti->doc == t.doc)
                        deps.push_back({ti->doc, ti->node});
                }
                // lists hold their elements on the heap; primitives and literals need nothing
            };
            go(di, ni);
        };
        std::function<void(const MemberOut&)> member = [&](const MemberOut& m) {
            if (m.flat)
                for (const MemberOut& i : m.items) member(i);
            else if (!m.literal)
                add_node(t.doc, m.node, m.boxed);
        };
        switch (t.kind) {
            case TKind::Struct:
                for (const MemberOut& m : map_members(t)) member(m);
                break;
            case TKind::Tuple:
                for (const MemberOut& m : tuple_members(t)) member(m);
                break;
            case TKind::Choice:
                for (const ArmOut& a : arms_of(t))
                    if (!a.literal) add_node(t.doc, a.node, a.boxed);
                break;
            default: break;
        }
    }

    // An alias's dependencies on the aliases of its own document it spells.
    void alias_deps(const TypeInfo& t, std::vector<NodeKey>& deps) const {
        std::function<void(std::uint32_t)> go = [&](std::uint32_t ni) {
            const Node& n = doc(t.doc).nodes[ni];
            if (n.kind == NodeKind::List) {
                go(n.element);
            } else if (n.kind == NodeKind::LocalRef) {
                const TypeInfo* ti = type_of_target(target_of(t.doc, n));
                if (ti->kind == TKind::Alias) deps.push_back({ti->doc, ti->node});
            }
        };
        go(t.node);
    }

    // The aggregates (or aliases) of `di` in an order where each follows what it needs.
    std::vector<const TypeInfo*> ordered(std::uint32_t di, bool aliases) const {
        std::vector<const TypeInfo*> start;
        // The C header's order first (by dependency depth, then key), then the halves by name.
        for (const CDef& def : d_.c.defs) {
            if (def.doc != di) continue;
            for (const auto& [k, t] : types_)
                if (t.def == &def && ((t.kind == TKind::Alias) == aliases) && t.kind != TKind::Enum) start.push_back(&t);
        }
        for (const Half& h : d_.c.halves)
            for (const auto& [k, t] : types_)
                if (t.doc == di && t.half == &h && ((t.kind == TKind::Alias) == aliases)) start.push_back(&t);
        std::vector<const TypeInfo*> out;
        std::map<NodeKey, int> state;
        std::function<void(const TypeInfo*)> visit = [&](const TypeInfo* t) {
            const NodeKey k{t->doc, t->node};
            if (state[k] == 2) return;
            if (state[k] == 1) throw RenderError("type " + t->name + " holds itself by value with no recursive C member");
            state[k] = 1;
            std::vector<NodeKey> deps;
            if (aliases)
                alias_deps(*t, deps);
            else
                value_deps(*t, deps);
            for (const NodeKey& dk : deps) visit(&types_.at(dk));
            state[k] = 2;
            out.push_back(t);
        };
        for (const TypeInfo* t : start) visit(t);
        return out;
    }

    // --- the header ------------------------------------------------------------------------------

    std::string header() const {
        std::string h;
        const std::string guard = "LOGOS_CPP_GEN_" + d_.c.stem + "_HPP";
        h += "// " + header_name() + ": generated by logos-cpp-gen from " + source_ + " (description format version " +
             std::to_string(d_.version) + "). Do not edit.\n";
        h += "// C++ types, codec and validators of its schema documents, over the C headers it names "
             "(stepSDK-plan.md §4.1).\n";
        h += "#ifndef " + guard + "\n#define " + guard + "\n\n";
        for (const std::string& inc : d_.c.headers) h += "#include \"" + inc + "\"\n";
        h += "#include <logos/sdk/codec.hpp>\n";
        if (!is_common_description()) h += "#include <logos/sdk/gen/logos_common.hpp>\n";
        h += "\n#include <array>\n#include <cstdint>\n#include <optional>\n#include <string>\n#include <tuple>\n"
             "#include <utility>\n#include <variant>\n#include <vector>\n\n";
        h += "#if !defined(LOGOS_C_MAPPING_REVISION) || LOGOS_C_MAPPING_REVISION != " +
             std::to_string(d_.context.c_mapping_revision) + "u\n#error \"Incompatible Logos C mapping\"\n#endif\n";
        for (std::uint32_t di : docs_) h += "\n" + document_block(di);
        h += "\n" + description_block();
        h += "\n#endif  // " + guard + "\n";
        return h;
    }

    // The description's documents in its order (an earlier contract's is not rendered: null).
    std::string description_block() const {
        const std::string ns = "logos::sdk::gen::desc_" + d_.c.stem;
        std::string b = "namespace " + ns + " {\n\n";
        b += "inline constexpr std::array<const ::logos::sdk::schema::Document*, " + std::to_string(d_.documents.size()) +
             "> documents{{\n";
        for (std::uint32_t di = 0; di < d_.documents.size(); ++di) {
            const bool rendered = std::find(docs_.begin(), docs_.end(), di) != docs_.end();
            b += "    " + (rendered ? "&" + tables_ns(di) + "::document" : std::string("nullptr")) + ",\n";
        }
        b += "}};\n\n";
        b += "// Each rendered document: its index, its tables, and a visitor of its declarations.\n";
        b += "template <class F>\nvoid for_each_document(F&& f) {\n";
        for (std::uint32_t di = 0; di < d_.documents.size(); ++di) {
            if (std::find(docs_.begin(), docs_.end(), di) == docs_.end()) continue;
            b += "    f(" + std::to_string(di) + "u, " + tables_ns(di) + "::document, [](auto&& g) { " + tables_ns(di) +
                 "::for_each_declaration(g); });\n";
        }
        if (docs_.empty()) b += "    (void)f;\n";
        b += "}\n\n}  // namespace " + ns + "\n";
        const std::vector<const CMethod*> calls = d_.binding ? call_methods() : std::vector<const CMethod*>{};
        if (!calls.empty()) {
            b += "\n// The hook each `_CALL_` function of " + d_.binding->module +
                 " forwards to, under the symbol's name (logos/sdk/hooks.hpp).\n";
            b += "namespace " + ns + "::calls {\n\n";
            for (const CMethod* m : calls) b += "logos_result_t " + *m->call + params_text(*m, true) + " noexcept;\n";
            b += "\n}  // namespace " + ns + "::calls\n";
        }
        return b;
    }

    // --- the module library ------------------------------------------------------------------------

    // The C method of each exported `_CALL_` function, in export order.
    std::vector<const CMethod*> call_methods() const {
        std::vector<const CMethod*> out;
        for (const Symbol& sym : d_.binding->exports) {
            if (sym.kind != "call") continue;
            const CMethod* found = nullptr;
            for (const CMethod& m : d_.c.methods)
                if (m.call && *m.call == sym.name) found = &m;
            if (found == nullptr) throw RenderError("exported call " + sym.name + " has no C method in the description");
            out.push_back(found);
        }
        return out;
    }

    // A C method's parameter list, as its header declares it (`ctype name`, or `ctype (*name)[n]`);
    // unnamed for a stub, which uses none.
    static std::string params_text(const CMethod& m, bool named) {
        if (m.params.empty()) return "(void)";
        std::string s = "(\n";
        for (std::size_t i = 0; i < m.params.size(); ++i) {
            const Param& p = m.params[i];
            if (!is_identifier(p.name)) throw RenderError("C parameter " + p.name + " is not an identifier");
            const std::string name = named ? p.name : "";
            s += "    " + (p.array_size ? p.ctype + " (*" + name + ")[" + std::to_string(*p.array_size) + "]"
                                        : p.ctype + (named ? " " + name : ""));
            s += i + 1 < m.params.size() ? ",\n" : "\n";
        }
        return s + ")";
    }

    static std::string args_text(const CMethod& m) {
        std::string s;
        for (const Param& p : m.params) s += (s.empty() ? "" : ", ") + p.name;
        return s;
    }

    // [SPEC INTERFACE §2.4, §2.6] A module symbol's fixed declaration by its kind: return type,
    // parameters, and the hook it forwards to with its arguments (none for `name` and
    // `call_surface`, which are complete here).
    struct ModuleSymbol {
        std::string ret, params, hook, args;
    };
    static ModuleSymbol module_symbol(const std::string& kind) {
        if (kind == "name") return {"const char*", "(void)", "", ""};
        if (kind == "init")
            return {"logos_result_t", "(\n    const logos_module_init_input_t* input,\n    logos_module_context_t** out_context\n)",
                    "init", "input, out_context"};
        if (kind == "apply_configuration")
            return {"logos_result_t",
                    "(\n    logos_module_context_t* module,\n    const uint8_t* configuration_cbor,\n"
                    "    size_t configuration_cbor_len\n)",
                    "apply_configuration", "module, configuration_cbor, configuration_cbor_len"};
        if (kind == "destroy") return {"void", "(logos_module_context_t* module)", "destroy", "module"};
        if (kind == "call_surface") return {"const uint8_t*", "(size_t* out_len)", "", ""};
        if (kind == "free") return {"void", "(logos_module_context_t* module, void* ptr)", "free", "module, ptr"};
        if (kind == "dispatch")
            return {"logos_result_t",
                    "(\n    logos_module_context_t* module,\n    const char* method,\n    const uint8_t* params_cbor,\n"
                    "    size_t params_len,\n    uint8_t** out_response_cbor,\n    size_t* out_response_len\n)",
                    "dispatch", "module, method, params_cbor, params_len, out_response_cbor, out_response_len"};
        throw RenderError("module symbol kind " + kind + " is not one this renderer knows");
    }

    std::string module_source(const std::string& header) const {
        const Binding& b = *d_.binding;
        std::string s = "// " + d_.c.stem + "_module.cpp: generated by logos-cpp-gen from " + source_ +
                        " (description format version " + std::to_string(d_.version) + "). Do not edit.\n";
        s += "// The symbols module " + b.module +
             " exports and nothing else (INTERFACE §2.4, §2.6; G341), each as its C header\n"
             "// declares it: `_MODULE_name` and `_MODULE_call_surface` from the description, the rest\n"
             "// forwarding to the SDK's `noexcept` hooks (logos/sdk/hooks.hpp).\n";
        s += "#include \"" + header + "\"\n#include <logos/sdk/hooks.hpp>\n\n";
        s += "#include <cstddef>\n#include <cstdint>\n\n";
        s += "#define LOGOS_MODULE_EXPORT __attribute__((visibility(\"default\")))\n\n";
        bool surface = false;
        for (const Symbol& sym : b.exports) surface = surface || sym.kind == "call_surface";
        if (surface) {
            if (!b.call_surface || b.call_surface->empty())
                throw RenderError("module " + b.module + " exports call_surface, and the description carries no descriptor");
            s += "namespace {\n\n// [SPEC INTERFACE §2.6] The call-surface descriptor, as the description carries it.\n";
            s += "constexpr uint8_t call_surface_descriptor[" + std::to_string(b.call_surface->size()) + "] = {";
            for (std::size_t i = 0; i < b.call_surface->size(); ++i) {
                char buf[8];
                std::snprintf(buf, sizeof buf, "0x%02x", (*b.call_surface)[i]);
                s += std::string(i % 16 == 0 ? "\n    " : " ") + buf + ",";
            }
            s += "\n};\n\n}  // namespace\n\n";
        }
        const std::vector<const CMethod*> calls = call_methods();
        std::size_t next_call = 0;
        s += "extern \"C\" {\n";
        for (const Symbol& sym : b.exports) {
            if (!is_identifier(sym.name)) throw RenderError("exported symbol " + sym.name + " is not a C identifier");
            s += "\n";
            if (sym.kind == "call") {
                const CMethod& m = *calls.at(next_call++);
                s += "LOGOS_MODULE_EXPORT logos_result_t " + sym.name + params_text(m, true) + " {\n";
                s += "    return ::logos::sdk::gen::desc_" + d_.c.stem + "::calls::" + sym.name + "(" + args_text(m) + ");\n}\n";
                continue;
            }
            const ModuleSymbol ms = module_symbol(sym.kind);
            s += "LOGOS_MODULE_EXPORT " + ms.ret + " " + sym.name + ms.params + " {\n";
            if (sym.kind == "name") {
                s += "    return " + quoted(b.module) + ";\n";
            } else if (sym.kind == "call_surface") {
                s += "    if (out_len != nullptr) *out_len = sizeof call_surface_descriptor;\n"
                     "    return call_surface_descriptor;\n";
            } else {
                s += "    " + std::string(ms.ret == "void" ? "" : "return ") + "::logos::sdk::hooks::" + ms.hook + "(" + ms.args + ");\n";
            }
            s += "}\n";
        }
        s += "\n}  // extern \"C\"\n\n#undef LOGOS_MODULE_EXPORT\n";
        return s;
    }

    static std::string root_words(const Bytes& r, const std::string& macro) {
        std::string s;
        for (int w = 0; w < 4; ++w) {
            std::uint64_t v = 0;
            for (int i = 0; i < 8; ++i) v = (v << 8) | r[w * 8 + i];
            char buf[32];
            std::snprintf(buf, sizeof buf, "0x%016llxULL", static_cast<unsigned long long>(v));
            s += macro + "_ROOT_" + std::to_string(w) + " " + buf;
            if (w < 3) s += "\n";
        }
        return s;
    }

    std::string document_block(std::uint32_t di) const {
        const Document& x = doc(di);
        const std::string m = "LOGOS_CPP_DOCUMENT_" + x.c_namespace;
        std::string b;
        b += "// " + x.place + " document " + x.name_space + "\n";
        b += "#ifdef " + m + "_DEFINED\n#if ";
        for (int w = 0; w < 4; ++w) {
            std::uint64_t v = 0;
            for (int i = 0; i < 8; ++i) v = (v << 8) | x.root[w * 8 + i];
            char buf[32];
            std::snprintf(buf, sizeof buf, "0x%016llxULL", static_cast<unsigned long long>(v));
            if (w) b += " || \\\n    ";
            b += "!defined(" + m + "_ROOT_" + std::to_string(w) + ") || " + m + "_ROOT_" + std::to_string(w) + " != " + buf;
        }
        b += "\n#error \"Conflicting Logos schema document " + x.name_space + "\"\n#endif\n#else\n";
        b += "#define " + m + "_DEFINED 1\n";
        {
            std::string words = root_words(x.root, m);
            std::size_t at = 0;
            while (at < words.size()) {
                const std::size_t nl = words.find('\n', at);
                b += "#define " + words.substr(at, nl == std::string::npos ? std::string::npos : nl - at) + "\n";
                if (nl == std::string::npos) break;
                at = nl + 1;
            }
        }
        b += "\n" + types_block(di);
        b += "\n" + tables_block(di);
        b += "\n" + codecs_block(di);
        b += "#endif  // " + m + "_DEFINED\n";
        return b;
    }

    std::vector<const TypeInfo*> types_of(std::uint32_t di) const {
        std::vector<const TypeInfo*> out;
        for (const auto& [k, t] : types_)
            if (t.doc == di) out.push_back(&t);
        return out;  // by node index
    }

    std::string types_block(std::uint32_t di) const {
        const Document& x = doc(di);
        // [IMPL; G617] Hidden as the SDK's own namespace is, whatever flags the module passes: the
        // types are the module's own copy, and they hold SDK types.
        std::vector<std::string> parts;
        for (std::size_t at = 0;;) {
            const std::string q = ns_of(x);
            const std::size_t sep = q.find("::", at);
            parts.push_back(q.substr(at, sep == std::string::npos ? std::string::npos : sep - at));
            if (sep == std::string::npos) break;
            at = sep + 2;
        }
        std::string b;
        for (std::size_t i = 0; i < parts.size(); ++i)
            b += "namespace " + parts[i] + (i + 1 == parts.size() ? " LOGOS_SDK_HIDDEN {\n" : " {\n");
        b += "\n";
        const auto all = types_of(di);
        bool any = false;
        for (const TypeInfo* t : all) {
            if (t->kind == TKind::Enum) {
                b += "enum class " + t->name + " : std::uint32_t {\n";
                for (const ArmOut& a : arms_of(*t)) b += "    " + label_of(*a.c) + " = " + std::to_string(a.c->value) + ",\n";
                b += "};\n";
                any = true;
            } else if (t->kind == TKind::Choice) {
                b += "enum class " + t->kind_name + " : std::uint32_t {\n";
                for (const ArmOut& a : arms_of(*t)) b += "    " + label_of(*a.c) + " = " + std::to_string(a.c->value) + ",\n";
                b += "};\n";
                any = true;
            }
        }
        for (const TypeInfo* t : all)
            if (t->kind == TKind::Struct || t->kind == TKind::Tuple || t->kind == TKind::Choice) {
                b += "struct " + t->name + ";\n";
                any = true;
            }
        if (any) b += "\n";
        const auto aliases = ordered(di, true);
        for (const TypeInfo* t : aliases) b += "using " + t->name + " = " + type_expr(di, t->node) + ";\n";
        if (!aliases.empty()) b += "\n";
        for (const TypeInfo* t : ordered(di, false)) b += struct_def(*t) + "\n";
        for (std::size_t i = parts.size(); i > 0; --i) b += "}  // namespace " + parts[i - 1] + "\n";
        return b;
    }

    // [IMPL] Whether a member is value-initialized (`{}`): a scalar, an enum or a fixed-size byte string,
    // which would otherwise be indeterminate. A class-type member is not: it initializes itself, and an
    // initializer would have clang define its destructor while a type it holds (a recursive one's
    // element) is still incomplete.
    bool value_init(const TypeInfo& t, const MemberOut& m) const { return !m.optional && !m.boxed && init_node(t.doc, m.node); }

    bool init_node(std::uint32_t di, std::uint32_t ni) const {
        const Node& n = doc(di).nodes[ni];
        switch (n.kind) {
            case NodeKind::Primitive: return n.scalar != "tstr" && (n.scalar != "bstr" || (n.sized && n.min == n.max));
            case NodeKind::Literal: return true;
            case NodeKind::List: return false;
            case NodeKind::Map:
            case NodeKind::Tuple:
            case NodeKind::Choice: {
                auto it = types_.find({di, ni});
                return it != types_.end() && it->second.kind == TKind::Enum;
            }
            case NodeKind::LocalRef:
            case NodeKind::ImportedRef: {
                const Target tg = target_of(di, n);
                // a common type is complete before any module type, and may be a scalar
                if (tg.common || doc(tg.doc).role == "common") return true;
                const TypeInfo* ti = type_of_target(tg);
                if (ti->kind == TKind::Alias) return init_node(ti->doc, ti->node);
                return ti->kind == TKind::Enum;
            }
        }
        return true;
    }

    std::string struct_def(const TypeInfo& t) const {
        std::string b = "struct " + t.name + " {\n";
        if (t.kind == TKind::Struct || t.kind == TKind::Tuple) {
            std::function<void(const MemberOut&)> member = [&](const MemberOut& m) {
                if (m.flat) {
                    if (m.optional) b += "    bool " + m.name + " = false;\n";
                    for (const MemberOut& i : m.items) member(i);
                    return;
                }
                if (m.literal && !m.optional) return;
                b += "    " + m.type + " " + m.name + (m.literal ? " = false;\n" : value_init(t, m) ? "{};\n" : ";\n");
            };
            for (const MemberOut& m : t.kind == TKind::Struct ? map_members(t) : tuple_members(t)) member(m);
        } else {
            b += "    std::variant<";
            const auto arms = arms_of(t);
            for (std::size_t i = 0; i < arms.size(); ++i) b += (i ? ", " : "") + arms[i].type;
            const std::size_t k = default_arm(t);
            b += k == 0 ? "> arm;\n" : "> arm{std::in_place_index<" + std::to_string(k) + ">};\n";
            b += "    " + t.kind_name + " kind() const noexcept { return static_cast<" + t.kind_name + ">(arm.index()); }\n";
        }
        b += "    friend bool operator==(const " + t.name + "&, const " + t.name + "&) = default;\n";
        b += "};\n";
        return b;
    }

    // --- tables ----------------------------------------------------------------------------------

    std::string lit_init(const Literal& l) const {
        switch (l.scalar) {
            case Literal::Scalar::Bool:
                return std::string("{.kind = ::logos::sdk::cbor::Kind::Bool, .arg = ") + (l.value_bool ? "1" : "0") + "}";
            case Literal::Scalar::Uint64:
                return "{.kind = ::logos::sdk::cbor::Kind::Uint, .arg = " + std::to_string(l.value_unsigned) + "u}";
            case Literal::Scalar::Int64:
                if (l.value_signed >= 0)
                    return "{.kind = ::logos::sdk::cbor::Kind::Uint, .arg = " + std::to_string(l.value_signed) + "u}";
                return "{.kind = ::logos::sdk::cbor::Kind::Nint, .arg = " +
                       std::to_string(static_cast<std::uint64_t>(-(l.value_signed + 1))) + "u}";
            case Literal::Scalar::Tstr:
                return "{.kind = ::logos::sdk::cbor::Kind::Text, .text = " + quoted(l.value_text) + "}";
        }
        return "{}";
    }

    std::string plan_lit_init(const PlanLiteral& l) const {
        switch (l.cbor) {
            case PlanLiteral::Cbor::Bool:
                return std::string("{.kind = ::logos::sdk::cbor::Kind::Bool, .arg = ") + (l.value_bool ? "1" : "0") + "}";
            case PlanLiteral::Cbor::Uint:
                return "{.kind = ::logos::sdk::cbor::Kind::Uint, .arg = " + std::to_string(l.value_unsigned) + "u}";
            case PlanLiteral::Cbor::Nint:
                return "{.kind = ::logos::sdk::cbor::Kind::Nint, .arg = " + std::to_string(l.value_negative) + "u}";
            case PlanLiteral::Cbor::Tstr:
                return "{.kind = ::logos::sdk::cbor::Kind::Text, .text = " + quoted(l.value_text) + "}";
        }
        return "{}";
    }

    static std::string scalar_enum(const std::string& s) {
        static const std::map<std::string, std::string> m = {
            {"bool", "Bool"},   {"uint8", "Uint8"}, {"uint16", "Uint16"}, {"uint32", "Uint32"},
            {"uint64", "Uint64"}, {"int8", "Int8"}, {"int16", "Int16"},   {"int32", "Int32"},
            {"int64", "Int64"}, {"tstr", "Tstr"},   {"bstr", "Bstr"}};
        return "::logos::sdk::schema::Scalar::" + m.at(s);
    }

    // The import slots of `di`: each document its references import from, the common one last.
    struct Imports {
        std::vector<std::uint32_t> docs;
        bool common = false;
        std::uint32_t slot_of(const Node& n) const {
            if (n.common) return static_cast<std::uint32_t>(docs.size());
            for (std::uint32_t i = 0; i < docs.size(); ++i)
                if (docs[i] == n.document) return i;
            return 0;
        }
    };

    Imports imports_of(std::uint32_t di) const {
        Imports im;
        for (const Node& n : doc(di).nodes) {
            if (n.kind != NodeKind::ImportedRef) continue;
            if (n.common)
                im.common = true;
            else if (std::find(im.docs.begin(), im.docs.end(), n.document) == im.docs.end())
                im.docs.push_back(n.document);
        }
        // By C namespace, so a document's tables are the same in every header that carries it.
        std::sort(im.docs.begin(), im.docs.end(),
                  [&](std::uint32_t a, std::uint32_t b) { return doc(a).c_namespace < doc(b).c_namespace; });
        return im;
    }

    std::string tables_block(std::uint32_t di) const {
        const Document& x = doc(di);
        const Imports im = imports_of(di);
        std::string fields, indices, nodes, plans, branches, decls;
        std::uint32_t nf = 0, ni = 0, nb = 0;
        // Plans: each plan's branches are one block, in plan order.
        std::vector<std::uint32_t> branch_first(x.plans.size());
        for (std::uint32_t p = 0; p < x.plans.size(); ++p) {
            branch_first[p] = nb;
            nb += static_cast<std::uint32_t>(x.plans[p].branches.size());
        }
        for (std::uint32_t p = 0; p < x.plans.size(); ++p) {
            const Plan& pl = x.plans[p];
            if (pl.leaf) {
                plans += "    {.leaf = true, .arm = " + std::to_string(pl.arm) + "},\n";
            } else {
                static const char* tests[] = {"MajorType", "ScalarLiteral", "TupleLength", "FieldLiteral"};
                plans += std::string("    {.leaf = false, .test = ::logos::sdk::schema::Test::") + tests[static_cast<int>(pl.test)];
                if (pl.field) plans += ", .field = " + quoted(*pl.field);
                plans += ", .first = " + std::to_string(branch_first[p]) + ", .count = " + std::to_string(pl.branches.size()) + "},\n";
                for (const Branch& br : pl.branches) {
                    static const char* outcomes[] = {"Major", "Literal", "Length", "Absent", "Other", "NotApplicable"};
                    branches += std::string("    {.outcome = ::logos::sdk::schema::Outcome::") + outcomes[static_cast<int>(br.outcome.kind)];
                    if (br.outcome.kind == Outcome::Kind::Major) branches += ", .major = " + std::to_string(br.outcome.major);
                    if (br.outcome.kind == Outcome::Kind::Length) branches += ", .length = " + std::to_string(br.outcome.length) + "u";
                    if (br.outcome.kind == Outcome::Kind::Literal) branches += ", .literal = " + plan_lit_init(br.outcome.literal);
                    if (br.next) branches += ", .next = " + std::to_string(*br.next);
                    branches += "},\n";
                }
            }
        }
        std::uint32_t count = 0;
        for (const Node& n : x.nodes) {
            std::string row = "    {.kind = ::logos::sdk::schema::NodeKind::";
            switch (n.kind) {
                case NodeKind::Primitive:
                    row += "Primitive, .scalar = " + scalar_enum(n.scalar);
                    if (n.sized) row += ", .sized = true, .min = " + std::to_string(n.min) + "u, .max = " + std::to_string(n.max) + "u";
                    break;
                case NodeKind::Literal: row += "Literal, .literal = " + lit_init(n.literal); break;
                case NodeKind::Map: {
                    row += "Map, .first = " + std::to_string(nf) + ", .count = " + std::to_string(n.fields.size()) +
                           ", .order = " + std::to_string(ni);
                    for (const Field& f : n.fields)
                        fields += "    {.name = " + quoted(f.name) + ", .optional = " + (f.optional ? "true" : "false") +
                                  ", .node = " + std::to_string(f.node) + "},\n";
                    nf += static_cast<std::uint32_t>(n.fields.size());
                    for (std::uint32_t o : n.order) indices += "    " + std::to_string(o) + ",\n";
                    ni += static_cast<std::uint32_t>(n.order.size());
                    break;
                }
                case NodeKind::List: row += "List, .child = " + std::to_string(n.element); break;
                case NodeKind::Tuple:
                case NodeKind::Choice:
                    row += std::string(n.kind == NodeKind::Tuple ? "Tuple" : "Choice") + ", .first = " + std::to_string(ni) +
                           ", .count = " + std::to_string(n.items.size());
                    if (n.kind == NodeKind::Choice) row += ", .child = " + std::to_string(n.plan);
                    for (std::uint32_t a : n.items) indices += "    " + std::to_string(a) + ",\n";
                    ni += static_cast<std::uint32_t>(n.items.size());
                    break;
                case NodeKind::LocalRef: {
                    auto it = decl_index_.find({di, n.target});
                    if (it == decl_index_.end()) throw RenderError("a reference to " + n.target + ", which " + x.name_space + " does not declare");
                    row += "LocalRef, .child = " + std::to_string(it->second);
                    break;
                }
                case NodeKind::ImportedRef: {
                    row += "ImportedRef, .child = " + std::to_string(im.slot_of(n)) + ", .target = ";
                    if (n.common) {
                        row += "::logos::sdk::schema::find_decl(::logos::sdk::gen::doc_logos::document, " + quoted(n.target) + ")";
                    } else {
                        auto it = decl_index_.find({n.document, n.target});
                        if (it == decl_index_.end()) throw RenderError("a reference to " + n.target + ", which document " + std::to_string(n.document) + " does not declare");
                        row += std::to_string(it->second);
                    }
                    break;
                }
            }
            nodes += row + "},  // " + std::to_string(count++) + "\n";
        }
        for (const Declaration& decl : x.declarations)
            decls += "    {.name = " + quoted(decl.name) + ", .body = " +
                     (decl.body ? std::to_string(*decl.body) : std::string("::logos::sdk::schema::kNone")) + "},\n";
        auto table = [](const std::string& type, const std::string& name, std::size_t n, const std::string& rows) {
            if (n == 0) return "inline constexpr std::array<" + type + ", 0> " + name + "{};\n";
            return "inline constexpr std::array<" + type + ", " + std::to_string(n) + "> " + name + "{{\n" + rows + "}};\n";
        };
        std::size_t n_indices = 0;
        for (const Node& n : x.nodes)
            n_indices += n.kind == NodeKind::Map ? n.order.size() : (n.kind == NodeKind::Tuple || n.kind == NodeKind::Choice) ? n.items.size() : 0;
        std::string b = "namespace logos::sdk::gen::doc_" + x.c_namespace + " {\n\n";
        b += table("::logos::sdk::schema::Node", "nodes", x.nodes.size(), nodes);
        b += table("::logos::sdk::schema::Field", "fields", nf, fields);
        b += table("std::uint32_t", "indices", n_indices, indices);
        b += table("::logos::sdk::schema::Plan", "plans", x.plans.size(), plans);
        b += table("::logos::sdk::schema::Branch", "branches", nb, branches);
        b += table("::logos::sdk::schema::Decl", "decls", x.declarations.size(), decls);
        std::string imports;
        for (std::uint32_t dj : im.docs) imports += "    &" + tables_ns(dj) + "::document,\n";
        if (im.common) imports += "    &::logos::sdk::gen::doc_logos::document,\n";
        b += table("const ::logos::sdk::schema::Document*", "imports", im.docs.size() + (im.common ? 1 : 0), imports);
        b += "inline constexpr ::logos::sdk::schema::Document document{\n";
        b += "    .name_space = " + quoted(x.name_space) + ",\n";
        b += "    .root = " + bytes_init(x.root) + ",\n";
        b += "    .nodes = nodes,\n    .fields = fields,\n    .indices = indices,\n    .plans = plans,\n"
             "    .branches = branches,\n    .decls = decls,\n    .imports = imports,\n};\n";
        // [IMPL] Each import names the document its references were committed against.
        for (const Node& n : x.nodes)
            if (n.kind == NodeKind::ImportedRef) {
                const std::string at = n.common ? "::logos::sdk::gen::doc_logos::document" : tables_ns(n.document) + "::document";
                b += "static_assert(" + at + ".root == std::array<std::uint8_t, 32>" + bytes_init(n.root) + ", " +
                     quoted("an imported reference to " + n.target + " names another document") + ");\n";
            }
        if (is_common_description())
            b += "static_assert(document.root == std::array<std::uint8_t, 32>" + bytes_init(d_.context.common_root) +
                 ", \"not the pinned common schema\");\n";
        if (error_code_ && error_code_->doc == di) {
            // F7: each enumerator the description lists is allocated in `logos::sdk::ErrorCode` with its
            // value and bare name, and ErrorCode allocates no other.
            b += "\n// logos.error_code is ::logos::sdk::ErrorCode (logos/sdk/abi.hpp).\n";
            for (const Case& c : error_code_->cases) {
                if (!is_identifier(c.name)) throw RenderError("C enum def " + error_code_->key + ": enumerator " + c.name + " is not a C name");
                b += "static_assert(" + c.name + " == " + std::to_string(c.value) + " && ::logos::sdk::is_allocated(" + c.name +
                     ") && ::logos::sdk::name(static_cast<::logos::sdk::ErrorCode>(" + c.name + ")) == " + quoted(c.label) +
                     ", " + quoted(c.name + " is not ErrorCode's") + ");\n";
            }
            b += "static_assert(::logos::sdk::kHighestErrorCode - ::logos::sdk::kLowestErrorCode + 1 == " +
                 std::to_string(error_code_->cases.size()) + ", \"ErrorCode allocates a code logos.error_code does not list\");\n";
        }
        b += "\n// The coder of each declaration this document renders as a C++ type.\nnamespace coder {\n";
        for (const Declaration& decl : x.declarations) {
            if (!decl.body) continue;
            auto it = types_.find({di, *decl.body});
            if (it == types_.end()) continue;
            const TypeInfo& t = it->second;
            if (x.nodes[*decl.body].kind == NodeKind::Literal) {
                // [IMPL] A literal declaration's value is `std::monostate`: its coder writes the literal.
                b += "struct " + t.name + " {\n    using type = " + qualified(t) + ";\n    static constexpr bool scalar = true;\n";
                b += "    static void read(::logos::sdk::gen::DecWork&, const ::logos::sdk::cbor::Value&, type&) {}\n";
                b += "    static void write(::logos::sdk::gen::EncWork& w, const type&) {\n"
                     "        ::logos::sdk::gen::write_literal(w, nodes[" + std::to_string(*decl.body) + "].literal);\n    }\n};\n";
                continue;
            }
            b += "using " + t.name + " = " +
                 (t.kind == TKind::Alias ? coder_expr(di, t.node) : "::logos::sdk::gen::Ref<" + qualified(t) + ">") + ";\n";
        }
        b += "}  // namespace coder\n";
        b += "\n// Each declaration this document renders, with its coder and its index in `decls`.\n";
        b += "template <class F>\nvoid for_each_declaration(F&& f) {\n    (void)f;\n";
        for (std::uint32_t i = 0; i < x.declarations.size(); ++i) {
            const Declaration& decl = x.declarations[i];
            if (!decl.body) continue;
            auto it = types_.find({di, *decl.body});
            if (it == types_.end() || x.nodes[*decl.body].kind == NodeKind::Literal) continue;
            b += "    f.template operator()<coder::" + it->second.name + ">(" + std::to_string(i) + "u);\n";
        }
        b += "}\n\n}  // namespace logos::sdk::gen::doc_" + x.c_namespace + "\n";
        return b;
    }

    // --- codecs ----------------------------------------------------------------------------------

    std::string codecs_block(std::uint32_t di) const {
        const auto all = types_of(di);
        std::string b = "namespace logos::sdk::gen {\n\n";
        const std::string tns = tables_ns(di);
        for (const TypeInfo* t : all) {
            if (t->kind == TKind::Alias) continue;
            const std::string q = qualified(*t);
            b += "template <>\nstruct Codec<" + q + "> {\n";
            b += std::string("    static constexpr bool scalar = ") + (t->kind == TKind::Enum ? "true" : "false") + ";\n";
            b += "    static ::logos::sdk::schema::At at() noexcept { return {&" + tns + "::document, " + std::to_string(t->node) + "}; }\n";
            b += "    static void read(DecWork& w, const ::logos::sdk::cbor::Value& v, " + q + "& x);\n";
            b += "    static void write(EncWork& w, const " + q + "& x);\n};\n\n";
        }
        for (const TypeInfo* t : all) {
            if (t->kind == TKind::Alias) continue;
            b += codec_def(*t, tns);
        }
        b += "}  // namespace logos::sdk::gen\n";
        return b;
    }

    // Reads the items of a tuple (flattened or not), the CBOR array `vexpr`; whether it read any.
    bool read_items(std::string& rd, const std::vector<MemberOut>& items, const std::string& vexpr,
                    const std::string& ind, bool& uses_w) const {
        bool any = false;
        for (std::size_t i = 0; i < items.size(); ++i) {
            const MemberOut& m = items[i];
            const std::string vi = vexpr + ".items()[" + std::to_string(i) + "]";
            if (m.literal) continue;
            if (m.flat) {
                any = read_items(rd, m.items, vi, ind, uses_w) || any;
                continue;
            }
            uses_w = any = true;
            rd += ind + "read_member<" + m.coder + ">(w, " + vi + ", x." + m.name + ");\n";
        }
        return any;
    }

    // Queues the writes of a tuple's items last first (`run` writes them first to last); a flattened
    // tuple's own array head is queued before its items.
    void write_items(std::string& wr, const std::vector<MemberOut>& items, const std::string& tns,
                     const std::string& ind) const {
        for (std::size_t i = items.size(); i > 0; --i) {
            const MemberOut& m = items[i - 1];
            if (m.literal) {
                wr += ind + "write_literal_member(w, " + tns + "::nodes[" + std::to_string(m.node) + "].literal);\n";
            } else if (m.flat) {
                write_items(wr, m.items, tns, ind);
                wr += ind + "write_tuple_member<" + std::to_string(m.items.size()) + ">(w);\n";
            } else {
                wr += ind + "write_member<" + m.coder + ">(w, x." + m.name + ");\n";
            }
        }
    }

    // Whether writing a member reads `x`: not for a required literal, written from the table.
    static bool writes_from_x(const MemberOut& m) {
        if (m.optional) return true;
        if (!m.flat) return !m.literal;
        for (const MemberOut& i : m.items)
            if (writes_from_x(i)) return true;
        return false;
    }

    std::string codec_def(const TypeInfo& t, const std::string& tns) const {
        const std::string q = qualified(t);
        const Node& n = doc(t.doc).nodes[t.node];
        std::string rd = "inline void Codec<" + q + ">::read(DecWork& w, const ::logos::sdk::cbor::Value& v, " + q + "& x) {\n";
        std::string wr = "inline void Codec<" + q + ">::write(EncWork& w, const " + q + "& x) {\n";
        bool uses_w = false, uses_v = false, uses_x = false;
        switch (t.kind) {
            case TKind::Struct: {
                const auto ms = map_members(t);
                std::uint64_t required = 0;
                std::string count;
                for (const MemberOut& m : ms) {
                    if (!m.optional)
                        ++required;
                    else
                        count += "    if (x." + m.name + ") ++n;\n";
                }
                for (const MemberOut& m : ms) {
                    if (m.literal && !m.optional) continue;
                    const std::string key = quoted(m.key);
                    if (m.flat && m.optional) {
                        uses_v = uses_x = true;
                        rd += "    if (const ::logos::sdk::cbor::Value* f = field(v, " + key + ")) {\n        x." + m.name + " = true;\n";
                        read_items(rd, m.items, "(*f)", "        ", uses_w);
                        rd += "    }\n";
                    } else if (m.flat) {
                        if (read_items(rd, m.items, "(*field(v, " + key + "))", "    ", uses_w)) uses_v = uses_x = true;
                    } else if (m.literal) {
                        uses_v = uses_x = true;
                        rd += "    x." + m.name + " = field(v, " + key + ") != nullptr;\n";
                    } else if (m.optional) {
                        uses_v = uses_x = uses_w = true;
                        rd += "    if (const ::logos::sdk::cbor::Value* f = field(v, " + key + ")) read_member<" + m.coder + ">(w, *f, x." + m.name + ".emplace());\n";
                    } else {
                        uses_v = uses_x = uses_w = true;
                        rd += "    read_member<" + m.coder + ">(w, *field(v, " + key + "), x." + m.name + ");\n";
                    }
                }
                wr += "    std::uint64_t n = " + std::to_string(required) + ";\n" + count;
                wr += "    w.w.map(n);\n";
                for (auto it = n.order.rbegin(); it != n.order.rend(); ++it) {
                    const MemberOut& m = ms[*it];
                    const std::string key = quoted(m.key);
                    const std::string lit = tns + "::nodes[" + std::to_string(m.node) + "].literal";
                    if (m.flat) {
                        const std::string head = "write_tuple_field<" + std::to_string(m.items.size()) + ">(w, " + key + ");\n";
                        if (m.optional) {
                            wr += "    if (x." + m.name + ") {\n";
                            write_items(wr, m.items, tns, "        ");
                            wr += "        " + head + "    }\n";
                        } else {
                            write_items(wr, m.items, tns, "    ");
                            wr += "    " + head;
                        }
                    } else if (m.literal && !m.optional)
                        wr += "    write_literal_field(w, " + key + ", " + lit + ");\n";
                    else if (m.literal)
                        wr += "    if (x." + m.name + ") write_literal_field(w, " + key + ", " + lit + ");\n";
                    else if (m.optional)
                        wr += "    if (x." + m.name + ") write_field<" + m.coder + ">(w, " + key + ", *x." + m.name + ");\n";
                    else
                        wr += "    write_field<" + m.coder + ">(w, " + key + ", x." + m.name + ");\n";
                }
                break;
            }
            case TKind::Tuple: {
                const auto ms = tuple_members(t);
                if (read_items(rd, ms, "v", "    ", uses_w)) uses_v = uses_x = true;
                wr += "    w.w.array(" + std::to_string(ms.size()) + ");\n";
                write_items(wr, ms, tns, "    ");
                break;
            }
            case TKind::Choice:
            case TKind::Enum: {
                uses_v = uses_x = true;
                const auto arms = arms_of(t);
                rd += "    switch (::logos::sdk::schema::select(" + tns + "::document, " + std::to_string(n.plan) + ", v)) {\n";
                // by canonical arm
                std::vector<const ArmOut*> by_arm(arms.size());
                for (const ArmOut& a : arms) by_arm[a.c->arm] = &a;
                for (std::size_t i = 0; i < by_arm.size(); ++i) {
                    const ArmOut& a = *by_arm[i];
                    const std::string vi = std::to_string(a.c->value);
                    if (t.kind == TKind::Enum) {
                        rd += "        case " + std::to_string(i) + ": x = " + q + "::" + label_of(*a.c) + "; break;\n";
                    } else if (a.literal) {
                        rd += "        case " + std::to_string(i) + ": x.arm.emplace<" + vi + ">(); break;\n";
                    } else {
                        uses_w = true;
                        rd += "        case " + std::to_string(i) + ": " + a.coder + "::read(w, v, x.arm.emplace<" + vi + ">()); break;\n";
                    }
                }
                rd += "        default: break;\n    }\n";
                wr += std::string("    switch (") + (t.kind == TKind::Enum ? "x" : "x.arm.index()") + ") {\n";
                for (const ArmOut& a : arms) {
                    const std::string vi = std::to_string(a.c->value);
                    const std::string label = t.kind == TKind::Enum ? q + "::" + label_of(*a.c) : vi;
                    if (a.literal)
                        wr += "        case " + label + ": write_literal(w, " + tns + "::nodes[" + std::to_string(a.node) + "].literal); break;\n";
                    else
                        wr += "        case " + label + ": " + a.coder + "::write(w, std::get<" + vi + ">(x.arm)); break;\n";
                }
                wr += "        default: break;\n    }\n";
                break;
            }
            case TKind::Alias: break;
        }
        // Unused parameters are named, so say so.
        std::string rd_unused, wr_unused;
        if (!uses_w) rd_unused += "    (void)w;\n";
        if (!uses_v) rd_unused += "    (void)v;\n";
        if (!uses_x) rd_unused += "    (void)x;\n";
        rd.insert(rd.find('\n') + 1, rd_unused);
        // The writer reads `x` unless every member is a required literal, written from the table.
        bool wr_uses_x = t.kind == TKind::Choice || t.kind == TKind::Enum;
        if (t.kind == TKind::Struct)
            for (const MemberOut& m : map_members(t)) wr_uses_x = wr_uses_x || writes_from_x(m);
        if (t.kind == TKind::Tuple)
            for (const MemberOut& m : tuple_members(t)) wr_uses_x = wr_uses_x || writes_from_x(m);
        if (!wr_uses_x) wr.insert(wr.find('\n') + 1, "    (void)x;\n");
        return rd + "}\n\n" + wr + "}\n\n";
    }

    // --- exports ---------------------------------------------------------------------------------

    void render_exports(Rendered& r) const {
        const Binding& b = *d_.binding;
        std::string map = "/* " + *r.map_name + ": generated by logos-cpp-gen from " + source_ +
                          ". Do not edit.\n   The symbols module " + b.module +
                          " exports and nothing else (INTERFACE §2.4, §2.6; G341). */\n{\n  global:\n";
        std::string exp = "# " + *r.exp_name + ": generated by logos-cpp-gen from " + source_ +
                          ". Do not edit.\n# The symbols module " + b.module +
                          " exports and nothing else (INTERFACE §2.4, §2.6; G341).\n";
        for (const Symbol& s : b.exports) {
            if (!is_identifier(s.name)) throw RenderError("exported symbol " + s.name + " is not a C identifier");
            map += "    " + s.name + ";\n";
            exp += "_" + s.name + "\n";
        }
        map += "  local:\n    *;\n};\n";
        r.map = map;
        r.exp = exp;
    }
};

}  // namespace lcg

#endif  // LOGOS_CPP_GEN_RENDER_HPP
