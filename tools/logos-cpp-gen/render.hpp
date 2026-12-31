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
#include "schema.hpp"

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

// As `bytes_init`, sixteen bytes to a line, each line indented by `indent`.
inline std::string bytes_block(const Bytes& b, const std::string& indent) {
    std::string s = "{";
    for (std::size_t i = 0; i < b.size(); ++i) {
        char buf[8];
        std::snprintf(buf, sizeof buf, "0x%02x", b[i]);
        s += (i % 16 == 0 ? "\n" + indent : std::string(" ")) + buf + (i + 1 < b.size() ? "," : "");
    }
    return s + "}";
}

struct RenderOptions {
    bool confined = false;
    bool async_api = false;
    bool client = false;
};

struct Rendered {
    std::string header_name, header;
    // For a module binding: its export lists, and `<stem>_module.cpp` defining what they list.
    std::optional<std::string> map_name, map, exp_name, exp, module_name, module;
    // When `--client` is requested: `<stem>_client.hpp` typed consumer client over `::logos::sdk::Route`.
    std::optional<std::string> client_name, client;
};

class Renderer {
public:
    // [IMPL] (A429-SC-01) The description's file name goes into the first comment line of every file
    // written, so it holds only [A-Za-z0-9._+-]: a package may name its files as it likes.
    explicit Renderer(const Description& d, std::string source_name, RenderOptions opts = {})
        : d_(d), source_(std::move(source_name)), opts_(opts) {
        bool plain = !source_.empty();
        for (char c : source_)
            plain = plain && ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                              c == '.' || c == '_' || c == '+' || c == '-');
        if (!plain)
            throw RenderError("the description's file name is written into the rendered files' comments, so it "
                              "holds only [A-Za-z0-9._+-]");
    }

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
        if (opts_.client) {
            // [IMPL] Nothing is written then, also none of the files above: so say how to get those.
            if (!has_routable_primary(d_)) throw RenderError("leave --client out here: " + no_contract(d_));
            r.client_name = d_.c.stem + "_client.hpp";
            r.client = client_header(r.header_name);
        }
        return r;
    }

    // Renders `<stem>_client.hpp`: typed consumer client wrapping `::logos::sdk::Route` (C5).
    std::string client_only() {
        index();
        return client_header(header_name());
    }

    // What a host app's bridge (bridge.hpp) needs of the contract that this description's client is for: the names in
    // `<stem>_client.hpp`, and its methods and events in the description's order.
    struct ClientFacts {
        struct Declared {
            std::string name;      // a method's bare name, an event's id
            std::string constant;  // `method_root_<name>`, `event_root_<name>`
            Bytes root;
            bool marked = false;  // one of a method's payloads is
            // A method's: the client's blocking function, its prepared one, and the types of the payloads.
            std::string call, prepare, request, response;
        };
        std::string cls, header;
        Bytes contract;
        std::vector<Declared> methods, events;
    };
    ClientFacts client_facts() {
        index();
        ClientFacts f;
        f.cls = client_class_name();
        f.header = d_.c.stem + "_client.hpp";
        f.contract = primary_document(d_).root;
        for (const SurfaceCall* m : of_primary(d_.surface_methods))
            f.methods.push_back({m->bare, "method_root_" + method_cpp_name(m->bare),
                                 declared_root(m->doc, m->name, "method"),
                                 m->sensitive_request || m->sensitive_response, client_call_name(m->bare),
                                 "prepare_" + method_cpp_name(m->bare), payload_type(m->doc, m->request),
                                 payload_type(m->doc, m->response)});
        for (const SurfaceEmit* ev : of_primary(d_.surface_events))
            f.events.push_back(
                {ev->id, "event_root_" + event_cpp_suffix(*ev), declared_root(ev->doc, ev->id, "event"), false, {}, {}, {}, {}});
        return f;
    }

    // One method of the primary contract as a typed call: what bridge.hpp writes for Runtime Control.
    struct CallFacts {
        std::string bare, fn, request, response;
        bool sensitive_request = false, sensitive_response = false;
    };
    std::vector<CallFacts> call_facts() {
        index();
        std::vector<CallFacts> out;
        for (const SurfaceCall* m : of_primary(d_.surface_methods))
            out.push_back({m->bare, method_cpp_name(m->bare), payload_type(m->doc, m->request),
                           payload_type(m->doc, m->response), m->sensitive_request, m->sensitive_response});
        return out;
    }

    static std::string class_name(const std::string& module) { return pascal_ident(module); }
    static std::string plain_name(const std::string& name) { return escape_cpp(name); }

    // For tests only: a failing author factory `create_<module>`, so `<stem>_module.cpp` links
    // (`-z defs`) without a hand-written module implementation.
    std::string stubs() {
        index();
        if (!d_.binding) throw RenderError("the description binds no module, so it has no hooks");
        std::string b = "// " + d_.c.stem + "_stubs.cpp: generated by logos-cpp-gen stubs from " + source_ +
                        ". Do not edit.\n// For tests: a failing factory for " + d_.c.stem +
                        "_module.cpp.\n";
        b += "#include \"" + header_name() + "\"\n\n";
        b += "namespace logos {\nnamespace module LOGOS_SDK_HIDDEN {\n\n";
        b += "::logos::sdk::Result<std::unique_ptr<" + base_class_name() + ">> " + factory_name() + "(";
        b += "const ::logos::sdk::ModuleInit&";
        if (d_.configuration) b += ", const " + config_root_type() + "&";
        b += ") {\n    return ::logos::sdk::unexpected(::logos::sdk::Failure(::logos::sdk::ErrorCode::Module, "
             "\"not implemented: a test stub\"));\n}\n\n";
        b += "}  // namespace module\n}  // namespace logos\n";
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
    RenderOptions opts_;
    std::vector<std::uint32_t> docs_;                      // the documents rendered, in emit order
    std::optional<std::uint32_t> config_doc_;              // virtual index for d_.configuration->document
    std::map<NodeKey, TypeInfo> types_;                    // by node
    std::map<NodeKey, std::vector<Case>> config_cases_;    // synthetic choice cases for configuration doc
    std::map<std::pair<std::string, std::vector<std::string>>, const CDef*> defs_;  // (owner, path key)
    std::map<std::string, const CDef*> defs_by_key_;
    std::map<std::string, const CDef*> defs_by_ctype_;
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

    const Document& doc(std::uint32_t i) const {
        if (config_doc_ && i == *config_doc_) return d_.configuration->document;
        return d_.documents.at(i);
    }

    static std::string escape_cpp(std::string s) {
        if (cpp_keywords().count(s)) s += "_";
        return s;
    }

    static std::string pascal_ident(const std::string& s) {
        std::string out;
        bool cap = true;
        for (char c : s) {
            if (c == '_' || c == '.' || c == '-') {
                cap = true;
                continue;
            }
            if (cap && c >= 'a' && c <= 'z')
                out += static_cast<char>(c - 'a' + 'A');
            else
                out += c;
            cap = false;
        }
        return out;
    }

    std::string base_class_name() const { return pascal_ident(d_.binding->module) + "Base"; }
    std::string factory_name() const { return "create_" + d_.binding->module_c; }

    static std::string method_cpp_name(const std::string& bare) {
        std::string s;
        for (char c : bare) s += (c == '.' ? '_' : c);
        return escape_cpp(s);
    }

    // [IMPL] A method's call in the client. The class has constants with these two names and with these two
    // prefixes, so a method named as one of them takes a trailing `_`, as a C++ keyword does; `prepare_<name>`,
    // `<name>_async` and `method_root_<name>` keep the name. The class's functions need no such rule: a call
    // is an overload.
    static std::string client_call_name(const std::string& bare) {
        const std::string s = method_cpp_name(bare);
        const bool taken = s == "contract_root" || s == "schema_response" || s.rfind("method_root_", 0) == 0 ||
                           s.rfind("event_root_", 0) == 0;
        return taken ? s + "_" : s;
    }

    std::string config_root_type() const {
        if (!config_doc_) throw RenderError("no configuration document");
        auto it = decl_index_.find({*config_doc_, d_.configuration->root});
        if (it == decl_index_.end()) throw RenderError("configuration root " + d_.configuration->root + " not declared");
        const Declaration& decl = doc(*config_doc_).declarations[it->second];
        if (!decl.body) throw RenderError("configuration root " + d_.configuration->root + " has no body");
        return type_expr(*config_doc_, *decl.body);
    }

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

    void name_config_inline(std::uint32_t di, const std::string& owner, const std::string& stem, const Node& n,
                            std::vector<Segment> path) {
        const Document& x = doc(di);
        auto child = [&](std::uint32_t ni, Segment s, const std::string& suffix) {
            std::vector<Segment> p = path;
            p.push_back(std::move(s));
            const Node& c = x.nodes[ni];
            const std::string next_stem = stem + "_" + suffix;
            const bool aggregate = c.kind == NodeKind::Map || c.kind == NodeKind::Choice ||
                                   (c.kind == NodeKind::Tuple && !c.items.empty());
            if (aggregate) {
                TypeInfo t;
                t.doc = di;
                t.node = ni;
                t.owner = owner;
                t.path = p;
                t.name = escape_cpp(next_stem);
                t.kind = c.kind == NodeKind::Map     ? TKind::Struct
                         : c.kind == NodeKind::Tuple ? TKind::Tuple
                         : all_literal(x, c)         ? TKind::Enum
                                                     : TKind::Choice;
                if (t.kind == TKind::Choice || t.kind == TKind::Enum) {
                    std::vector<Case> cs;
                    for (std::uint32_t i = 0; i < c.items.size(); ++i)
                        cs.push_back(Case{"", std::to_string(i), i, i});
                    config_cases_[{di, ni}] = std::move(cs);
                }
                if (t.kind == TKind::Choice) t.kind_name = t.name + "_KIND";
                types_[{di, ni}] = t;
            }
            name_config_inline(di, owner, next_stem, c, p);
        };
        switch (n.kind) {
            case NodeKind::Map:
                for (const Field& f : n.fields)
                    child(f.node, Segment{Segment::Kind::Field, f.name, 0}, pascal_ident(f.name));
                break;
            case NodeKind::List: child(n.element, Segment{Segment::Kind::ListElement, "", 0}, "LI"); break;
            case NodeKind::Tuple:
                for (std::uint32_t i = 0; i < n.items.size(); ++i)
                    child(n.items[i], Segment{Segment::Kind::TuplePosition, "", i}, "TU" + std::to_string(i));
                break;
            case NodeKind::Choice:
                for (std::uint32_t i = 0; i < n.items.size(); ++i)
                    child(n.items[i], Segment{Segment::Kind::ChoiceArm, "", i}, "AR_" + std::to_string(i));
                break;
            default: break;
        }
    }

    void name_config_declaration(std::uint32_t di, const Declaration& decl) {
        const Document& x = doc(di);
        const Node& n = x.nodes[*decl.body];
        const std::size_t dot = decl.name.rfind('.');
        std::string local = dot == std::string::npos ? decl.name : decl.name.substr(dot + 1);
        if (!local.empty() && local[0] >= 'a' && local[0] <= 'z') local[0] = static_cast<char>(local[0] - 'a' + 'A');
        local = escape_cpp(local);
        TypeInfo t;
        t.doc = di;
        t.node = *decl.body;
        t.owner = decl.name;
        t.name = local;
        switch (n.kind) {
            case NodeKind::Map: t.kind = TKind::Struct; break;
            case NodeKind::Tuple: t.kind = TKind::Tuple; break;
            case NodeKind::Choice: t.kind = all_literal(x, n) ? TKind::Enum : TKind::Choice; break;
            default: t.kind = TKind::Alias; break;
        }
        if (t.kind == TKind::Choice || t.kind == TKind::Enum) {
            std::vector<Case> cs;
            for (std::uint32_t i = 0; i < n.items.size(); ++i) cs.push_back(Case{"", std::to_string(i), i, i});
            config_cases_[{di, t.node}] = std::move(cs);
        }
        if (t.kind == TKind::Choice) t.kind_name = t.name + "_KIND";
        types_[{di, t.node}] = t;
        name_config_inline(di, decl.name, local, n, {});
    }

    void index() {
        for (const CDef& def : d_.c.defs) {
            const std::size_t hash = def.key.find('#');
            const std::string owner = hash == std::string::npos ? def.key : def.key.substr(0, hash);
            if (def.def != "alias" && (hash == std::string::npos) != def.path.empty())
                throw RenderError("C def " + def.key + ": its key and its path disagree");
            defs_[{owner, path_key(def.path)}] = &def;
            defs_by_key_[def.key] = &def;
            if (def.def == "struct" || def.def == "choice") defs_by_ctype_[def.type_name] = &def;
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
        if (d_.configuration) {
            config_doc_ = static_cast<std::uint32_t>(d_.documents.size());
            const Document& x = doc(*config_doc_);
            for (std::uint32_t i = 0; i < x.declarations.size(); ++i)
                decl_index_[{*config_doc_, x.declarations[i].name}] = i;
            for (const Declaration& decl : x.declarations) {
                if (!decl.body) continue;
                name_config_declaration(*config_doc_, decl);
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

    // The coder of node `ni` of document `di`: an alias's is spelled out, so it is the coder of what it names.
    std::string coder_expr(std::uint32_t di, std::uint32_t ni) const {
        std::vector<const TypeInfo*> through;
        return coder_expr(di, ni, through);
    }

    // `through`: the aliases being spelled out. [IMPL] An alias that is a list of itself through aliases
    // alone, `a = [* a]`, has values (the empty list), and the common schema allows it; its coder would
    // be infinite (Fable's sec-a-cpp review §6 b).
    std::string coder_expr(std::uint32_t di, std::uint32_t ni, std::vector<const TypeInfo*>& through) const {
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
            case NodeKind::List: return "::logos::sdk::gen::List<" + coder_expr(di, n.element, through) + ">";
            case NodeKind::LocalRef:
            case NodeKind::ImportedRef: {
                const Target t = target_of(di, n);
                if (t.common || doc(t.doc).role == "common") return common_coder(t.name);
                const TypeInfo* ti = type_of_target(t);
                if (ti->kind == TKind::Alias && doc(ti->doc).nodes[ti->node].kind == NodeKind::Literal)
                    return tables_ns(ti->doc) + "::coder::" + ti->name;
                if (ti->kind == TKind::Alias) {
                    if (const auto again = std::find(through.begin(), through.end(), ti); again != through.end()) {
                        std::string names;
                        for (auto it = again; it != through.end(); ++it)
                            names += (names.empty() ? "" : ", ") + (*it)->owner;
                        throw RenderError("the types " + names + " are a list of themselves through aliases alone: " +
                                          "the renderer cannot write their coder");
                    }
                    through.push_back(ti);
                    std::string c = coder_expr(ti->doc, ti->node, through);
                    through.pop_back();
                    return c;
                }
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
        const bool is_config = config_doc_ && t.doc == *config_doc_;
        for (const Field& f : n.fields) {
            const std::vector<Segment> p{Segment{Segment::Kind::Field, f.name, 0}};
            MemberOut m;
            m.key = f.name;
            m.node = f.node;
            m.optional = f.optional;
            if (doc(t.doc).nodes[f.node].kind == NodeKind::Literal) {
                m.literal = true;
                if (f.optional) {
                    m.name = is_config ? escape_cpp("has_" + f.name) : member_or_throw(t, p, "field").name;
                    m.type = "bool";
                }
                out.push_back(m);
                continue;
            }
            if (is_config) {
                m.name = escape_cpp(f.name);
                const std::string te = type_expr(t.doc, f.node);
                m.type = f.optional ? "std::optional<" + te + ">" : te;
                m.coder = coder_expr(t.doc, f.node);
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

    std::vector<MemberOut> tuple_members(const TypeInfo& t) const {
        if (config_doc_ && t.doc == *config_doc_) {
            const Node& n = doc(t.doc).nodes[t.node];
            std::vector<MemberOut> out;
            for (std::uint32_t i = 0; i < n.items.size(); ++i) {
                MemberOut m;
                m.node = n.items[i];
                if (doc(t.doc).nodes[m.node].kind == NodeKind::Literal) {
                    m.literal = true;
                } else {
                    m.name = "item_" + std::to_string(i);
                    m.type = type_expr(t.doc, m.node);
                    m.coder = coder_expr(t.doc, m.node);
                }
                out.push_back(std::move(m));
            }
            return out;
        }
        return flat_items(t, {}, t.node);
    }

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
        if (config_doc_ && t.doc == *config_doc_) {
            const auto& cs = config_cases_.at({t.doc, t.node});
            for (const Case& c : cs) {
                ArmOut& a = out[c.value];
                a.c = &c;
                a.node = n.items[c.arm];
                a.literal = doc(t.doc).nodes[a.node].kind == NodeKind::Literal;
                if (a.literal) {
                    a.type = "std::monostate";
                } else {
                    a.type = type_expr(t.doc, a.node);
                    a.coder = coder_expr(t.doc, a.node);
                }
            }
            return out;
        }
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
        if (config_doc_ && di == *config_doc_) {
            for (const auto& [k, t] : types_)
                if (t.doc == di && ((t.kind == TKind::Alias) == aliases) && t.kind != TKind::Enum) start.push_back(&t);
        } else {
            // The C header's order first (by dependency depth, then key), then the halves by name.
            for (const CDef& def : d_.c.defs) {
                if (def.doc != di) continue;
                for (const auto& [k, t] : types_)
                    if (t.def == &def && ((t.kind == TKind::Alias) == aliases) && t.kind != TKind::Enum)
                        start.push_back(&t);
            }
            for (const Half& h : d_.c.halves)
                for (const auto& [k, t] : types_)
                    if (t.doc == di && t.half == &h && ((t.kind == TKind::Alias) == aliases)) start.push_back(&t);
        }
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
        h += "// C++ types, codec and validators of its schema documents, over the C headers it names.\n";
        h += "#ifndef " + guard + "\n#define " + guard + "\n\n";
        for (const std::string& inc : d_.c.headers) h += "#include \"" + inc + "\"\n";
        h += "#include <logos/sdk/codec.hpp>\n";
        if (d_.binding) h += "#include <logos/sdk/provider.hpp>\n";
        if (!is_common_description()) h += "#include <logos/sdk/gen/logos_common.hpp>\n";
        h += "\n#include <array>\n#include <cstdint>\n";
        if (d_.binding) h += "#include <memory>\n";
        h += "#include <optional>\n#include <string>\n#include <tuple>\n"
             "#include <utility>\n#include <variant>\n#include <vector>\n\n";
        h += "#if !defined(LOGOS_C_MAPPING_REVISION) || LOGOS_C_MAPPING_REVISION != " +
             std::to_string(d_.context.c_mapping_revision) + "u\n#error \"Incompatible Logos C mapping\"\n#endif\n";
        for (std::uint32_t di : docs_) h += "\n" + document_block(di);
        if (config_doc_) h += "\n" + document_block(*config_doc_);
        h += "\n" + description_block();
        if (d_.binding) h += "\n" + provider_block();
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
        if (d_.binding) {
            b += "inline constexpr bool accepts_admission_reference = " +
                 std::string(d_.binding->accepts_admission_reference ? "true" : "false") + ";\n";
            b += "inline constexpr std::array<std::uint8_t, 32> expected_rc_schema_root" +
                 bytes_init(d_.context.rc_schema_root) + ";\n";
            if (!d_.documents.empty() && d_.documents[0].name_space == "logos.runtime_control") {
                b += "static_assert(expected_rc_schema_root == ::logos::sdk::gen::doc_logos_NS_runtime_control::document.root,\n"
                     "              \"expected Runtime Control schema_root disagrees with logos.runtime_control\");\n";
            }
            b += "\n";
        }
        if (d_.configuration && config_doc_) {
            const Document& cfg_doc = doc(*config_doc_);
            const std::uint32_t ridx = decl_index_.at({*config_doc_, d_.configuration->root});
            const Declaration& rdecl = cfg_doc.declarations[ridx];
            b += "inline constexpr ::logos::sdk::ConfigurationRoots configuration_roots{\n";
            b += "    .schema_root = " + bytes_init(cfg_doc.root) + ",\n";
            b += "    .subtree_root = " + bytes_init(rdecl.subtree) + ",\n";
            b += "};\n";
            b += "inline constexpr ::logos::sdk::schema::At configuration_root{&" + tables_ns(*config_doc_) +
                 "::document, " + std::to_string(*rdecl.body) + "u};\n";
            b += "using ConfigurationType = " + config_root_type() + ";\n\n";
        }
        b += "// Each rendered document: its index, its tables, and a visitor of its declarations.\n";
        b += "template <class F>\nvoid for_each_document(F&& f) {\n";
        for (std::uint32_t di = 0; di < d_.documents.size(); ++di) {
            if (std::find(docs_.begin(), docs_.end(), di) == docs_.end()) continue;
            b += "    f(" + std::to_string(di) + "u, " + tables_ns(di) + "::document, [](auto&& g) { " + tables_ns(di) +
                 "::for_each_declaration(g); });\n";
        }
        if (docs_.empty()) b += "    (void)f;\n";
        b += "}\n\n}  // namespace " + ns + "\n";
        return b;
    }

    // Provider base class and factory declaration (stepSDK-plan.md §4.3; C3).
    std::string provider_block() const {
        const std::string base = base_class_name();
        std::string b = "namespace logos {\nnamespace module LOGOS_SDK_HIDDEN {\n\n";
        b += "class " + base + " {\npublic:\n";
        b += "    virtual ~" + base + "() = default;\n";
        b += "    virtual void destroy() noexcept {}\n";
        if (d_.configuration && d_.configuration->live) {
            b += "    virtual ::logos::sdk::Result<void> apply_configuration(const " + config_root_type() +
                 "& config) = 0;\n";
        }
        for (const SurfaceCall& m : d_.surface_methods) {
            const std::uint32_t req_idx = decl_index_.at({m.doc, m.request});
            const std::uint32_t resp_idx = decl_index_.at({m.doc, m.response});
            const std::string req_t = type_expr(m.doc, *doc(m.doc).declarations[req_idx].body);
            const std::string resp_t = type_expr(m.doc, *doc(m.doc).declarations[resp_idx].body);
            if (opts_.async_api) {
                b += "    virtual ::logos::sdk::Task<::logos::sdk::Result<" + resp_t + ">> " + method_cpp_name(m.bare) +
                     "(::logos::sdk::Invocation inv, " + req_t + " req) = 0;\n";
            } else {
                b += "    virtual ::logos::sdk::Result<" + resp_t + "> " + method_cpp_name(m.bare) +
                     "(::logos::sdk::Invocation& inv, const " + req_t + "& req) = 0;\n";
            }
        }
        for (const SurfaceEmit& ev : d_.surface_events) {
            const std::uint32_t ev_idx = decl_index_.at({ev.doc, ev.id});
            const std::string ev_t = type_expr(ev.doc, *doc(ev.doc).declarations[ev_idx].body);
            b += "    static ::logos::sdk::Result<void> publish(const ::logos::sdk::Services& services, const " +
                 ev_t + "& event) {\n";
            b += "        return services.publish(" + quoted(ev.id) + ", event);\n    }\n";
            if (opts_.async_api) {
                b += "    static ::logos::sdk::PublishAsyncAwaitable publish_async(const ::logos::sdk::Services& services, const " +
                     ev_t + "& event) {\n";
                b += "        return services.publish_async(" + quoted(ev.id) + ", event);\n    }\n";
            }
            b += "    static ::logos::sdk::Result<void> publish_scoped(::logos::sdk::Invocation& inv, const " +
                 ev_t + "& event) {\n";
            b += "        return inv.publish_scoped(" + quoted(ev.id) + ", event);\n    }\n";
        }
        b += "};\n\n";
        b += "::logos::sdk::Result<std::unique_ptr<" + base + ">> " + factory_name() +
             "(const ::logos::sdk::ModuleInit& init";
        if (d_.configuration) b += ", const " + config_root_type() + "& config";
        b += ");\n\n";
        b += "}  // namespace module\n}  // namespace logos\n";
        return b;
    }

    // --- the typed client (`<stem>_client.hpp`; C5) -------------------------------------------------

    // [SPEC RUNTIME l.873-880] [DECISIONS G1416] A client is for one contract, the primary one of its
    // description: the surface's methods and events that this contract defines. A module's surface has its
    // interfaces' too, and a route to the module's contract carries none of them (G1425); an interface has a
    // client of its own, from its own description.
    template <class Entry>
    std::vector<const Entry*> of_primary(const std::vector<Entry>& surface) const {
        std::vector<const Entry*> out;
        for (const Entry& e : surface)
            if (doc(e.doc).place == "primary") out.push_back(&e);
        return out;
    }

    // An event's name in the client (`subscribe_<suffix>`, `event_root_<suffix>`): the one segment below its
    // contract's namespace (INTERFACE §1.5), so no two events of a contract have the same one.
    static std::string event_cpp_suffix(const SurfaceEmit& ev) {
        return method_cpp_name(ev.id.substr(ev.id.rfind('.') + 1));
    }

    const Bytes& declared_root(std::uint32_t di, const std::string& name, const char* kind) const {
        const Declaration& decl = doc(di).declarations[decl_index_.at({di, name})];
        if (decl.kind != kind) throw RenderError(name + " is not a " + kind + " declaration");
        if (decl.subtree.size() != 32) throw RenderError(name + ": a subtree root is 32 bytes");
        return decl.subtree;
    }
    std::string payload_type(std::uint32_t di, const std::string& name) const {
        return type_expr(di, *doc(di).declarations[decl_index_.at({di, name})].body);
    }
    std::string client_class_name() const {
        return pascal_ident(d_.binding ? d_.binding->module : d_.c.stem) + "Client";
    }

    // [SPEC RUNTIME l.3146-3150] The declaration root of each method and event a route selecting the primary
    // contract exposes, which are that contract's own (core's `selectContract`): the schema subtree root the
    // description carries for the declaration, which a route's `access` names. Each follows a comment naming
    // its method or event, and `access` builds one list from them.
    std::string client_access_roots() const {
        std::string b =
            "    // [SPEC RUNTIME §9.3.12] The declaration root of each method and event a route to this contract\n"
            "    // exposes, as the description carries them: what a route's `access` lists name.\n";
        for (const SurfaceCall* m : of_primary(d_.surface_methods))
            b += "    // method `" + m->bare + "`\n    static constexpr std::array<std::uint8_t, 32> method_root_" +
                 method_cpp_name(m->bare) + " = " + bytes_init(declared_root(m->doc, m->name, "method")) + ";\n";
        for (const SurfaceEmit* ev : of_primary(d_.surface_events))
            b += "    // event `" + ev->id + "`\n    static constexpr std::array<std::uint8_t, 32> event_root_" +
                 event_cpp_suffix(*ev) + " = " + bytes_init(declared_root(ev->doc, ev->id, "event")) + ";\n";
        b += "\n    // [SPEC RUNTIME §9.3.12] One `access` list (`methods`, `publish_events` or `subscribe_events`)\n"
             "    // from those roots, in the order a route request requires and without duplicates, e.g.\n"
             "    // `r.access.methods = access({method_root_a, method_root_b});`. Leaving a list out permits every\n"
             "    // declaration of its kind; an empty list permits none.\n"
             "    static std::vector<std::array<std::uint8_t, 32>> access(\n"
             "        std::initializer_list<std::array<std::uint8_t, 32>> roots) {\n"
             "        return ::logos::sdk::access_list(roots);\n    }\n\n";
        return b;
    }

    std::string client_header(const std::string& types_header) const {
        if (!has_routable_primary(d_)) throw RenderError(no_contract(d_));
        const std::string stem = d_.c.stem;
        const std::string guard = "LOGOS_CPP_GEN_" + stem + "_CLIENT_HPP";
        const std::string cls = client_class_name();

        std::string b = "// " + stem + "_client.hpp: generated by logos-cpp-gen from " + source_ +
                        " (description format version 1). Do not edit.\n"
                        "// Typed consumer client over a ::logos::sdk::Route or a ::logos::sdk::RouteLease (logos-sdk-common's\n"
                        "// docs/ROUTE-LEASE.md R9).\n"
                        "#ifndef " + guard + "\n#define " + guard + "\n\n";
        b += "#include \"" + types_header + "\"\n";
        b += "#include <logos/sdk/consumer.hpp>\n\n";
        b += "#include <array>\n#include <cstddef>\n#include <cstdint>\n#include <initializer_list>\n#include <optional>\n"
             "#include <utility>\n#include <vector>\n\n";
        b += "namespace logos {\nnamespace client LOGOS_SDK_HIDDEN {\n\n";
        for (const Document& x : d_.documents)
            if (x.place == "interface")
                b += "// Not here: the interface `" + x.name_space + "`. Its client is rendered from its own description.\n";
        b += "class " + cls + " {\npublic:\n";
        // [SPEC INTERFACE §5.1] What a route that selects the primary contract carries, so that a consumer
        // neither hand-types the root nor builds the schema response itself.
        const Document& primary = primary_document(d_);
        const Bytes response = schema_response(d_);
        b += "    // [SPEC INTERFACE §5.1] The primary contract's root and the `logos.schema_response` that a route\n"
             "    // selecting it carries (RUNTIME `materialize_route`), as logos-sdk-common's `schemaResponse`\n"
             "    // encodes them from this description.\n";
        b += "    static constexpr std::array<std::uint8_t, 32> contract_root = " + bytes_init(primary.root) + ";\n";
        b += "    static constexpr std::array<std::uint8_t, " + std::to_string(response.size()) +
             "> schema_response = " + bytes_block(response, "        ") + ";\n\n";
        b += "    // A request for routes to this contract; `RouteSet::open_route` makes its request key.\n";
        b += "    static ::logos::sdk::RouteRequest route_request(\n"
             "        ::logos::sdk::RouteCardinality cardinality = ::logos::sdk::RouteCardinality::Single) {\n"
             "        ::logos::sdk::RouteRequest r;\n"
             "        r.cardinality = cardinality;\n"
             "        r.contract_root = contract_root;\n"
             "        r.schema_cbor.assign(schema_response.begin(), schema_response.end());\n"
             "        return r;\n    }\n\n";
        b += client_access_roots();
        b += "    " + cls + "() noexcept = default;\n";
        b += "    explicit " + cls + "(::logos::sdk::Route route) noexcept : route_(std::move(route)) {}\n";
        // [ROUTE-LEASE R9] One made from a lease asks it for the handle at each call, and retries as it allows.
        b += "    explicit " + cls + "(::logos::sdk::RouteLease lease) noexcept : route_(std::move(lease)) {}\n\n";
        b += "    // The one handle; empty for a client made from a lease.\n";
        b += "    const ::logos::sdk::Route& route() const noexcept { return route_.route(); }\n";
        b += "    ::logos::sdk::Route& route() noexcept { return route_.route(); }\n";
        b += "    const ::logos::sdk::RouteLease& lease() const noexcept { return route_.lease(); }\n";
        b += "    explicit operator bool() const noexcept { return static_cast<bool>(route_); }\n\n";

        for (const SurfaceCall* call : of_primary(d_.surface_methods)) {
            const SurfaceCall& m = *call;
            const std::uint32_t req_idx = decl_index_.at({m.doc, m.request});
            const std::uint32_t resp_idx = decl_index_.at({m.doc, m.response});
            const std::string req_t = type_expr(m.doc, *doc(m.doc).declarations[req_idx].body);
            const std::string resp_t = type_expr(m.doc, *doc(m.doc).declarations[resp_idx].body);
            const std::string fn = method_cpp_name(m.bare);
            const std::string sreq = m.sensitive_request ? "true" : "false";
            const std::string sresp = m.sensitive_response ? "true" : "false";

            // Blocking call
            b += "    ::logos::sdk::Result<" + resp_t + "> " + client_call_name(m.bare) + "(const " + req_t +
                 "& req) const {\n";
            b += "        return route_.call_typed<" + req_t + ", " + resp_t + ">(" + quoted(m.bare) + ", req, " +
                 sreq + ", " + sresp + ");\n    }\n\n";

            // Coroutine AsyncCall
            b += "    ::logos::sdk::AsyncCall<" + resp_t + "> " + fn + "_async(const " + req_t +
                 "& req, std::optional<std::uint64_t> timeout_ms = std::nullopt) const {\n";
            b += "        return route_.call_async_typed<" + req_t + ", " + resp_t + ">(" + quoted(m.bare) +
                 ", req, timeout_ms, " + sreq + ", " + sresp + ");\n    }\n\n";

            // Prepared callback call
            b += "    template <class OnDone>\n";
            b += "    ::logos::sdk::Result<::logos::sdk::PreparedCall> prepare_" + fn + "(const " + req_t +
                 "& req, std::optional<std::uint64_t> timeout_ms, OnDone&& on_done) const {\n";
            b += "        return route_.prepare_typed<" + req_t + ", " + resp_t + ">(" + quoted(m.bare) +
                 ", req, timeout_ms, std::forward<OnDone>(on_done), " + sreq + ", " + sresp + ");\n    }\n\n";
        }

        for (const SurfaceEmit* event : of_primary(d_.surface_events)) {
            const SurfaceEmit& ev = *event;
            const std::uint32_t ev_idx = decl_index_.at({ev.doc, ev.id});
            const std::string ev_t = type_expr(ev.doc, *doc(ev.doc).declarations[ev_idx].body);
            const std::string sub_fn = "subscribe_" + event_cpp_suffix(ev);
            b += "    template <class OnEvent>\n";
            b += "    ::logos::sdk::Result<::logos::sdk::Subscription> " + sub_fn +
                 "(OnEvent&& on_event, ::logos::sdk::EndCallback on_end = {}, "
                 "std::size_t delivery_bound = ::logos::sdk::kMaxSubscriptionDeliveries) const {\n";
            b += "        return route_.subscribe<" + ev_t + ">(" + quoted(ev.id) +
                 ", std::forward<OnEvent>(on_event), std::move(on_end), false, delivery_bound);\n    }\n\n";
        }

        b += "private:\n    ::logos::sdk::ClientRoute route_;\n};\n\n";
        b += "}  // namespace client\n}  // namespace logos\n\n";
        b += "#endif  // " + guard + "\n";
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

    // A C method's parameter list, as its header declares it (`ctype name`, or `ctype (*name)[n]`).
    static std::string param_decl(const Param& p, bool named) {
        if (!is_identifier(p.name)) throw RenderError("C parameter " + p.name + " is not an identifier");
        const std::string name = named ? p.name : "";
        return p.array_size ? p.ctype + " (*" + name + ")[" + std::to_string(*p.array_size) + "]"
                            : p.ctype + (named ? " " + name : "");
    }

    static std::string params_text(const CMethod& m, bool named) {
        if (m.params.empty()) return "(void)";
        std::string s = "(\n";
        for (std::size_t i = 0; i < m.params.size(); ++i) {
            s += "    " + param_decl(m.params[i], named);
            s += i + 1 < m.params.size() ? ",\n" : "\n";
        }
        return s + ")";
    }

    static std::string strip_ptr(const std::string& ctype) {
        if (ctype.empty() || ctype.back() != '*')
            throw RenderError("expected pointer C output type, got \"" + ctype + "\"");
        return ctype.substr(0, ctype.size() - 1);
    }

    static bool is_common_c_struct(std::string_view ct) {
        return ct == "logos_schema_commitment_t" || ct == "logos_value_commitment_t" ||
               ct == "logos_error_detail_t" || ct == "logos_bstr_size_0_t" || ct == "logos_tuple_size_0_t" ||
               ct == "logos_invalid_params_reason_t" || ct == "logos_invalid_params_path_segment_t" ||
               ct == "logos_invalid_params_detail_t";
    }

    bool is_c_aggregate(const std::string& ct) const {
        return defs_by_ctype_.count(ct) > 0 || is_common_c_struct(ct);
    }

    std::string c_in_fn_name(const std::string& ct) const {
        if (defs_by_ctype_.count(ct)) return "c_in_" + ct;
        return "::logos::sdk::provider::c_in_" + ct;
    }

    std::string c_out_fn_name(const std::string& ct) const {
        if (defs_by_ctype_.count(ct)) return "c_out_" + ct;
        return "::logos::sdk::provider::c_out_" + ct;
    }

    std::uint32_t node_at_path(std::uint32_t di, std::uint32_t ni, const std::vector<Segment>& path) const {
        std::uint32_t cur = ni;
        for (const Segment& seg : path) {
            const Node& n = doc(di).nodes[cur];
            switch (seg.kind) {
                case Segment::Kind::Field: {
                    bool found = false;
                    for (const Field& f : n.fields) {
                        if (f.name == seg.field) {
                            cur = f.node;
                            found = true;
                            break;
                        }
                    }
                    if (!found) throw RenderError("path segment field " + seg.field + " not found");
                    break;
                }
                case Segment::Kind::ListElement: cur = n.element; break;
                case Segment::Kind::TuplePosition:
                case Segment::Kind::ChoiceArm: cur = n.items.at(seg.index); break;
            }
        }
        return cur;
    }

    std::uint32_t def_node(const CDef& def) const {
        const std::size_t hash = def.key.find('#');
        const std::string owner = hash == std::string::npos ? def.key : def.key.substr(0, hash);
        const std::uint32_t decl_i = decl_index_.at({def.doc, owner});
        const std::uint32_t body = *doc(def.doc).declarations[decl_i].body;
        return node_at_path(def.doc, body, def.path);
    }

    struct ResolvedNode {
        std::uint32_t doc = 0;
        std::uint32_t node = 0;
        bool common = false;
        std::string common_target;
    };

    // The node a chain of references ends at. [SPEC COMMITMENT §3.1] [G153] The reader refuses a cycle
    // of references and a reference to anything but a type (read.hpp `check_references`); the limit
    // stops the walk all the same: a chain of more steps than there are declarations comes back to one.
    ResolvedNode resolve_node(std::uint32_t di, std::uint32_t ni) const {
        std::uint32_t d = di, n = ni;
        for (std::size_t steps = 0;; ++steps) {
            const Node& cur = doc(d).nodes[n];
            if (cur.kind != NodeKind::LocalRef && cur.kind != NodeKind::ImportedRef)
                return ResolvedNode{d, n, false, {}};
            if (cur.kind == NodeKind::ImportedRef && cur.common) return ResolvedNode{0, 0, true, cur.target};
            if (steps == decl_index_.size())
                throw RenderError("the references from " + doc(di).name_space + " to " + cur.target +
                                  " form a cycle [G153]");
            if (cur.kind == NodeKind::ImportedRef) d = cur.document;
            const Declaration& decl = doc(d).declarations[decl_index_.at({d, cur.target})];
            if (!decl.body) throw RenderError("the reference to " + cur.target + " names no type");
            n = *decl.body;
        }
    }

    // Finds the member in `ms` matching `p` and `role` (or primary value role if `role` empty).
    static const Member* find_member(const std::vector<Member>& ms, const std::vector<Segment>& p,
                                     std::string_view role = {}, std::size_t* out_idx = nullptr) {
        for (std::size_t i = 0; i < ms.size(); ++i) {
            if (ms[i].path != p) continue;
            const bool match = role.empty()
                                   ? (ms[i].role != "presence" && ms[i].role != "count" && ms[i].role != "len")
                                   : (ms[i].role == role);
            if (match) {
                if (out_idx) *out_idx = i;
                return &ms[i];
            }
        }
        return nullptr;
    }

    // Generates scalar conversion C++ statement (reads C expression `cexpr` into `dst_expr` `cbor::Value`).
    std::string emit_scalar_c_in(std::uint32_t di, std::uint32_t ni, const std::string& cexpr,
                                 const std::string& dst_expr, const std::string& ind) const {
        const ResolvedNode r = resolve_node(di, ni);
        if (r.common) {
            if (r.common_target == "logos.error_code") {
                return ind + "{\n" + ind + "    auto ev = ::logos::sdk::provider::c_in_error_code(" + cexpr + ");\n" +
                       ind + "    if (!ev) return ::logos::sdk::unexpected(std::move(ev).error());\n" + ind + "    " +
                       dst_expr + " = std::move(*ev);\n" + ind + "}\n";
            }
            throw RenderError("unexpected common scalar " + r.common_target);
        }
        const Node& n = doc(r.doc).nodes[r.node];
        if (n.kind == NodeKind::Primitive) {
            const std::string& sc = n.scalar;
            if (sc == "bool") return ind + dst_expr + " = ::logos::sdk::cbor::Value::boolean(" + cexpr + ");\n";
            if (sc[0] == 'u')
                return ind + dst_expr + " = ::logos::sdk::cbor::Value::uint(static_cast<std::uint64_t>(" + cexpr + "));\n";
            if (sc[0] == 'i')
                return ind + dst_expr + " = ::logos::sdk::provider::c_in_signed(static_cast<std::int64_t>(" + cexpr + "));\n";
            if (sc == "tstr") {
                return ind + "{\n" + ind + "    auto tv = ::logos::sdk::provider::c_in_text(" + cexpr + ");\n" + ind +
                       "    if (!tv) return ::logos::sdk::unexpected(std::move(tv).error());\n" + ind + "    " +
                       dst_expr + " = std::move(*tv);\n" + ind + "}\n";
            }
        } else if (n.kind == NodeKind::Literal) {
            switch (n.literal.scalar) {
                case Literal::Scalar::Bool:
                    return ind + dst_expr + " = ::logos::sdk::cbor::Value::boolean(" + cexpr + ");\n";
                case Literal::Scalar::Uint64:
                    return ind + dst_expr + " = ::logos::sdk::cbor::Value::uint(static_cast<std::uint64_t>(" + cexpr + "));\n";
                case Literal::Scalar::Int64:
                    return ind + dst_expr + " = ::logos::sdk::provider::c_in_signed(static_cast<std::int64_t>(" + cexpr + "));\n";
                case Literal::Scalar::Tstr:
                    return ind + "{\n" + ind + "    auto tv = ::logos::sdk::provider::c_in_text(" + cexpr + ");\n" +
                           ind + "    if (!tv) return ::logos::sdk::unexpected(std::move(tv).error());\n" + ind +
                           "    " + dst_expr + " = std::move(*tv);\n" + ind + "}\n";
            }
        }
        throw RenderError("unsupported scalar in c_in for node " + std::to_string(ni));
    }

    // Generates scalar conversion C++ statement (reads checked `cbor::Value` `vexpr` into C lvalue `dst_expr`).
    std::string emit_scalar_c_out(std::uint32_t di, std::uint32_t ni, const std::string& ctype,
                                  const std::string& vexpr, const std::string& dst_expr, const std::string& ind) const {
        const ResolvedNode r = resolve_node(di, ni);
        if (r.common) {
            if (r.common_target == "logos.error_code") {
                return ind + dst_expr + " = static_cast<logos_error_code_t>((" + vexpr + ").arg());\n";
            }
            throw RenderError("unexpected common scalar " + r.common_target);
        }
        const Node& n = doc(r.doc).nodes[r.node];
        if (n.kind == NodeKind::Primitive) {
            const std::string& sc = n.scalar;
            if (sc == "bool") return ind + dst_expr + " = (" + vexpr + ").as_bool();\n";
            if (sc[0] == 'u')
                return ind + dst_expr + " = static_cast<" + ctype + ">((" + vexpr + ").arg());\n";
            if (sc[0] == 'i')
                return ind + dst_expr + " = ::logos::sdk::provider::c_out_signed<" + ctype + ">(" + vexpr + ");\n";
            if (sc == "tstr") {
                return ind + "{\n" + ind + "    auto tv = arena.text((" + vexpr + ").text_view());\n" + ind +
                       "    if (!tv) return ::logos::sdk::unexpected(std::move(tv).error());\n" + ind + "    " +
                       dst_expr + " = *tv;\n" + ind + "}\n";
            }
        } else if (n.kind == NodeKind::Literal) {
            switch (n.literal.scalar) {
                case Literal::Scalar::Bool: return ind + dst_expr + " = (" + vexpr + ").as_bool();\n";
                case Literal::Scalar::Uint64:
                    return ind + dst_expr + " = static_cast<" + ctype + ">((" + vexpr + ").arg());\n";
                case Literal::Scalar::Int64:
                    return ind + dst_expr + " = ::logos::sdk::provider::c_out_signed<" + ctype + ">(" + vexpr + ");\n";
                case Literal::Scalar::Tstr:
                    return ind + "{\n" + ind + "    auto tv = arena.text((" + vexpr + ").text_view());\n" + ind +
                           "    if (!tv) return ::logos::sdk::unexpected(std::move(tv).error());\n" + ind + "    " +
                           dst_expr + " = *tv;\n" + ind + "}\n";
            }
        }
        throw RenderError("unsupported scalar in c_out for node " + std::to_string(ni));
    }

    // Collects all `CDef`s reachable from `start` for `c_in` or `c_out`.
    std::vector<const CDef*> reachable_defs(const std::vector<const CDef*>& seeds) const {
        std::set<const CDef*> seen;
        std::vector<const CDef*> q;
        auto push = [&](const CDef* d) {
            if (d == nullptr || (d->def != "struct" && d->def != "choice")) return;
            if (seen.insert(d).second) q.push_back(d);
        };
        for (const CDef* d : seeds) push(d);
        for (std::size_t i = 0; i < q.size(); ++i) {
            for (const Member& m : q[i]->members) {
                if (m.target) {
                    auto it = defs_by_key_.find(*m.target);
                    if (it != defs_by_key_.end()) push(it->second);
                }
                if (m.list_target) {
                    auto it = defs_by_key_.find(*m.list_target);
                    if (it != defs_by_key_.end()) push(it->second);
                }
                if (auto it = defs_by_ctype_.find(m.ctype); it != defs_by_ctype_.end()) push(it->second);
                if (m.element) {
                    if (auto it = defs_by_ctype_.find(*m.element); it != defs_by_ctype_.end()) push(it->second);
                }
            }
        }
        return q;
    }

    // Emits a Map or Tuple `CInStep` function (shared for `CDef` structs and request `Half`s).
    std::string emit_container_c_in(const std::string& fn_name, const std::string& src_ctype, std::uint32_t di,
                                    std::uint32_t ni, const std::vector<Member>& members,
                                    const std::vector<std::string>& member_names, bool is_half) const {
        const Node& root = doc(di).nodes[ni];
        auto mname = [&](std::size_t idx) -> std::string {
            return is_half ? member_names.at(idx) : members.at(idx).name;
        };

        std::string init_code;
        std::string pc0_code;
        std::vector<std::string> async_cases;
        std::size_t next_pc = 1;

        // Pre-allocate flattened tuple array structure inside `slot_expr` (and depth-check).
        std::function<void(std::uint32_t, const std::string&, std::size_t, const std::string&)> prealloc_flat;
        prealloc_flat = [&](std::uint32_t tni, const std::string& slot_expr, std::size_t depth_delta,
                            const std::string& ind) {
            const Node& tn = doc(di).nodes[tni];
            init_code += ind + "if (auto dd = ::logos::sdk::provider::check_convert_depth(f.depth + " +
                         std::to_string(depth_delta) + "); !dd) return ::logos::sdk::unexpected(std::move(dd).error());\n";
            init_code += ind + slot_expr + " = ::logos::sdk::cbor::Value::array(std::vector<::logos::sdk::cbor::Value>(" +
                         std::to_string(tn.items.size()) + "));\n";
            for (std::uint32_t i = 0; i < tn.items.size(); ++i) {
                if (flat_.count({di, tn.items[i]})) {
                    prealloc_flat(tn.items[i], slot_expr + ".items()[" + std::to_string(i) + "]", depth_delta + 1, ind);
                }
            }
        };

        // Emits conversion of one position `(p, pos_ni)` into `slot_expr`, guarded by optional `guard_expr`.
        std::function<void(const std::vector<Segment>&, std::uint32_t, const std::string&, const std::string&,
                           std::size_t, bool)>
            emit_pos;
        emit_pos = [&](const std::vector<Segment>& p, std::uint32_t pos_ni, const std::string& slot_expr,
                       const std::string& guard_expr, std::size_t depth_delta, bool optional_field) {
            const Node& pn = doc(di).nodes[pos_ni];
            if (pn.kind == NodeKind::Literal && optional_field) {
                // Already handled at init_code (optional literal emits its literal when bool is true).
                return;
            }
            if (flat_.count({di, pos_ni})) {
                for (std::uint32_t i = 0; i < pn.items.size(); ++i) {
                    std::vector<Segment> pi = p;
                    pi.push_back(Segment{Segment::Kind::TuplePosition, "", i});
                    emit_pos(pi, pn.items[i], slot_expr + ".items()[" + std::to_string(i) + "]", guard_expr,
                             depth_delta + 1, false);
                }
                return;
            }
            std::size_t midx = 0;
            const Member* cm = find_member(members, p, {}, &midx);
            if (cm == nullptr) throw RenderError(fn_name + ": missing C member at " + path_text(p));

            const std::string ind0 = guard_expr.empty() ? "    " : "        ";
            auto wrap_pc0 = [&](const std::string& body) {
                if (guard_expr.empty())
                    pc0_code += body;
                else
                    pc0_code += "    if (" + guard_expr + ") {\n" + body + "    }\n";
            };

            if (cm->role == "bytes") {
                std::size_t lidx = 0;
                const Member* lm = find_member(members, p, "len", &lidx);
                if (!lm) throw RenderError(fn_name + ": missing len member at " + path_text(p));
                std::string body = ind0 + "{\n" + ind0 + "    auto bv = ::logos::sdk::provider::c_in_bytes(s." +
                                   mname(midx) + ", s." + mname(lidx) + ");\n" + ind0 +
                                   "    if (!bv) return ::logos::sdk::unexpected(std::move(bv).error());\n" + ind0 +
                                   "    " + slot_expr + " = std::move(*bv);\n" + ind0 + "}\n";
                wrap_pc0(body);
                return;
            }
            if (cm->role == "array") {
                const std::string nstr = std::to_string(*cm->array_size);
                std::string body;
                if (is_half) {
                    body += ind0 + "if (s." + mname(midx) + " == nullptr) return ::logos::sdk::unexpected("
                            "::logos::sdk::Failure(::logos::sdk::ErrorCode::InvalidParams, \"null array pointer\"));\n";
                    body += ind0 + slot_expr + " = ::logos::sdk::cbor::Value::bytes(std::span<const std::uint8_t>(*s." +
                            mname(midx) + ", " + nstr + "));\n";
                } else {
                    body += ind0 + slot_expr + " = ::logos::sdk::cbor::Value::bytes(std::span<const std::uint8_t>(s." +
                            mname(midx) + ", " + nstr + "));\n";
                }
                wrap_pc0(body);
                return;
            }
            if (cm->role == "empty") {
                const ResolvedNode rn = resolve_node(di, pos_ni);
                const bool is_tuple = !rn.common && doc(rn.doc).nodes[rn.node].kind == NodeKind::Tuple;
                wrap_pc0(ind0 + slot_expr +
                         (is_tuple ? " = ::logos::sdk::cbor::Value::array({});\n"
                                   : " = ::logos::sdk::cbor::Value::bytes(std::span<const std::uint8_t>{});\n"));
                return;
            }
            if (cm->role == "list") {
                std::size_t cidx = 0;
                const Member* cntm = find_member(members, p, "count", &cidx);
                if (!cntm) throw RenderError(fn_name + ": missing count member at " + path_text(p));
                const std::string elem_ct = *cm->element;
                if (is_c_aggregate(elem_ct)) {
                    const std::size_t pc_enter = next_pc++;
                    const std::size_t pc_loop = next_pc++;
                    std::string c1 = "        case " + std::to_string(pc_enter) + ": {\n";
                    if (!guard_expr.empty())
                        c1 += "            if (!(" + guard_expr + ")) { f.pc = " + std::to_string(pc_loop + 1) +
                              "; break; }\n";
                    c1 += "            if (auto dd = ::logos::sdk::provider::check_convert_depth(f.depth + " +
                          std::to_string(depth_delta) + "); !dd) return ::logos::sdk::unexpected(std::move(dd).error());\n";
                    c1 += "            auto cnt = ::logos::sdk::provider::c_in_counted(s." + mname(midx) + ", s." +
                          mname(cidx) + ");\n";
                    c1 += "            if (!cnt) return ::logos::sdk::unexpected(std::move(cnt).error());\n";
                    c1 += "            auto* ldst = &(" + slot_expr + ");\n";
                    c1 += "            *ldst = ::logos::sdk::cbor::Value::array(std::vector<::logos::sdk::cbor::Value>(*cnt));\n";
                    c1 += "            f.list_dst = ldst;\n            f.idx = 0;\n            f.count = *cnt;\n";
                    c1 += "            f.pc = " + std::to_string(pc_loop) + ";\n            break;\n        }\n";
                    std::string c2 = "        case " + std::to_string(pc_loop) + ": {\n";
                    c2 += "            if (f.idx < f.count) {\n";
                    c2 += "                const std::size_t i = f.idx++;\n";
                    c2 += "                child = ::logos::sdk::provider::CInFrame{&" + c_in_fn_name(elem_ct) +
                          ", &s." + mname(midx) + "[i], &f.list_dst->items()[i], f.depth + " +
                          std::to_string(depth_delta + 1) + ", 0, 0, 0, nullptr, nullptr};\n";
                    c2 += "                return true;\n            }\n";
                    c2 += "            f.pc = " + std::to_string(pc_loop + 1) + ";\n            break;\n        }\n";
                    async_cases.push_back(std::move(c1));
                    async_cases.push_back(std::move(c2));
                } else {
                    std::string body =
                        ind0 + "{\n" + ind0 + "    if (auto dd = ::logos::sdk::provider::check_convert_depth(f.depth + " +
                        std::to_string(depth_delta) + "); !dd) return ::logos::sdk::unexpected(std::move(dd).error());\n" +
                        ind0 + "    auto cnt = ::logos::sdk::provider::c_in_counted(s." + mname(midx) + ", s." +
                        mname(cidx) + ");\n" + ind0 +
                        "    if (!cnt) return ::logos::sdk::unexpected(std::move(cnt).error());\n" + ind0 +
                        // Filled in place: a refused element's conversion erases the request's tree (`run_c_in`).
                        "    auto& ldst = " + slot_expr + ";\n" + ind0 +
                        "    ldst = ::logos::sdk::cbor::Value::array(std::vector<::logos::sdk::cbor::Value>(*cnt));\n" +
                        ind0 + "    for (std::size_t i = 0; i < *cnt; ++i) {\n" +
                        emit_scalar_c_in(di, pn.element, "s." + mname(midx) + "[i]", "ldst.items()[i]",
                                         ind0 + "        ") +
                        ind0 + "    }\n" + ind0 + "}\n";
                    wrap_pc0(body);
                }
                return;
            }
            // Value role: either aggregate C struct/choice or scalar.
            if (is_c_aggregate(cm->ctype)) {
                const bool is_ptr = cm->recursive || (is_half && cm->by_pointer);
                const std::size_t pc_cur = next_pc++;
                std::string c = "        case " + std::to_string(pc_cur) + ": {\n";
                c += "            f.pc = " + std::to_string(pc_cur + 1) + ";\n";
                if (!guard_expr.empty()) c += "            if (!(" + guard_expr + ")) break;\n";
                if (is_ptr) {
                    c += "            if (s." + mname(midx) + " == nullptr) return ::logos::sdk::unexpected("
                         "::logos::sdk::Failure(::logos::sdk::ErrorCode::InvalidParams, \"null pointer\"));\n";
                    c += "            child = ::logos::sdk::provider::CInFrame{&" + c_in_fn_name(cm->ctype) + ", s." +
                         mname(midx) + ", &(" + slot_expr + "), f.depth + " + std::to_string(depth_delta) +
                         ", 0, 0, 0, nullptr, nullptr};\n";
                } else {
                    c += "            child = ::logos::sdk::provider::CInFrame{&" + c_in_fn_name(cm->ctype) + ", &s." +
                         mname(midx) + ", &(" + slot_expr + "), f.depth + " + std::to_string(depth_delta) +
                         ", 0, 0, 0, nullptr, nullptr};\n";
                }
                c += "            return true;\n        }\n";
                async_cases.push_back(std::move(c));
                return;
            }
            // Scalar
            wrap_pc0(emit_scalar_c_in(di, pos_ni, "s." + mname(midx), slot_expr, ind0));
        };

        if (root.kind == NodeKind::Map) {
            init_code += "    if (auto dd = ::logos::sdk::provider::check_convert_depth(f.depth); !dd) "
                         "return ::logos::sdk::unexpected(std::move(dd).error());\n";
            init_code += "    {\n        std::vector<::logos::sdk::cbor::Entry> es;\n";
            init_code += "        es.reserve(" + std::to_string(root.fields.size()) + ");\n";
            for (const Field& fl : root.fields) {
                const std::vector<Segment> p{Segment{Segment::Kind::Field, fl.name, 0}};
                if (doc(di).nodes[fl.node].kind == NodeKind::Literal && fl.optional) {
                    std::size_t midx = 0;
                    find_member(members, p, {}, &midx);
                    init_code += "        if (s." + mname(midx) + ") es.push_back({::logos::sdk::cbor::Value::text(" +
                                 quoted(fl.name) + "), ::logos::sdk::provider::c_in_literal(" + tables_ns(di) +
                                 "::nodes[" + std::to_string(fl.node) + "].literal)});\n";
                } else if (fl.optional) {
                    std::size_t pidx = 0;
                    const Member* pm = find_member(members, p, "presence", &pidx);
                    if (!pm) throw RenderError(fn_name + ": missing presence for " + fl.name);
                    init_code += "        if (s." + mname(pidx) + ") es.push_back({::logos::sdk::cbor::Value::text(" +
                                 quoted(fl.name) + "), ::logos::sdk::cbor::Value{}});\n";
                } else {
                    init_code += "        es.push_back({::logos::sdk::cbor::Value::text(" + quoted(fl.name) +
                                 "), ::logos::sdk::cbor::Value{}});\n";
                }
            }
            init_code += "        *f.dst = ::logos::sdk::cbor::Value::map(std::move(es));\n    }\n";
            for (const Field& fl : root.fields) {
                const std::vector<Segment> p{Segment{Segment::Kind::Field, fl.name, 0}};
                std::string guard;
                if (fl.optional && doc(di).nodes[fl.node].kind != NodeKind::Literal) {
                    std::size_t pidx = 0;
                    find_member(members, p, "presence", &pidx);
                    guard = "s." + mname(pidx);
                }
                const std::string slot = "(*f.dst->find_mut(" + quoted(fl.name) + "))";
                if (flat_.count({di, fl.node})) {
                    if (!guard.empty()) init_code += "    if (" + guard + ") {\n";
                    prealloc_flat(fl.node, slot, 1, guard.empty() ? "    " : "        ");
                    if (!guard.empty()) init_code += "    }\n";
                }
                emit_pos(p, fl.node, slot, guard, 1, fl.optional);
            }
        } else {
            // Tuple
            init_code += "    if (auto dd = ::logos::sdk::provider::check_convert_depth(f.depth); !dd) "
                         "return ::logos::sdk::unexpected(std::move(dd).error());\n";
            init_code += "    *f.dst = ::logos::sdk::cbor::Value::array(std::vector<::logos::sdk::cbor::Value>(" +
                         std::to_string(root.items.size()) + "));\n";
            for (std::uint32_t i = 0; i < root.items.size(); ++i) {
                const std::vector<Segment> p{Segment{Segment::Kind::TuplePosition, "", i}};
                const std::string slot = "f.dst->items()[" + std::to_string(i) + "]";
                if (flat_.count({di, root.items[i]})) prealloc_flat(root.items[i], slot, 1, "    ");
                emit_pos(p, root.items[i], slot, {}, 1, false);
            }
        }

        const bool has_async = !async_cases.empty();
        std::string fn = "::logos::sdk::Result<bool> " + fn_name +
                         "(::logos::sdk::provider::CInFrame& f, ::logos::sdk::provider::CInFrame&" +
                         (has_async ? " child" : "") + ") {\n";
        const bool uses_s = (root.kind == NodeKind::Map && !root.fields.empty()) ||
                            (root.kind == NodeKind::Tuple && !root.items.empty());
        if (uses_s) fn += "    const auto& s = *static_cast<const " + src_ctype + "*>(f.src);\n";
        if (!has_async) {
            fn += init_code + pc0_code + "    return false;\n}\n\n";
        } else {
            fn += "    for (;;) {\n        switch (f.pc) {\n        case 0: {\n";
            // indent init_code and pc0_code by 8 spaces
            auto reindent = [](const std::string& src) {
                std::string out;
                std::size_t pos = 0;
                while (pos < src.size()) {
                    const std::size_t nl = src.find('\n', pos);
                    out += "        " + src.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos + 1);
                    if (nl == std::string::npos) break;
                    pos = nl + 1;
                }
                return out;
            };
            fn += reindent(init_code) + reindent(pc0_code);
            fn += "            f.pc = 1;\n            break;\n        }\n";
            for (const std::string& c : async_cases) fn += c;
            fn += "        default:\n            return false;\n        }\n    }\n}\n\n";
        }
        return fn;
    }

    // Emits a Map or Tuple `COutStep` function (shared for `CDef` structs and response `Half`s).
    std::string emit_container_c_out(const std::string& fn_name, const std::string& dst_ctype, std::uint32_t di,
                                     std::uint32_t ni, const std::vector<Member>& members,
                                     const std::vector<std::string>& member_names, bool is_half) const {
        const Node& root = doc(di).nodes[ni];
        auto mname = [&](std::size_t idx) -> std::string {
            return is_half ? member_names.at(idx) : members.at(idx).name;
        };

        std::string pc0_code;
        std::vector<std::string> async_cases;
        std::size_t next_pc = 1;
        bool uses_arena = false;

        std::function<void(const std::vector<Segment>&, std::uint32_t, const std::string&, const std::string&,
                           const std::string&, std::size_t, bool)>
            emit_pos;
        emit_pos = [&](const std::vector<Segment>& p, std::uint32_t pos_ni, const std::string& vexpr,
                       const std::string& opt_field_name, const std::string& has_member_name, std::size_t depth_delta,
                       bool optional_field) {
            const Node& pn = doc(di).nodes[pos_ni];
            if (pn.kind == NodeKind::Literal && optional_field) {
                std::size_t midx = 0;
                find_member(members, p, {}, &midx);
                pc0_code += "    d." + mname(midx) + " = (f.v->find(" + quoted(opt_field_name) + ") != nullptr);\n";
                return;
            }
            if (flat_.count({di, pos_ni})) {
                if (optional_field) {
                    pc0_code += "    if (f.v->find(" + quoted(opt_field_name) + ") != nullptr) d." + has_member_name +
                                " = true;\n";
                }
                for (std::uint32_t i = 0; i < pn.items.size(); ++i) {
                    std::vector<Segment> pi = p;
                    pi.push_back(Segment{Segment::Kind::TuplePosition, "", i});
                    emit_pos(pi, pn.items[i], "(" + vexpr + ").items()[" + std::to_string(i) + "]", opt_field_name,
                             has_member_name, depth_delta + 1, false);
                }
                return;
            }
            std::size_t midx = 0;
            const Member* cm = find_member(members, p, {}, &midx);
            if (cm == nullptr) throw RenderError(fn_name + ": missing C member at " + path_text(p));

            const bool guarded_opt = !opt_field_name.empty();
            const std::string ind0 = guarded_opt ? "        " : "    ";
            auto wrap_pc0 = [&](const std::string& body) {
                if (!guarded_opt) {
                    pc0_code += body;
                } else {
                    pc0_code += "    if (const auto* fv = f.v->find(" + quoted(opt_field_name) + "); fv != nullptr) {\n";
                    if (!has_member_name.empty()) pc0_code += "        d." + has_member_name + " = true;\n";
                    pc0_code += body + "    }\n";
                }
            };
            // Inside wrap_pc0, replace `(*f.v->find("opt"))` with `(*fv)` cleanly by passing `v_use`:
            const std::string v_use = guarded_opt ? vexpr : vexpr;

            if (cm->role == "bytes") {
                uses_arena = true;
                std::size_t lidx = 0;
                const Member* lm = find_member(members, p, "len", &lidx);
                if (!lm) throw RenderError(fn_name + ": missing len member at " + path_text(p));
                std::string body = ind0 + "if (auto br = arena.bytes((" + v_use + ").data(), d." + mname(midx) +
                                   ", d." + mname(lidx) + "); !br) return ::logos::sdk::unexpected(std::move(br).error());\n";
                wrap_pc0(body);
                return;
            }
            if (cm->role == "array") {
                const std::string nstr = std::to_string(*cm->array_size);
                wrap_pc0(ind0 + "std::memcpy(d." + mname(midx) + ", (" + v_use + ").data().data(), " + nstr + ");\n");
                return;
            }
            if (cm->role == "empty") {
                wrap_pc0(ind0 + "d." + mname(midx) + " = 0;\n");
                return;
            }
            if (cm->role == "list") {
                uses_arena = true;
                std::size_t cidx = 0;
                const Member* cntm = find_member(members, p, "count", &cidx);
                if (!cntm) throw RenderError(fn_name + ": missing count member at " + path_text(p));
                const std::string elem_ct = *cm->element;
                if (is_c_aggregate(elem_ct)) {
                    const std::size_t pc_enter = next_pc++;
                    const std::size_t pc_loop = next_pc++;
                    std::string c1 = "        case " + std::to_string(pc_enter) + ": {\n";
                    if (guarded_opt) {
                        c1 += "            const auto* fv = f.v->find(" + quoted(opt_field_name) + ");\n";
                        c1 += "            if (fv == nullptr) { f.pc = " + std::to_string(pc_loop + 1) + "; break; }\n";
                        if (!has_member_name.empty()) c1 += "            d." + has_member_name + " = true;\n";
                    }
                    c1 += "            const auto* lv = &(" + v_use + ");\n";
                    c1 += "            const auto& items = lv->items();\n";
                    c1 += "            auto arr = arena.list<" + elem_ct + ">(items.size());\n";
                    c1 += "            if (!arr) return ::logos::sdk::unexpected(std::move(arr).error());\n";
                    c1 += "            d." + mname(midx) + " = *arr;\n";
                    c1 += "            d." + mname(cidx) + " = items.size();\n";
                    c1 += "            f.cur = lv;\n            f.list_ptr = *arr;\n            f.idx = 0;\n";
                    c1 += "            f.count = items.size();\n            f.pc = " + std::to_string(pc_loop) +
                          ";\n            break;\n        }\n";
                    std::string c2 = "        case " + std::to_string(pc_loop) + ": {\n";
                    c2 += "            if (f.idx < f.count) {\n";
                    c2 += "                const std::size_t i = f.idx++;\n";
                    c2 += "                child = ::logos::sdk::provider::COutFrame{&" + c_out_fn_name(elem_ct) +
                          ", &f.cur->items()[i], &static_cast<" + elem_ct + "*>(f.list_ptr)[i], f.depth + " +
                          std::to_string(depth_delta + 1) + ", 0, 0, 0, nullptr, nullptr};\n";
                    c2 += "                return true;\n            }\n";
                    c2 += "            f.pc = " + std::to_string(pc_loop + 1) + ";\n            break;\n        }\n";
                    async_cases.push_back(std::move(c1));
                    async_cases.push_back(std::move(c2));
                } else {
                    std::string body =
                        ind0 + "{\n" + ind0 + "    const auto& items = (" + v_use + ").items();\n" + ind0 +
                        "    auto arr = arena.list<" + elem_ct + ">(items.size());\n" + ind0 +
                        "    if (!arr) return ::logos::sdk::unexpected(std::move(arr).error());\n" + ind0 +
                        "    for (std::size_t i = 0; i < items.size(); ++i) {\n" +
                        emit_scalar_c_out(di, pn.element, elem_ct, "items[i]", "(*arr)[i]", ind0 + "        ") + ind0 +
                        "    }\n" + ind0 + "    d." + mname(midx) + " = *arr;\n" + ind0 + "    d." + mname(cidx) +
                        " = items.size();\n" + ind0 + "}\n";
                    wrap_pc0(body);
                }
                return;
            }
            if (is_c_aggregate(cm->ctype)) {
                const std::size_t pc_cur = next_pc++;
                std::string c = "        case " + std::to_string(pc_cur) + ": {\n";
                c += "            f.pc = " + std::to_string(pc_cur + 1) + ";\n";
                if (guarded_opt) {
                    c += "            const auto* fv = f.v->find(" + quoted(opt_field_name) + ");\n";
                    c += "            if (fv == nullptr) break;\n";
                    if (!has_member_name.empty()) c += "            d." + has_member_name + " = true;\n";
                }
                if (cm->recursive) {
                    uses_arena = true;
                    c += "            auto bp = arena.boxed<" + cm->ctype + ">();\n";
                    c += "            if (!bp) return ::logos::sdk::unexpected(std::move(bp).error());\n";
                    c += "            d." + mname(midx) + " = *bp;\n";
                    c += "            child = ::logos::sdk::provider::COutFrame{&" + c_out_fn_name(cm->ctype) + ", &(" +
                         v_use + "), *bp, f.depth + " + std::to_string(depth_delta) + ", 0, 0, 0, nullptr, nullptr};\n";
                } else {
                    c += "            child = ::logos::sdk::provider::COutFrame{&" + c_out_fn_name(cm->ctype) + ", &(" +
                         v_use + "), &d." + mname(midx) + ", f.depth + " + std::to_string(depth_delta) +
                         ", 0, 0, 0, nullptr, nullptr};\n";
                }
                c += "            return true;\n        }\n";
                async_cases.push_back(std::move(c));
                return;
            }
            // Scalar
            const ResolvedNode rn = resolve_node(di, pos_ni);
            if (!rn.common) {
                const Node& sn = doc(rn.doc).nodes[rn.node];
                if ((sn.kind == NodeKind::Primitive && sn.scalar == "tstr") ||
                    (sn.kind == NodeKind::Literal && sn.literal.scalar == Literal::Scalar::Tstr))
                    uses_arena = true;
            }
            wrap_pc0(emit_scalar_c_out(di, pos_ni, cm->ctype, v_use, "d." + mname(midx), ind0));
        };

        if (root.kind == NodeKind::Map) {
            for (const Field& fl : root.fields) {
                const std::vector<Segment> p{Segment{Segment::Kind::Field, fl.name, 0}};
                std::string opt_name, has_name;
                std::string vexpr;
                if (fl.optional) {
                    opt_name = fl.name;
                    if (doc(di).nodes[fl.node].kind != NodeKind::Literal) {
                        std::size_t pidx = 0;
                        find_member(members, p, "presence", &pidx);
                        has_name = mname(pidx);
                    }
                    vexpr = "(*fv)";
                } else {
                    vexpr = "(*f.v->find(" + quoted(fl.name) + "))";
                }
                emit_pos(p, fl.node, vexpr, opt_name, has_name, 1, fl.optional);
            }
        } else {
            for (std::uint32_t i = 0; i < root.items.size(); ++i) {
                const std::vector<Segment> p{Segment{Segment::Kind::TuplePosition, "", i}};
                emit_pos(p, root.items[i], "f.v->items()[" + std::to_string(i) + "]", {}, {}, 1, false);
            }
        }

        const bool has_async = !async_cases.empty();
        const bool uses_d = !pc0_code.empty() || has_async;
        std::string fn = "::logos::sdk::Result<bool> " + fn_name + "(::logos::sdk::CallArena&" +
                         (uses_arena ? " arena" : "") + ", ::logos::sdk::provider::COutFrame&" +
                         (uses_d ? " f" : "") + ", ::logos::sdk::provider::COutFrame&" +
                         (has_async ? " child" : "") + ") {\n";
        if (uses_d) fn += "    auto& d = *static_cast<" + dst_ctype + "*>(f.dst);\n";
        if (!has_async) {
            fn += pc0_code + "    return false;\n}\n\n";
        } else {
            fn += "    for (;;) {\n        switch (f.pc) {\n        case 0: {\n";
            auto reindent = [](const std::string& src) {
                std::string out;
                std::size_t pos = 0;
                while (pos < src.size()) {
                    const std::size_t nl = src.find('\n', pos);
                    out += "        " + src.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos + 1);
                    if (nl == std::string::npos) break;
                    pos = nl + 1;
                }
                return out;
            };
            fn += reindent(pc0_code);
            fn += "            f.pc = 1;\n            break;\n        }\n";
            for (const std::string& c : async_cases) fn += c;
            fn += "        default:\n            return false;\n        }\n    }\n}\n\n";
        }
        return fn;
    }

    // Emits `c_in_<type_name>` for one `CDef` (struct or choice).
    std::string emit_def_c_in(const CDef& def) const {
        const std::uint32_t di = def.doc;
        const std::uint32_t ni = def_node(def);
        const Node& n = doc(di).nodes[ni];
        const std::string fn_name = "c_in_" + def.type_name;

        if (def.def == "choice") {
            bool has_async = false;
            std::string cases_code;
            for (const Case& c : def.cases) {
                const std::uint32_t arm_ni = n.items[c.arm];
                const Node& arm_n = doc(di).nodes[arm_ni];
                cases_code += "        case " + c.name + ": {\n";
                if (arm_n.kind == NodeKind::Literal) {
                    cases_code += "            *f.dst = ::logos::sdk::provider::c_in_literal(" + tables_ns(di) +
                                  "::nodes[" + std::to_string(arm_ni) + "].literal);\n";
                    cases_code += "            return false;\n";
                } else {
                    const Member* cm = find_member(def.members, {Segment{Segment::Kind::ChoiceArm, "", c.arm}});
                    if (!cm) throw RenderError("choice " + def.key + " missing arm member");
                    if (is_c_aggregate(cm->ctype)) {
                        has_async = true;
                        cases_code += "            f.pc = 1;\n";
                        if (cm->recursive) {
                            cases_code += "            if (s.value." + cm->name +
                                          " == nullptr) return ::logos::sdk::unexpected(::logos::sdk::Failure("
                                          "::logos::sdk::ErrorCode::InvalidParams, \"null recursive pointer\"));\n";
                            cases_code += "            child = ::logos::sdk::provider::CInFrame{&" +
                                          c_in_fn_name(cm->ctype) + ", s.value." + cm->name +
                                          ", f.dst, f.depth, 0, 0, 0, nullptr, nullptr};\n";
                        } else {
                            cases_code += "            child = ::logos::sdk::provider::CInFrame{&" +
                                          c_in_fn_name(cm->ctype) + ", &s.value." + cm->name +
                                          ", f.dst, f.depth, 0, 0, 0, nullptr, nullptr};\n";
                        }
                        cases_code += "            return true;\n";
                    } else {
                        cases_code += emit_scalar_c_in(di, arm_ni, "s.value." + cm->name, "*f.dst", "            ");
                        cases_code += "            return false;\n";
                    }
                }
                cases_code += "        }\n";
            }
            std::string fn = "::logos::sdk::Result<bool> " + fn_name +
                             "(::logos::sdk::provider::CInFrame& f, ::logos::sdk::provider::CInFrame&" +
                             (has_async ? " child" : "") + ") {\n";
            if (has_async) fn += "    if (f.pc != 0) return false;\n";
            fn += "    const auto& s = *static_cast<const " + def.type_name + "*>(f.src);\n";
            fn += "    switch (s.kind) {\n" + cases_code;
            fn += "        default: return ::logos::sdk::unexpected(::logos::sdk::Failure("
                  "::logos::sdk::ErrorCode::InvalidParams, \"invalid choice discriminant\"));\n    }\n}\n\n";
            return fn;
        }

        // Struct: Map, Tuple, List, or Bstr/Empty wrapper.
        if (n.kind == NodeKind::Map || (n.kind == NodeKind::Tuple && !n.items.empty())) {
            return emit_container_c_in(fn_name, def.type_name, di, ni, def.members, {}, false);
        }
        if (n.kind == NodeKind::List) {
            const Member* lm = find_member(def.members, {}, "list");
            const Member* cntm = find_member(def.members, {}, "count");
            if (!lm || !cntm) throw RenderError("list def " + def.key + " missing list/count members");
            const std::string elem_ct = *lm->element;
            if (is_c_aggregate(elem_ct)) {
                std::string fn = "::logos::sdk::Result<bool> " + fn_name +
                                 "(::logos::sdk::provider::CInFrame& f, ::logos::sdk::provider::CInFrame& child) {\n";
                fn += "    const auto& s = *static_cast<const " + def.type_name + "*>(f.src);\n";
                fn += "    if (f.pc == 0) {\n";
                fn += "        if (auto dd = ::logos::sdk::provider::check_convert_depth(f.depth); !dd) "
                      "return ::logos::sdk::unexpected(std::move(dd).error());\n";
                fn += "        auto cnt = ::logos::sdk::provider::c_in_counted(s." + lm->name + ", s." + cntm->name + ");\n";
                fn += "        if (!cnt) return ::logos::sdk::unexpected(std::move(cnt).error());\n";
                fn += "        *f.dst = ::logos::sdk::cbor::Value::array(std::vector<::logos::sdk::cbor::Value>(*cnt));\n";
                fn += "        f.idx = 0;\n        f.count = *cnt;\n        f.pc = 1;\n    }\n";
                fn += "    if (f.idx < f.count) {\n";
                fn += "        const std::size_t i = f.idx++;\n";
                fn += "        child = ::logos::sdk::provider::CInFrame{&" + c_in_fn_name(elem_ct) + ", &s." + lm->name +
                      "[i], &f.dst->items()[i], f.depth + 1, 0, 0, 0, nullptr, nullptr};\n";
                fn += "        return true;\n    }\n    return false;\n}\n\n";
                return fn;
            }
            std::string fn = "::logos::sdk::Result<bool> " + fn_name +
                             "(::logos::sdk::provider::CInFrame& f, ::logos::sdk::provider::CInFrame&) {\n";
            fn += "    if (auto dd = ::logos::sdk::provider::check_convert_depth(f.depth); !dd) "
                  "return ::logos::sdk::unexpected(std::move(dd).error());\n";
            fn += "    const auto& s = *static_cast<const " + def.type_name + "*>(f.src);\n";
            fn += "    auto cnt = ::logos::sdk::provider::c_in_counted(s." + lm->name + ", s." + cntm->name + ");\n";
            fn += "    if (!cnt) return ::logos::sdk::unexpected(std::move(cnt).error());\n";
            // Filled in place: a refused element's conversion erases the request's tree (`run_c_in`).
            fn += "    *f.dst = ::logos::sdk::cbor::Value::array(std::vector<::logos::sdk::cbor::Value>(*cnt));\n";
            fn += "    for (std::size_t i = 0; i < *cnt; ++i) {\n";
            fn += emit_scalar_c_in(di, n.element, "s." + lm->name + "[i]", "f.dst->items()[i]", "        ");
            fn += "    }\n    return false;\n}\n\n";
            return fn;
        }
        // Bstr / empty tuple struct
        std::string fn = "::logos::sdk::Result<bool> " + fn_name +
                         "(::logos::sdk::provider::CInFrame& f, ::logos::sdk::provider::CInFrame&) {\n";
        if (!def.members.empty() && def.members[0].role == "bytes") {
            const Member* bm = find_member(def.members, {}, "bytes");
            const Member* lm = find_member(def.members, {}, "len");
            fn += "    const auto& s = *static_cast<const " + def.type_name + "*>(f.src);\n";
            fn += "    auto bv = ::logos::sdk::provider::c_in_bytes(s." + bm->name + ", s." + lm->name + ");\n";
            fn += "    if (!bv) return ::logos::sdk::unexpected(std::move(bv).error());\n";
            fn += "    *f.dst = std::move(*bv);\n    return false;\n}\n\n";
        } else if (!def.members.empty() && def.members[0].role == "array") {
            const Member& m = def.members[0];
            fn += "    const auto& s = *static_cast<const " + def.type_name + "*>(f.src);\n";
            fn += "    *f.dst = ::logos::sdk::cbor::Value::bytes(std::span<const std::uint8_t>(s." + m.name + ", " +
                  std::to_string(*m.array_size) + "));\n    return false;\n}\n\n";
        } else {
            // empty bstr or empty tuple
            const bool is_tuple = n.kind == NodeKind::Tuple;
            if (is_tuple)
                fn += "    if (auto dd = ::logos::sdk::provider::check_convert_depth(f.depth); !dd) "
                      "return ::logos::sdk::unexpected(std::move(dd).error());\n";
            fn += std::string("    *f.dst = ") +
                  (is_tuple ? "::logos::sdk::cbor::Value::array({});\n"
                            : "::logos::sdk::cbor::Value::bytes(std::span<const std::uint8_t>{});\n") +
                  "    return false;\n}\n\n";
        }
        return fn;
    }

    // Emits `c_out_<type_name>` for one `CDef` (struct or choice).
    std::string emit_def_c_out(const CDef& def) const {
        const std::uint32_t di = def.doc;
        const std::uint32_t ni = def_node(def);
        const Node& n = doc(di).nodes[ni];
        const std::string fn_name = "c_out_" + def.type_name;

        if (def.def == "choice") {
            bool has_async = false, uses_arena = false;
            std::string cases_code;
            for (const Case& c : def.cases) {
                const std::uint32_t arm_ni = n.items[c.arm];
                const Node& arm_n = doc(di).nodes[arm_ni];
                cases_code += "        case " + std::to_string(c.arm) + "u: {\n";
                cases_code += "            d.kind = " + c.name + ";\n";
                if (arm_n.kind == NodeKind::Literal) {
                    cases_code += "            return false;\n";
                } else {
                    const Member* cm = find_member(def.members, {Segment{Segment::Kind::ChoiceArm, "", c.arm}});
                    if (!cm) throw RenderError("choice " + def.key + " missing arm member");
                    if (is_c_aggregate(cm->ctype)) {
                        has_async = true;
                        cases_code += "            f.pc = 1;\n";
                        if (cm->recursive) {
                            uses_arena = true;
                            cases_code += "            auto bp = arena.boxed<" + cm->ctype + ">();\n";
                            cases_code += "            if (!bp) return ::logos::sdk::unexpected(std::move(bp).error());\n";
                            cases_code += "            d.value." + cm->name + " = *bp;\n";
                            cases_code += "            child = ::logos::sdk::provider::COutFrame{&" +
                                          c_out_fn_name(cm->ctype) + ", f.v, *bp, f.depth, 0, 0, 0, nullptr, nullptr};\n";
                        } else {
                            cases_code += "            child = ::logos::sdk::provider::COutFrame{&" +
                                          c_out_fn_name(cm->ctype) + ", f.v, &d.value." + cm->name +
                                          ", f.depth, 0, 0, 0, nullptr, nullptr};\n";
                        }
                        cases_code += "            return true;\n";
                    } else {
                        const ResolvedNode rn = resolve_node(di, arm_ni);
                        if (!rn.common) {
                            const Node& sn = doc(rn.doc).nodes[rn.node];
                            if ((sn.kind == NodeKind::Primitive && sn.scalar == "tstr") ||
                                (sn.kind == NodeKind::Literal && sn.literal.scalar == Literal::Scalar::Tstr))
                                uses_arena = true;
                        }
                        cases_code += emit_scalar_c_out(di, arm_ni, cm->ctype, "*f.v", "d.value." + cm->name, "            ");
                        cases_code += "            return false;\n";
                    }
                }
                cases_code += "        }\n";
            }
            std::string fn = "::logos::sdk::Result<bool> " + fn_name + "(::logos::sdk::CallArena&" +
                             (uses_arena ? " arena" : "") + ", ::logos::sdk::provider::COutFrame& f, "
                             "::logos::sdk::provider::COutFrame&" +
                             (has_async ? " child" : "") + ") {\n";
            if (has_async) fn += "    if (f.pc != 0) return false;\n";
            fn += "    auto& d = *static_cast<" + def.type_name + "*>(f.dst);\n";
            fn += "    switch (::logos::sdk::schema::select(" + tables_ns(di) + "::document, " + std::to_string(n.plan) +
                  "u, *f.v)) {\n" + cases_code;
            fn += "        default: return ::logos::sdk::unexpected(::logos::sdk::module_error(\"invalid choice arm\"));\n    }\n}\n\n";
            return fn;
        }

        if (n.kind == NodeKind::Map || (n.kind == NodeKind::Tuple && !n.items.empty())) {
            return emit_container_c_out(fn_name, def.type_name, di, ni, def.members, {}, false);
        }
        if (n.kind == NodeKind::List) {
            const Member* lm = find_member(def.members, {}, "list");
            const Member* cntm = find_member(def.members, {}, "count");
            if (!lm || !cntm) throw RenderError("list def " + def.key + " missing list/count members");
            const std::string elem_ct = *lm->element;
            if (is_c_aggregate(elem_ct)) {
                std::string fn = "::logos::sdk::Result<bool> " + fn_name +
                                 "(::logos::sdk::CallArena& arena, ::logos::sdk::provider::COutFrame& f, "
                                 "::logos::sdk::provider::COutFrame& child) {\n";
                fn += "    auto& d = *static_cast<" + def.type_name + "*>(f.dst);\n";
                fn += "    if (f.pc == 0) {\n";
                fn += "        const auto& items = f.v->items();\n";
                fn += "        auto arr = arena.list<" + elem_ct + ">(items.size());\n";
                fn += "        if (!arr) return ::logos::sdk::unexpected(std::move(arr).error());\n";
                fn += "        d." + lm->name + " = *arr;\n        d." + cntm->name + " = items.size();\n";
                fn += "        f.list_ptr = *arr;\n        f.idx = 0;\n        f.count = items.size();\n        f.pc = 1;\n    }\n";
                fn += "    if (f.idx < f.count) {\n";
                fn += "        const std::size_t i = f.idx++;\n";
                fn += "        child = ::logos::sdk::provider::COutFrame{&" + c_out_fn_name(elem_ct) +
                      ", &f.v->items()[i], &static_cast<" + elem_ct + "*>(f.list_ptr)[i], f.depth + 1, 0, 0, 0, nullptr, nullptr};\n";
                fn += "        return true;\n    }\n    return false;\n}\n\n";
                return fn;
            }
            std::string fn = "::logos::sdk::Result<bool> " + fn_name +
                             "(::logos::sdk::CallArena& arena, ::logos::sdk::provider::COutFrame& f, "
                             "::logos::sdk::provider::COutFrame&) {\n";
            fn += "    auto& d = *static_cast<" + def.type_name + "*>(f.dst);\n";
            fn += "    const auto& items = f.v->items();\n";
            fn += "    auto arr = arena.list<" + elem_ct + ">(items.size());\n";
            fn += "    if (!arr) return ::logos::sdk::unexpected(std::move(arr).error());\n";
            fn += "    for (std::size_t i = 0; i < items.size(); ++i) {\n";
            fn += emit_scalar_c_out(di, n.element, elem_ct, "items[i]", "(*arr)[i]", "        ");
            fn += "    }\n    d." + lm->name + " = *arr;\n    d." + cntm->name + " = items.size();\n    return false;\n}\n\n";
            return fn;
        }
        // Bstr / empty tuple struct
        if (!def.members.empty() && def.members[0].role == "bytes") {
            const Member* bm = find_member(def.members, {}, "bytes");
            const Member* lm = find_member(def.members, {}, "len");
            std::string fn = "::logos::sdk::Result<bool> " + fn_name +
                             "(::logos::sdk::CallArena& arena, ::logos::sdk::provider::COutFrame& f, "
                             "::logos::sdk::provider::COutFrame&) {\n";
            fn += "    auto& d = *static_cast<" + def.type_name + "*>(f.dst);\n";
            fn += "    if (auto br = arena.bytes(f.v->data(), d." + bm->name + ", d." + lm->name +
                  "); !br) return ::logos::sdk::unexpected(std::move(br).error());\n    return false;\n}\n\n";
            return fn;
        }
        if (!def.members.empty() && def.members[0].role == "array") {
            const Member& m = def.members[0];
            std::string fn = "::logos::sdk::Result<bool> " + fn_name +
                             "(::logos::sdk::CallArena&, ::logos::sdk::provider::COutFrame& f, "
                             "::logos::sdk::provider::COutFrame&) {\n";
            fn += "    auto& d = *static_cast<" + def.type_name + "*>(f.dst);\n";
            fn += "    std::memcpy(d." + m.name + ", f.v->data().data(), " + std::to_string(*m.array_size) +
                  ");\n    return false;\n}\n\n";
            return fn;
        }
        std::string fn = "::logos::sdk::Result<bool> " + fn_name +
                         "(::logos::sdk::CallArena&, ::logos::sdk::provider::COutFrame& f, "
                         "::logos::sdk::provider::COutFrame&) {\n";
        fn += "    *static_cast<" + def.type_name + "*>(f.dst) = " + def.type_name + "{0};\n    return false;\n}\n\n";
        return fn;
    }

    const SurfaceCall& surface_call_for(const CMethod& m) const {
        for (const SurfaceCall& sc : d_.surface_methods)
            if (sc.bare == m.bare) return sc;
        throw RenderError("method " + m.bare + " is not in surface.methods");
    }

    // Emits the implementation of one typed `_CALL_*` provider function.
    std::string emit_typed_call(const CMethod& m, std::string& half_helpers) const {
        const SurfaceCall& sc = surface_call_for(m);
        const std::uint32_t req_decl_idx = decl_index_.at({sc.doc, sc.request});
        const std::uint32_t resp_decl_idx = decl_index_.at({sc.doc, sc.response});
        const std::uint32_t req_ni = *doc(sc.doc).declarations[req_decl_idx].body;
        const std::uint32_t resp_ni = *doc(sc.doc).declarations[resp_decl_idx].body;
        const std::string req_t = type_expr(sc.doc, req_ni);
        const std::string resp_t = type_expr(sc.doc, resp_ni);
        const std::string tns = tables_ns(sc.doc);
        const std::string call_name = *m.call;

        const Param* p_mod = nullptr;
        const Param* p_owner = nullptr;
        const Param* p_req = nullptr;
        const Param* p_resp = nullptr;
        std::vector<const Param*> req_members, resp_members;
        for (const Param& p : m.params) {
            if (p.role == "module")
                p_mod = &p;
            else if (p.role == "response-owner")
                p_owner = &p;
            else if (p.role == "request")
                p_req = &p;
            else if (p.role == "response")
                p_resp = &p;
            else if (p.role == "request-member")
                req_members.push_back(&p);
            else if (p.role == "response-member")
                resp_members.push_back(&p);
        }
        // [IMPL] The parameters the call is written from are there (Fable's sec-a-cpp review §6a).
        if (p_mod == nullptr || p_owner == nullptr)
            throw RenderError("C method " + m.name + ": no module or response-owner parameter");
        for (const std::vector<const Param*>* ps : {&req_members, &resp_members})
            for (const Param* p : *ps)
                if (!p->member) throw RenderError("C method " + m.name + ": parameter " + p->name + " names no member");

        // Half structs & converters if map-valued
        const std::string req_struct = "ReqArgs_" + call_name;
        const std::string resp_struct = "RespLocals_" + call_name;
        const std::string req_in_fn = "c_in_half_" + call_name;
        const std::string resp_out_fn = "c_out_half_" + call_name;

        if (!req_members.empty()) {
            const Half* h = halves_.at(m.request);
            std::vector<std::string> mnames(h->members.size());
            half_helpers += "struct " + req_struct + " {\n";
            for (const Param* p : req_members) {
                half_helpers += "    " + param_decl(*p, true) + ";\n";
                mnames.at(*p->member) = p->name;
            }
            half_helpers += "};\n\n";
            half_helpers += emit_container_c_in(req_in_fn, req_struct, sc.doc, req_ni, h->members, mnames, true);
        }

        if (!resp_members.empty()) {
            const Half* h = halves_.at(m.response);
            std::vector<std::string> mnames(h->members.size());
            half_helpers += "struct " + resp_struct + " {\n";
            for (const Param* p : resp_members) {
                if (p->array_size)
                    half_helpers += "    " + p->ctype + " " + p->name + "[" + std::to_string(*p->array_size) + "]{};\n";
                else
                    half_helpers += "    " + strip_ptr(p->ctype) + " " + p->name + "{};\n";
                mnames.at(*p->member) = p->name;
            }
            half_helpers += "};\n\n";
            half_helpers += emit_container_c_out(resp_out_fn, resp_struct, sc.doc, resp_ni, h->members, mnames, true);
        }

        std::string s = "LOGOS_MODULE_EXPORT logos_result_t " + call_name + params_text(m, true) + " {\n";
        s += "    ::logos::sdk::clear_last_failure();\n";
        // Null check module, response_owner, and every output pointer BEFORE touching any output.
        s += "    if (" + p_mod->name + " == nullptr || " + p_owner->name + " == nullptr";
        if (p_resp) s += " || " + p_resp->name + " == nullptr";
        for (const Param* p : resp_members) s += " || " + p->name + " == nullptr";
        s += ")\n        return ::logos::sdk::failure_result(::logos::sdk::module_error(\"null required output or context\"));\n";
        s += "    auto* _logos_ctx = reinterpret_cast<ModuleCtx*>(" + p_mod->name + ");\n";
        s += "    return ::logos::sdk::provider::guarded_report(*_logos_ctx, " + quoted(sc.bare) + ", [&]() -> logos_result_t {\n";

        // [SPEC INTERFACE §1.4.1, G276] A marked side's locals are erased at the end of the entry; an
        // unmarked method's code says nothing of it.
        const auto erase_at_end = [&s](const std::string& local, bool marked) {
            if (marked) s += "        const ::logos::sdk::WipeAtEnd _logos_wipe" + local.substr(6) + "(" + local + ", true);\n";
        };

        // 1. Convert C inputs to CBOR Value
        if (p_req) {
            const CDef* rdef = defs_by_key_.at(m.request);
            s += "        if (" + p_req->name + " == nullptr)\n"
                 "            return ::logos::sdk::failure_result(::logos::sdk::Failure("
                 "::logos::sdk::ErrorCode::InvalidParams, \"null request pointer\"));\n";
            s += "        auto _logos_in_val = ::logos::sdk::provider::run_c_in(&" + c_in_fn_name(rdef->type_name) + ", " +
                 p_req->name + ", 0);\n";
            s += "        if (!_logos_in_val) return ::logos::sdk::failure_result(std::move(_logos_in_val).error());\n";
            erase_at_end("_logos_in_val", sc.sensitive_request);
        } else if (!req_members.empty()) {
            s += "        " + req_struct + " _logos_in_args{";
            for (std::size_t i = 0; i < req_members.size(); ++i)
                s += (i ? ", " : "") + req_members[i]->name;
            s += "};\n";
            erase_at_end("_logos_in_args", sc.sensitive_request);
            s += "        auto _logos_in_val = ::logos::sdk::provider::run_c_in(&" + req_in_fn + ", &_logos_in_args, 0);\n";
            s += "        if (!_logos_in_val) return ::logos::sdk::failure_result(std::move(_logos_in_val).error());\n";
            erase_at_end("_logos_in_val", sc.sensitive_request);
        } else {
            s += "        ::logos::sdk::Result<::logos::sdk::cbor::Value> _logos_in_val(::logos::sdk::cbor::Value::map({}));\n";
        }

        // 2. Validate against request schema
        s += "        std::vector<::logos::sdk::cbor::Value> _logos_req_path;\n";
        s += "        if (!::logos::sdk::schema::validate(::logos::sdk::schema::At{&" + tns + "::document, " +
             std::to_string(req_ni) + "u}, *_logos_in_val, _logos_req_path, " + (sc.sensitive_request ? "true" : "false") + ")) {\n";
        s += "            _logos_in_val->wipe_tree();\n";
        s += "            return ::logos::sdk::failure_result(::logos::sdk::Failure(::logos::sdk::ErrorCode::InvalidParams, {}, "
             "::logos::sdk::invalid_params_detail(::logos::sdk::InvalidParamsReason::SchemaMismatch, _logos_req_path)));\n";
        s += "        }\n";

        // 3. Convert to C++ Request & invoke handler
        s += "        " + req_t + " _logos_req = ::logos::sdk::from_checked<" + req_t + ">(*_logos_in_val" +
             (sc.sensitive_request ? ", true" : "") + ");\n";
        erase_at_end("_logos_req", sc.sensitive_request);
        s += "        _logos_in_val->wipe_tree();\n";
        if (opts_.async_api) {
            s += "        auto _logos_resp = ::logos::sdk::provider::sync_call_async_handler<" + req_t + ", " + resp_t +
                 ">(*_logos_ctx, " + quoted(sc.bare) + ", std::move(_logos_req),\n"
                 "            [](ModuleBase& _logos_m, ::logos::sdk::Invocation _logos_inv, " + req_t +
                 " _logos_r) { return _logos_m." + method_cpp_name(sc.bare) +
                 "(std::move(_logos_inv), std::move(_logos_r)); }" +
                 (sc.sensitive_request || sc.sensitive_response
                      ? std::string(", ") + (sc.sensitive_request ? "true" : "false") + ", " +
                            (sc.sensitive_response ? "true" : "false")
                      : std::string()) +
                 ");\n";
        } else {
            s += "        auto _logos_resp = ::logos::sdk::provider::invoke_sync_handler<" + req_t + ", " + resp_t +
                 ">(*_logos_ctx, " + quoted(sc.bare) + ", _logos_req,\n"
                 "            [&](::logos::sdk::Invocation& _logos_inv, const " + req_t +
                 "& _logos_r) { return _logos_ctx->instance->" + method_cpp_name(sc.bare) +
                 "(_logos_inv, _logos_r); }" + (sc.sensitive_response ? ", true" : "") + ");\n";
        }
        erase_at_end("_logos_resp", sc.sensitive_response);
        s += "        if (!_logos_resp) return ::logos::sdk::failure_result(std::move(_logos_resp).error());\n";

        // 4. Encode & validate response
        s += "        auto _logos_checked = ::logos::sdk::provider::encode_checked_value(*_logos_resp, ::logos::sdk::schema::At{&" +
             tns + "::document, " + std::to_string(resp_ni) + "u}, " + (sc.sensitive_response ? "true" : "false") + ");\n";
        s += "        if (!_logos_checked) return ::logos::sdk::failure_result(std::move(_logos_checked).error());\n";
        erase_at_end("_logos_checked", sc.sensitive_response);

        // 5. Convert checked CBOR Value into local C outputs via CallArena
        s += "        ::logos::sdk::CallArena _logos_arena;\n";
        if (p_resp) {
            const CDef* rdef = defs_by_key_.at(m.response);
            s += "        " + rdef->type_name + " _logos_local_resp{};\n";
            erase_at_end("_logos_local_resp", sc.sensitive_response);
            s += "        auto _logos_out_res = ::logos::sdk::provider::run_c_out(_logos_arena, &" + c_out_fn_name(rdef->type_name) +
                 ", *_logos_checked, &_logos_local_resp, 0);\n";
            s += "        _logos_checked->wipe_tree();\n";
            s += "        if (!_logos_out_res) return ::logos::sdk::failure_result(std::move(_logos_out_res).error());\n";
            s += "        *" + p_resp->name + " = _logos_local_resp;\n";
        } else if (!resp_members.empty()) {
            s += "        " + resp_struct + " _logos_local_resp{};\n";
            erase_at_end("_logos_local_resp", sc.sensitive_response);
            s += "        auto _logos_out_res = ::logos::sdk::provider::run_c_out(_logos_arena, &" + resp_out_fn +
                 ", *_logos_checked, &_logos_local_resp, 0);\n";
            s += "        _logos_checked->wipe_tree();\n";
            s += "        if (!_logos_out_res) return ::logos::sdk::failure_result(std::move(_logos_out_res).error());\n";
            for (const Param* p : resp_members) {
                if (p->array_size)
                    s += "        std::memcpy(*" + p->name + ", _logos_local_resp." + p->name + ", " +
                         std::to_string(*p->array_size) + ");\n";
                else
                    s += "        *" + p->name + " = _logos_local_resp." + p->name + ";\n";
            }
        } else {
            s += "        _logos_checked->wipe_tree();\n";
        }
        s += "        *" + p_owner->name + " = _logos_arena.owner();\n";
        s += "        return ::logos::sdk::ok_result();\n";
        s += "    });\n}\n";
        return s;
    }

    std::string module_source(const std::string& header) const {
        const Binding& b = *d_.binding;
        std::string s = "// " + d_.c.stem + "_module.cpp: generated by logos-cpp-gen from " + source_ +
                        " (description format version " + std::to_string(d_.version) + "). Do not edit.\n";
        s += "// Shared-mode provider implementation and exported C ABI symbols for module " + b.module +
             " (INTERFACE §2.4, §2.6; G341).\n";
        s += "#include \"" + header + "\"\n#include <logos/sdk/provider.hpp>\n\n";
        s += "#include <cstddef>\n#include <cstdint>\n#include <cstring>\n#include <span>\n#include <string_view>\n#include <utility>\n#include <vector>\n\n";
        s += "#define LOGOS_MODULE_EXPORT __attribute__((visibility(\"default\")))\n\n";

        bool has_surface = false, has_dispatch = false;
        for (const Symbol& sym : b.exports) {
            has_surface = has_surface || sym.kind == "call_surface";
            has_dispatch = has_dispatch || sym.kind == "dispatch";
        }
        const std::vector<const CMethod*> calls = call_methods();

        s += "namespace {\n\n";
        s += "using ModuleBase = ::logos::module::" + base_class_name() + ";\n";
        s += "using ModuleCtx = ::logos::sdk::provider::SharedContext<ModuleBase>;\n\n";

        if (has_surface) {
            if (!b.call_surface || b.call_surface->empty())
                throw RenderError("module " + b.module + " exports call_surface, and the description carries no descriptor");
            s += "// [SPEC INTERFACE §2.6] The call-surface descriptor, as the description carries it.\n";
            s += "constexpr uint8_t call_surface_descriptor[" + std::to_string(b.call_surface->size()) + "] = {";
            for (std::size_t i = 0; i < b.call_surface->size(); ++i) {
                char buf[8];
                std::snprintf(buf, sizeof buf, "0x%02x", (*b.call_surface)[i]);
                s += std::string(i % 16 == 0 ? "\n    " : " ") + buf + ",";
            }
            s += "\n};\n\n";
        }

        if (has_dispatch) {
            s += "::logos::sdk::Result<std::vector<std::uint8_t>> route_dispatch(\n"
                 "    ModuleCtx& ctx, std::string_view bare, std::span<const std::uint8_t> params) {\n";
            if (d_.surface_methods.empty()) s += "    (void)ctx;\n    (void)bare;\n    (void)params;\n";
            for (const SurfaceCall& m : d_.surface_methods) {
                const std::uint32_t req_idx = decl_index_.at({m.doc, m.request});
                const std::uint32_t resp_idx = decl_index_.at({m.doc, m.response});
                const std::uint32_t req_ni = *doc(m.doc).declarations[req_idx].body;
                const std::uint32_t resp_ni = *doc(m.doc).declarations[resp_idx].body;
                const std::string req_t = type_expr(m.doc, req_ni);
                const std::string resp_t = type_expr(m.doc, resp_ni);
                const std::string tns = tables_ns(m.doc);
                s += "    if (bare == " + quoted(m.bare) + ") {\n";
                if (opts_.async_api) {
                    s += "        return ::logos::sdk::provider::dispatch_async_method_sync<" + req_t + ", " + resp_t +
                         ">(\n";
                    s += "            ctx, " + quoted(m.bare) + ", ::logos::sdk::schema::At{&" + tns + "::document, " +
                         std::to_string(req_ni) + "u}, ::logos::sdk::schema::At{&" + tns + "::document, " +
                         std::to_string(resp_ni) + "u}, " + (m.sensitive_request ? "true" : "false") + ", " +
                         (m.sensitive_response ? "true" : "false") + ", params,\n";
                    s += "            [](ModuleBase& mod, ::logos::sdk::Invocation inv, " + req_t +
                         " req) { return mod." + method_cpp_name(m.bare) +
                         "(std::move(inv), std::move(req)); });\n    }\n";
                } else {
                    s += "        return ::logos::sdk::provider::dispatch_method<" + req_t + ", " + resp_t + ">(\n";
                    s += "            ctx, " + quoted(m.bare) + ", ::logos::sdk::schema::At{&" + tns + "::document, " +
                         std::to_string(req_ni) + "u}, ::logos::sdk::schema::At{&" + tns + "::document, " +
                         std::to_string(resp_ni) + "u}, " + (m.sensitive_request ? "true" : "false") + ", " +
                         (m.sensitive_response ? "true" : "false") + ", params,\n";
                    s += "            [&](::logos::sdk::Invocation& inv, const " + req_t + "& req) { return ctx.instance->" +
                         method_cpp_name(m.bare) + "(inv, req); });\n    }\n";
                }
            }
            s += "    return ::logos::sdk::unexpected(::logos::sdk::Failure(::logos::sdk::ErrorCode::MethodNotFound));\n}\n\n";
        }

        const bool emit_async_api = opts_.async_api && b.async_api.has_value();
        if (emit_async_api) {
            s += "void route_async_dispatch(\n"
                 "    ModuleCtx& ctx, std::shared_ptr<::logos::sdk::detail::InvocationState> st,\n"
                 "    std::string_view bare, std::span<const std::uint8_t> params) {\n";
            if (d_.surface_methods.empty()) s += "    (void)ctx;\n    (void)bare;\n    (void)params;\n";
            for (const SurfaceCall& m : d_.surface_methods) {
                const std::uint32_t req_idx = decl_index_.at({m.doc, m.request});
                const std::uint32_t resp_idx = decl_index_.at({m.doc, m.response});
                const std::uint32_t req_ni = *doc(m.doc).declarations[req_idx].body;
                const std::uint32_t resp_ni = *doc(m.doc).declarations[resp_idx].body;
                const std::string req_t = type_expr(m.doc, req_ni);
                const std::string resp_t = type_expr(m.doc, resp_ni);
                const std::string tns = tables_ns(m.doc);
                s += "    if (bare == " + quoted(m.bare) + ") {\n";
                s += "        ::logos::sdk::provider::async_dispatch_method<" + req_t + ", " + resp_t + ">(\n";
                s += "            ctx, std::move(st), " + quoted(m.bare) + ", ::logos::sdk::schema::At{&" + tns +
                     "::document, " + std::to_string(req_ni) + "u}, ::logos::sdk::schema::At{&" + tns + "::document, " +
                     std::to_string(resp_ni) + "u}, " + (m.sensitive_request ? "true" : "false") + ", " +
                     (m.sensitive_response ? "true" : "false") + ", params,\n";
                s += "            [](ModuleBase& mod, ::logos::sdk::Invocation inv, " + req_t +
                     " req) { return mod." + method_cpp_name(m.bare) +
                     "(std::move(inv), std::move(req)); });\n        return;\n    }\n";
            }
            s += "    st->complete_err(::logos::sdk::Failure(::logos::sdk::ErrorCode::MethodNotFound));\n}\n\n";
            s += "void async_submit_op(logos_module_context_t* module, logos_provider_invocation_t* inv) noexcept {\n"
                 "    ::logos::sdk::provider::async_submit<ModuleBase>(module, inv, route_async_dispatch);\n}\n\n";
            s += "void async_cancel_op(logos_module_context_t* module, logos_provider_invocation_t* inv) noexcept {\n"
                 "    ::logos::sdk::provider::async_request_cancel<ModuleBase>(module, inv);\n}\n\n";
            s += "const logos_async_provider_api_t g_async_provider_api = {\n"
                 "    ::logos::sdk::kAsyncProviderAbiVersion,\n"
                 "    sizeof(logos_async_provider_api_t),\n"
                 "    &async_submit_op,\n"
                 "    &async_cancel_op,\n"
                 "};\n\n";
        }

        // Collect reachable CDefs for CIn and COut
        std::string half_helpers;
        std::string call_defs;
        if (!calls.empty()) {
            std::vector<const CDef*> in_seeds, out_seeds;
            auto seed_half = [&](const std::string& hname, std::vector<const CDef*>& seeds) {
                auto hit = halves_.find(hname);
                if (hit == halves_.end()) return;
                for (const Member& mem : hit->second->members) {
                    if (mem.target) {
                        if (auto it = defs_by_key_.find(*mem.target); it != defs_by_key_.end()) seeds.push_back(it->second);
                    }
                    if (mem.list_target) {
                        if (auto it = defs_by_key_.find(*mem.list_target); it != defs_by_key_.end())
                            seeds.push_back(it->second);
                    }
                    if (auto it = defs_by_ctype_.find(mem.ctype); it != defs_by_ctype_.end()) seeds.push_back(it->second);
                    if (mem.element) {
                        if (auto it = defs_by_ctype_.find(*mem.element); it != defs_by_ctype_.end())
                            seeds.push_back(it->second);
                    }
                }
            };
            for (const CMethod* m : calls) {
                if (auto it = defs_by_key_.find(m->request); it != defs_by_key_.end()) in_seeds.push_back(it->second);
                if (auto it = defs_by_key_.find(m->response); it != defs_by_key_.end()) out_seeds.push_back(it->second);
                seed_half(m->request, in_seeds);
                seed_half(m->response, out_seeds);
            }
            const auto in_defs = reachable_defs(in_seeds);
            const auto out_defs = reachable_defs(out_seeds);
            for (const CDef* d : in_defs)
                s += "::logos::sdk::Result<bool> c_in_" + d->type_name +
                     "(::logos::sdk::provider::CInFrame&, ::logos::sdk::provider::CInFrame&);\n";
            for (const CDef* d : out_defs)
                s += "::logos::sdk::Result<bool> c_out_" + d->type_name +
                     "(::logos::sdk::CallArena&, ::logos::sdk::provider::COutFrame&, ::logos::sdk::provider::COutFrame&);\n";
            if (!in_defs.empty() || !out_defs.empty()) s += "\n";
            for (const CDef* d : in_defs) s += emit_def_c_in(*d);
            for (const CDef* d : out_defs) s += emit_def_c_out(*d);
            for (const CMethod* m : calls) call_defs += "\n" + emit_typed_call(*m, half_helpers);
            s += half_helpers;
        }

        s += "}  // namespace\n\n";

        const bool declares_events = !d_.surface_events.empty();
        const std::string desc_ns = "::logos::sdk::gen::desc_" + d_.c.stem;
        s += "extern \"C\" {\n";
        std::size_t next_call = 0;
        for (const Symbol& sym : b.exports) {
            if (!is_identifier(sym.name)) throw RenderError("exported symbol " + sym.name + " is not a C identifier");
            if (sym.kind == "call") {
                (void)calls.at(next_call++);
                continue;  // emitted in call_defs below (or inline in export order)
            }
            s += "\n";
            if (sym.kind == "name") {
                s += "LOGOS_MODULE_EXPORT const char* " + sym.name + "(void) {\n    return " + quoted(b.module) + ";\n}\n";
            } else if (sym.kind == "init") {
                s += "LOGOS_MODULE_EXPORT logos_result_t " + sym.name +
                     "(\n    const logos_module_init_input_t* input,\n    logos_module_context_t** out_context\n) {\n";
                const std::string init_prefix = opts_.confined ? "confined_init_" : "shared_init_";
                if (d_.configuration) {
                    s += "    return ::logos::sdk::provider::" + init_prefix + "configured<ModuleBase, " + desc_ns +
                         "::ConfigurationType>(\n"
                         "        input, out_context, " +
                         std::string(declares_events ? "true" : "false") + ", " + desc_ns +
                         "::expected_rc_schema_root, " + desc_ns + "::accepts_admission_reference,\n"
                         "        " + desc_ns + "::configuration_roots, " + desc_ns + "::configuration_root,\n"
                         "        [](const ::logos::sdk::ModuleInit& init, const " + desc_ns +
                         "::ConfigurationType& cfg) { return ::logos::module::" + factory_name() +
                         "(init, cfg); });\n}\n";
                } else {
                    s += "    return ::logos::sdk::provider::" + init_prefix + "unconfigured<ModuleBase>(\n"
                         "        input, out_context, " +
                         std::string(declares_events ? "true" : "false") + ", " + desc_ns +
                         "::expected_rc_schema_root, " + desc_ns + "::accepts_admission_reference,\n"
                         "        [](const ::logos::sdk::ModuleInit& init) { return ::logos::module::" +
                         factory_name() + "(init); });\n}\n";
                }
            } else if (sym.kind == "apply_configuration") {
                s += "LOGOS_MODULE_EXPORT logos_result_t " + sym.name +
                     "(\n    logos_module_context_t* module,\n    const uint8_t* configuration_cbor,\n"
                     "    size_t configuration_cbor_len\n) {\n";
                s += "    return ::logos::sdk::provider::shared_apply_configuration<ModuleBase, " + desc_ns +
                     "::ConfigurationType>(\n"
                     "        module, configuration_cbor, configuration_cbor_len, " +
                     desc_ns + "::configuration_roots, " + desc_ns + "::configuration_root);\n}\n";
            } else if (sym.kind == "destroy") {
                s += "LOGOS_MODULE_EXPORT void " + sym.name + "(logos_module_context_t* module) {\n";
                s += "    ::logos::sdk::provider::shared_destroy<ModuleBase>(module);\n}\n";
            } else if (sym.kind == "call_surface") {
                s += "LOGOS_MODULE_EXPORT const uint8_t* " + sym.name + "(size_t* out_len) {\n";
                s += "    if (out_len != nullptr) *out_len = sizeof call_surface_descriptor;\n"
                     "    return call_surface_descriptor;\n}\n";
            } else if (sym.kind == "free") {
                s += "LOGOS_MODULE_EXPORT void " + sym.name + "(logos_module_context_t* module, void* ptr) {\n";
                s += "    ::logos::sdk::provider::shared_free(module, ptr);\n}\n";
            } else if (sym.kind == "dispatch") {
                s += "LOGOS_MODULE_EXPORT logos_result_t " + sym.name +
                     "(\n    logos_module_context_t* module,\n    const char* method,\n"
                     "    const uint8_t* params_cbor,\n    size_t params_len,\n"
                     "    uint8_t** out_response_cbor,\n    size_t* out_response_len\n) {\n";
                s += "    return ::logos::sdk::provider::shared_dispatch<ModuleBase>(\n"
                     "        module, method, params_cbor, params_len, out_response_cbor, out_response_len, "
                     "route_dispatch);\n}\n";
            } else {
                throw RenderError("module symbol kind " + sym.kind + " is not one this renderer knows");
            }
        }
        if (emit_async_api) {
            if (!is_identifier(*b.async_api))
                throw RenderError("exported async_api symbol " + *b.async_api + " is not a C identifier");
            s += "\nLOGOS_MODULE_EXPORT const logos_async_provider_api_t* " + *b.async_api + "(void) {\n"
                 "    return &g_async_provider_api;\n}\n";
        }
        s += call_defs;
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
        if (opts_.async_api && b.async_api.has_value()) {
            if (!is_identifier(*b.async_api))
                throw RenderError("exported async_api symbol " + *b.async_api + " is not a C identifier");
            map += "    " + *b.async_api + ";\n";
            exp += "_" + *b.async_api + "\n";
        }
        map += "  local:\n    *;\n};\n";
        r.map = map;
        r.exp = exp;
    }
};

}  // namespace lcg

#endif  // LOGOS_CPP_GEN_RENDER_HPP
