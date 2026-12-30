// read.hpp: the renderer's description reader (G602; Fable G5). The C++ of the format's own
// description, `gen/lcn_NS_description.hpp`, decodes a description and checks it against the format's
// schema; it is this renderer's render of core's `lcn_NS_description.lcnbd`, committed, and the
// renderer built over it renders it again unchanged (the bootstrap's fixpoint, nix/c2.nix). What is
// here only moves the decoded values into the renderer's model (model.hpp), pooling each document's
// nodes and plans in reading order (pre-order), as the generated tables index them.
//
// `format` and `version` are literals of the format's schema, so they are read first, as plain CBOR,
// and a description of any version but 1 is refused naming both (G601), before the schema check
// would refuse it for a mismatched literal.
//
// [IMPL] When the format changes in place (version 1 before the first push, G601), this reader
// cannot read the new `lcn_NS_description.lcnbd`. The bootstrap runs again: the hand reader of the
// commit before this file's (`read_hand.hpp`), changed to the new CDDL, renders the new header; this
// adapter follows it; and the renderer over the new header must render it unchanged.
#ifndef LOGOS_CPP_GEN_READ_HPP
#define LOGOS_CPP_GEN_READ_HPP

#include "model.hpp"

#include "gen/lcn_NS_description.hpp"
// `kSdkCommonDescription`: the pinned logos-sdk-common's `logos_common.lcnbd`, as bytes, and
// `kSdkRuntimeControlDescription`, its `logos_runtime_control.lcnbd` (bridge.hpp). The build writes this
// file (nix/c2.nix `cppGen`); it is not committed.
#include "sdk_common_description.inc"

#include <logos/sdk/cbor.hpp>
#include <logos/sdk/codec.hpp>

#include <algorithm>
#include <array>
#include <cstdint>
#include <initializer_list>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace lcg {

struct ReadError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

namespace reader {

namespace cbor = ::logos::sdk::cbor;
namespace dsc = ::lcn::description;

// The text of an enum's value, as the format's own tables spell it: the literal its codec writes.
template <class E>
std::string spelled(const E& e) {
    const std::vector<std::uint8_t> b = ::logos::sdk::encode_unchecked(e);
    auto v = cbor::decode(b);
    if (!v || !v->is(cbor::Kind::Text)) throw ReadError("an enum of the format that does not encode as text");
    return std::string(v->text_view());
}

inline Bytes bytes(const std::array<std::uint8_t, 32>& a) { return Bytes(a.begin(), a.end()); }

inline std::string hex_of(const Bytes& b) {
    static constexpr char digits[] = "0123456789abcdef";
    std::string out;
    for (const std::uint8_t x : b) {
        out += digits[x >> 4];
        out += digits[x & 15];
    }
    return out;
}

// Where a schema check failed: the path the codec reports, from the description's root.
inline std::string path_text(const std::vector<cbor::Value>& path) {
    std::string s = "description";
    for (const cbor::Value& p : path) {
        if (p.is(cbor::Kind::Text))
            s += "." + std::string(p.text_view());
        else if (p.is(cbor::Kind::Uint))
            s += "[" + std::to_string(p.arg()) + "]";
        else
            s += ".?";
    }
    return s;
}

inline Literal literal_of(const dsc::Literal& l) {
    Literal out;
    if (const auto* b = std::get_if<dsc::Bool_literal>(&l.arm)) {
        out.scalar = Literal::Scalar::Bool;
        out.value_bool = b->value_bool;
    } else if (const auto* u = std::get_if<dsc::Unsigned_literal>(&l.arm)) {
        out.scalar = Literal::Scalar::Uint64;
        out.value_unsigned = u->value_unsigned;
    } else if (const auto* i = std::get_if<dsc::Signed_literal>(&l.arm)) {
        out.scalar = Literal::Scalar::Int64;
        out.value_signed = i->value_signed;
    } else {
        out.scalar = Literal::Scalar::Tstr;
        out.value_text = std::get<dsc::Text_literal>(l.arm).value_text;
    }
    return out;
}

inline PlanLiteral plan_literal_of(const dsc::Plan_literal& l) {
    PlanLiteral out;
    if (const auto* b = std::get_if<dsc::Plan_literal_AR_Bool>(&l.arm)) {
        out.cbor = PlanLiteral::Cbor::Bool;
        out.value_bool = b->value_bool;
    } else if (const auto* u = std::get_if<dsc::Plan_literal_AR_Uint>(&l.arm)) {
        out.cbor = PlanLiteral::Cbor::Uint;
        out.value_unsigned = u->value_unsigned;
    } else if (const auto* n = std::get_if<dsc::Plan_literal_AR_Nint>(&l.arm)) {
        out.cbor = PlanLiteral::Cbor::Nint;
        out.value_negative = n->value_negative;
    } else {
        out.cbor = PlanLiteral::Cbor::Tstr;
        out.value_text = std::get<dsc::Plan_literal_AR_Tstr>(l.arm).value_text;
    }
    return out;
}

// One document's pools, filled in reading order.
class Pools {
public:
    explicit Pools(Document& d) : d_(d) {}

    // The plan of a choice of `arms` arms. [IMPL] A leaf names one of them: the generated schema tables
    // index the choice's arms with it at run time (`schema.hpp` `enter`), unchecked (Fable's sec-a-cpp
    // review §2).
    std::uint32_t plan(const dsc::Plan& p, std::size_t arms, const std::string& where) {
        const auto at = static_cast<std::uint32_t>(d_.plans.size());
        d_.plans.emplace_back();
        Plan out;
        if (const auto* leaf = std::get_if<dsc::Plan_AR_Leaf>(&p.arm)) {
            if (leaf->arm >= arms)
                throw ReadError(where + ": a plan's arm " + std::to_string(leaf->arm) + ", and the choice has " +
                                std::to_string(arms) + " arms");
            out.leaf = true;
            out.arm = leaf->arm;
        } else {
            const auto& t = std::get<dsc::Plan_AR_Test>(p.arm);
            out.leaf = false;
            const std::string test = spelled(t.test);
            out.test = test == "major type"       ? Plan::Test::MajorType
                       : test == "scalar literal" ? Plan::Test::ScalarLiteral
                       : test == "tuple length"   ? Plan::Test::TupleLength
                                                  : Plan::Test::FieldLiteral;
            out.field = t.field;
            for (const dsc::Branch& b : t.branches) {
                Branch br;
                const dsc::Outcome& o = b.outcome;
                if (const auto* m = std::get_if<dsc::Outcome_AR_Major>(&o.arm)) {
                    br.outcome.kind = Outcome::Kind::Major;
                    br.outcome.major = m->major;
                } else if (const auto* l = std::get_if<dsc::Outcome_AR_Literal>(&o.arm)) {
                    br.outcome.kind = Outcome::Kind::Literal;
                    br.outcome.literal = plan_literal_of(l->literal);
                } else if (const auto* n = std::get_if<dsc::Outcome_AR_Length>(&o.arm)) {
                    br.outcome.kind = Outcome::Kind::Length;
                    br.outcome.length = n->length;
                } else if (std::holds_alternative<dsc::Outcome_AR_Absent>(o.arm)) {
                    br.outcome.kind = Outcome::Kind::Absent;
                } else if (std::holds_alternative<dsc::Outcome_AR_Other>(o.arm)) {
                    br.outcome.kind = Outcome::Kind::Other;
                } else {
                    br.outcome.kind = Outcome::Kind::NotApplicable;
                }
                if (b.next) br.next = plan(*b.next, arms, where);
                out.branches.push_back(std::move(br));
            }
        }
        d_.plans[at] = std::move(out);
        return at;
    }

    std::uint32_t node(const dsc::Node& n, const std::string& where) {
        const auto at = static_cast<std::uint32_t>(d_.nodes.size());
        d_.nodes.emplace_back();
        Node out;
        if (const auto* p = std::get_if<dsc::Node_AR_Primitive>(&n.arm)) {
            out.kind = NodeKind::Primitive;
            out.scalar = spelled(p->scalar);
            if (p->size) {
                out.sized = true;
                out.min = p->size->min;
                out.max = p->size->max;
            }
        } else if (const auto* l = std::get_if<dsc::Node_AR_Literal>(&n.arm)) {
            out.kind = NodeKind::Literal;
            out.literal = literal_of(l->literal);
        } else if (const auto* m = std::get_if<dsc::Node_AR_Map>(&n.arm)) {
            out.kind = NodeKind::Map;
            for (const dsc::Field& f : m->fields)
                out.fields.push_back(Field{f.name, f.optional, node(f.node, where + "." + f.name)});
            for (const std::uint32_t o : m->order) {
                if (o >= out.fields.size()) throw ReadError(where + ".order: no field " + std::to_string(o));
                out.order.push_back(o);
            }
            if (out.order.size() != out.fields.size()) throw ReadError(where + ".order: not one index per field");
        } else if (const auto* li = std::get_if<::logos::sdk::Box<dsc::Node_AR_List>>(&n.arm)) {
            out.kind = NodeKind::List;
            out.element = node(*(*li)->element, where + "[]");
        } else if (const auto* t = std::get_if<dsc::Node_AR_Tuple>(&n.arm)) {
            out.kind = NodeKind::Tuple;
            for (std::size_t i = 0; i < t->items.size(); ++i)
                out.items.push_back(node(t->items[i], where + "[" + std::to_string(i) + "]"));
        } else if (const auto* c = std::get_if<dsc::Node_AR_Choice>(&n.arm)) {
            out.kind = NodeKind::Choice;
            for (std::size_t i = 0; i < c->arms.size(); ++i)
                out.items.push_back(node(c->arms[i], where + "/" + std::to_string(i)));
            out.plan = plan(c->plan, out.items.size(), where + ".plan");
        } else if (const auto* r = std::get_if<dsc::Node_AR_Local_reference>(&n.arm)) {
            out.kind = NodeKind::LocalRef;
            out.target = r->target;
        } else {
            const auto& ir = std::get<dsc::Node_AR_Imported_reference>(n.arm);
            out.kind = NodeKind::ImportedRef;
            if (const auto* doc = std::get_if<std::uint32_t>(&ir.document.arm))
                out.document = *doc;
            else
                out.common = true;
            out.target = ir.target;
            out.root = bytes(ir.root);
            out.subtree = bytes(ir.subtree);
        }
        d_.nodes[at] = std::move(out);
        return at;
    }

private:
    Document& d_;
};

inline Document document_of(const dsc::Document& x) {
    Document d;
    d.place = spelled(x.place);
    d.role = spelled(x.role);
    d.name_space = x.namespace_;
    d.c_namespace = x.c_namespace;
    d.module_name = x.module_name;
    d.model_id = x.model_id;
    d.root = bytes(x.root);
    d.source = x.source;
    for (const auto& i : x.implements) d.implements.push_back(bytes(i));
    Pools pools(d);
    for (const dsc::Declaration& y : x.declarations) {
        Declaration decl;
        if (const auto* m = std::get_if<dsc::Method_declaration>(&y.arm)) {
            decl.kind = "method";
            decl.name = m->name;
            decl.subtree = bytes(m->subtree);
            decl.request = m->request;
            decl.response = m->response;
            decl.sensitive_request = m->sensitive_request;
            decl.sensitive_response = m->sensitive_response;
        } else {
            const auto& b = std::get<dsc::Body_declaration>(y.arm);
            decl.kind = spelled(b.kind);
            decl.name = b.name;
            decl.subtree = bytes(b.subtree);
            decl.body = pools.node(b.body, x.namespace_ + ":" + b.name);
        }
        d.declarations.push_back(std::move(decl));
    }
    for (const dsc::C_macro& m : x.c_constants) d.c_constants.push_back(Macro{m.name, m.value});
    return d;
}

inline std::vector<Segment> path_of(const std::vector<dsc::Segment>& p) {
    std::vector<Segment> out;
    for (const dsc::Segment& s : p) {
        Segment g;
        if (const auto* f = std::get_if<dsc::Segment_AR_Field>(&s.arm)) {
            g.kind = Segment::Kind::Field;
            g.field = f->field;
        } else if (std::holds_alternative<dsc::Segment_AR_List_element>(s.arm)) {
            g.kind = Segment::Kind::ListElement;
        } else if (const auto* t = std::get_if<dsc::Segment_AR_Tuple_position>(&s.arm)) {
            g.kind = Segment::Kind::TuplePosition;
            g.index = t->index;
        } else {
            g.kind = Segment::Kind::ChoiceArm;
            g.index = std::get<dsc::Segment_AR_Choice_arm>(s.arm).index;
        }
        out.push_back(std::move(g));
    }
    return out;
}

inline std::vector<Member> members_of(const std::vector<dsc::C_member>& ms) {
    std::vector<Member> out;
    for (const dsc::C_member& m : ms) {
        Member x;
        x.name = m.name;
        x.raw = m.raw;
        x.role = spelled(m.role);
        x.ctype = m.ctype;
        x.array_size = m.array_size;
        x.by_pointer = m.by_pointer;
        x.element = m.element;
        x.target = m.target;
        x.list_target = m.list_target;
        x.recursive = m.recursive;
        x.path = path_of(m.path);
        out.push_back(std::move(x));
    }
    return out;
}

inline std::vector<Symbol> symbols_of(const std::vector<dsc::Symbol>& xs) {
    std::vector<Symbol> out;
    for (const dsc::Symbol& s : xs) out.push_back(Symbol{spelled(s.kind), s.name});
    return out;
}

inline std::vector<Case> cases_of(const std::vector<dsc::C_case>& cs) {
    std::vector<Case> out;
    for (const dsc::C_case& k : cs) out.push_back(Case{k.name, k.label, k.value, k.arm});
    return out;
}

inline CLayout layout_of(const dsc::C_layout& c) {
    CLayout out;
    out.stem = c.stem;
    out.headers = c.headers;
    for (const dsc::C_constraint& k : c.constraints) out.constraints.push_back(Macro{k.name, k.aliased});
    for (const dsc::C_def& x : c.defs) {
        CDef d;
        if (const auto* a = std::get_if<dsc::C_def_AR_Alias>(&x.arm)) {
            d.def = "alias";
            d.key = a->key;
            d.doc = a->doc;
            d.type_name = a->type_name;
            d.local_stem = a->local_stem;
            d.aliased = a->aliased;
            d.needs = a->needs;
        } else if (const auto* s = std::get_if<dsc::C_def_AR_Struct>(&x.arm)) {
            d.def = "struct";
            d.key = s->key;
            d.doc = s->doc;
            d.type_name = s->type_name;
            d.local_stem = s->local_stem;
            d.path = path_of(s->path);
            d.tag = s->tag;
            d.forward = s->forward;
            d.members = members_of(s->members);
        } else if (const auto* ch = std::get_if<dsc::C_def_AR_Choice>(&x.arm)) {
            d.def = "choice";
            d.key = ch->key;
            d.doc = ch->doc;
            d.type_name = ch->type_name;
            d.local_stem = ch->local_stem;
            d.path = path_of(ch->path);
            d.tag = ch->tag;
            d.forward = ch->forward;
            d.members = members_of(ch->members);
            d.kind_name = ch->kind_name;
            d.cases = cases_of(ch->cases);
        } else {
            const auto& e = std::get<dsc::C_def_AR_Enum>(x.arm);
            d.def = "enum";
            d.key = e.key;
            d.doc = e.doc;
            d.type_name = e.type_name;
            d.local_stem = e.local_stem;
            d.path = path_of(e.path);
            d.cases = cases_of(e.cases);
        }
        out.defs.push_back(std::move(d));
    }
    for (const dsc::C_doc_macro& m : c.macros) out.macros.push_back(CLayout::DocMacro{m.name, m.doc, m.value});
    for (const dsc::C_half& h : c.halves) out.halves.push_back(Half{h.name, h.doc, h.local_stem, members_of(h.members)});
    for (const dsc::C_method& m : c.methods) {
        CMethod x;
        x.component = m.component;
        x.name = m.name;
        x.bare = m.bare;
        x.request = m.request;
        x.response = m.response;
        x.doc = m.doc;
        x.fn_typedef = m.fn_typedef;
        x.call = m.call;
        for (const dsc::C_param& p : m.params)
            x.params.push_back(Param{p.name, p.ctype, spelled(p.role), p.array_size, p.member});
        out.methods.push_back(std::move(x));
    }
    for (const dsc::C_macro& m : c.module_constants) out.module_constants.push_back(Macro{m.name, m.value});
    out.module_symbols = symbols_of(c.module_symbols);
    return out;
}

}  // namespace reader

// [G1072] A description reader refuses a name that `describe` could not have written (A429-SC-01,
// A429-SC-04). Format version 1 types every name as plain text, and its schema language has no
// patterns, so a description that passes the format's schema may still carry any text where the
// renderer writes C++: an include line, a namespace, a class or member name, a C declaration, a comment
// line, a file name, or `describe.args`. Each text field of the format has one rule (Fable's table,
// `LCN-COMMON.md`), checked here, before anything is rendered; a refusal names the field. No description
// that `describe` writes is refused: format version 1 is unchanged, byte for byte.
namespace names {

enum class Rule : std::uint8_t {
    Segment,       // [SPEC INTERFACE §1.3 l.268-269] one schema identifier: `[a-z](_?[a-z0-9])*`
    Qualified,     // [SPEC INTERFACE §1.3 l.270] such segments joined by `.`
    Qualified128,  // the same, at most 128 bytes: a namespace, a bare method name, an event name (l.272, §1.4)
    Module,        // [SPEC RUNTIME §1.3] `[a-z][a-z0-9_]*`, at most 64 bytes, no `_call_` or `_publish_`;
                   // [SPEC INTERFACE §1.3] `logos_` only in a system description
    CIdent,        // a C identifier: `[A-Za-z_][A-Za-z0-9_]*`
    CType,         // `(const )?` a C identifier `(\*| const\*)*`
    Key,           // a qualified name, then optionally `#` and `[A-Za-z0-9_]+`
    Label,         // a C identifier, or decimal digits
    Headers,       // exactly `<stem>_types.h`, `logos_types.h`; the common schema's `logos_types.h` alone
    ModelId,       // the context's `commitment_model`
    Pin,           // this renderer's own pin of the same name (`sdk_pins`)
    Free,          // free text: written only through the escaping writer (`quoted`) or as bytes
    Unwritten,     // this renderer writes it nowhere; one that starts to must escape or re-derive it
};

// Every text field of the format, by its declaration (after `lcn.description.`) and field name. The
// test `refuse_names --complete` walks the format's schema and holds this table to it, both ways.
struct Entry {
    std::string_view field;
    Rule rule;
};

inline constexpr Entry kRules[] = {
    {"binding.module", Rule::Module},
    {"binding.module_c", Rule::CIdent},
    {"binding.async_api", Rule::CIdent},
    {"body_declaration.name", Rule::Qualified},
    {"c_case.name", Rule::CIdent},
    {"c_case.label", Rule::Label},
    {"c_constraint.name", Rule::CIdent},
    {"c_constraint.aliased", Rule::CType},
    {"c_def.key", Rule::Key},
    {"c_def.type_name", Rule::CIdent},
    {"c_def.local_stem", Rule::CIdent},
    {"c_def.aliased", Rule::CType},
    {"c_def.needs", Rule::Key},
    {"c_def.tag", Rule::CIdent},
    {"c_def.kind_name", Rule::CIdent},
    {"c_doc_macro.name", Rule::CIdent},
    {"c_doc_macro.value", Rule::Unwritten},
    {"c_half.name", Rule::Qualified},
    {"c_half.local_stem", Rule::CIdent},
    {"c_layout.stem", Rule::CIdent},
    {"c_layout.headers", Rule::Headers},
    {"c_macro.name", Rule::CIdent},
    {"c_macro.value", Rule::Unwritten},
    {"c_member.name", Rule::CIdent},
    {"c_member.raw", Rule::CIdent},
    {"c_member.ctype", Rule::CType},
    {"c_member.element", Rule::CType},
    {"c_member.target", Rule::Key},
    {"c_member.list_target", Rule::Key},
    {"c_method.component", Rule::CIdent},
    {"c_method.name", Rule::Qualified},
    {"c_method.bare", Rule::Qualified128},
    {"c_method.request", Rule::Qualified},
    {"c_method.response", Rule::Qualified},
    {"c_method.fn_typedef", Rule::CIdent},
    {"c_method.call", Rule::CIdent},
    {"c_param.name", Rule::CIdent},
    {"c_param.ctype", Rule::CType},
    {"configuration.root", Rule::Qualified},
    {"context.spec_revision", Rule::Pin},
    {"context.commitment_model", Rule::Pin},
    {"context.hash_profile", Rule::Pin},
    {"context.hash_suite", Rule::Pin},
    {"context.c_context_markers", Rule::CIdent},
    {"document.namespace", Rule::Qualified128},
    {"document.c_namespace", Rule::CIdent},
    {"document.module_name", Rule::Module},
    {"document.model_id", Rule::ModelId},
    {"document.source", Rule::Free},
    {"field.name", Rule::Segment},
    {"method_declaration.name", Rule::Qualified},
    {"method_declaration.request", Rule::Qualified},
    {"method_declaration.response", Rule::Qualified},
    {"node.target", Rule::Qualified},
    {"plan.field", Rule::Segment},
    {"plan_literal.value_text", Rule::Free},
    {"segment.field", Rule::Segment},
    {"surface_call.bare", Rule::Qualified128},
    {"surface_call.name", Rule::Qualified},
    {"surface_call.namespace", Rule::Qualified128},
    {"surface_call.request", Rule::Qualified},
    {"surface_call.response", Rule::Qualified},
    {"surface_emit.id", Rule::Qualified128},
    {"surface_emit.namespace", Rule::Qualified128},
    {"symbol.name", Rule::CIdent},
    {"text_literal.value_text", Rule::Free},
};

// The rule of field `field` of declaration `decl` (after `lcn.description.`), or null.
inline const Rule* rule_of(std::string_view decl, std::string_view field) noexcept {
    for (const Entry& e : kRules)
        if (e.field.size() == decl.size() + 1 + field.size() && e.field.starts_with(decl) &&
            e.field[decl.size()] == '.' && e.field.ends_with(field))
            return &e.rule;
    return nullptr;
}

inline bool lower(char c) noexcept { return c >= 'a' && c <= 'z'; }
inline bool digit(char c) noexcept { return c >= '0' && c <= '9'; }
inline bool word(char c) noexcept { return lower(c) || (c >= 'A' && c <= 'Z') || digit(c) || c == '_'; }

inline bool segment(std::string_view s) noexcept {
    if (s.empty() || !lower(s[0])) return false;
    for (std::size_t i = 1; i < s.size(); ++i) {
        if (s[i] == '_') {
            if (i + 1 == s.size() || s[i + 1] == '_') return false;
        } else if (!lower(s[i]) && !digit(s[i])) {
            return false;
        }
    }
    return true;
}

inline bool qualified(std::string_view s) noexcept {
    for (std::size_t at = 0;;) {
        const std::size_t dot = s.find('.', at);
        if (!segment(s.substr(at, dot == std::string_view::npos ? std::string_view::npos : dot - at))) return false;
        if (dot == std::string_view::npos) return true;
        at = dot + 1;
    }
}

inline bool c_ident(std::string_view s) noexcept {
    if (s.empty() || digit(s[0])) return false;
    for (char c : s)
        if (!word(c)) return false;
    return true;
}

inline bool c_type(std::string_view s) noexcept {
    if (s.starts_with("const ")) s.remove_prefix(6);
    std::size_t n = 0;
    while (n < s.size() && word(s[n])) ++n;
    if (!c_ident(s.substr(0, n))) return false;
    for (s.remove_prefix(n); !s.empty();) {
        if (s.starts_with("*")) {
            s.remove_prefix(1);
        } else if (s.starts_with(" const*")) {
            s.remove_prefix(7);
        } else {
            return false;
        }
    }
    return true;
}

inline bool key(std::string_view s) noexcept {
    const std::size_t hash = s.find('#');
    if (hash == std::string_view::npos) return qualified(s);
    const std::string_view tail = s.substr(hash + 1);
    if (!qualified(s.substr(0, hash)) || tail.empty()) return false;
    for (char c : tail)
        if (!word(c)) return false;
    return true;
}

inline bool label(std::string_view s) noexcept {
    if (c_ident(s)) return true;
    if (s.empty()) return false;
    for (char c : s)
        if (!digit(c)) return false;
    return true;
}

inline bool module(std::string_view s, bool system) noexcept {
    if (s.empty() || s.size() > 64 || !lower(s[0])) return false;
    for (char c : s)
        if (!lower(c) && !digit(c) && c != '_') return false;
    if (s.find("_call_") != std::string_view::npos || s.find("_publish_") != std::string_view::npos) return false;
    return system || !s.starts_with("logos_");
}

// A refused text as an error shows it: printable ASCII as itself, other bytes as `\xHH`, at most 80
// bytes of it.
inline std::string shown(std::string_view s) {
    static constexpr char hexd[] = "0123456789abcdef";
    std::string out = "\"";
    for (std::size_t i = 0; i < s.size() && i < 80; ++i) {
        const auto c = static_cast<unsigned char>(s[i]);
        if (c >= 0x20 && c < 0x7f && c != '"' && c != '\\') {
            out += static_cast<char>(c);
        } else {
            out += "\\x";
            out += hexd[c >> 4];
            out += hexd[c & 15];
        }
    }
    return out + (s.size() > 80 ? "\"..." : "\"");
}

// [IMPL] This renderer's pins: the context of the common schema's description the SDK is built with
// (the pinned logos-sdk-common's `logos_common.lcnbd`, compiled in), as the Rust SDK's reader takes its
// own from the common description it ships (`read.rs` `pins`). A description described under other
// pins is refused, naming the field (Fable's sec-a-reader review §2.3). Read once, without the checks
// that compare with it.
struct Pins {
    std::string spec_revision, commitment_model, hash_profile, hash_suite;
    Bytes common_root;
    std::uint64_t c_mapping_revision = 0;
};

inline const Pins& sdk_pins() {
    static const Pins pins = [] {
        const std::span<const std::uint8_t> bytes(kSdkCommonDescription);
        auto r = ::logos::sdk::decode<::lcn::description::Description>(bytes);
        if (!r) throw ReadError("the SDK's common description: not as the format's schema has it");
        const auto& c = r->context;
        return Pins{c.spec_revision, c.commitment_model, c.hash_profile, c.hash_suite, reader::bytes(c.common_root),
                    c.c_mapping_revision};
    }();
    return pins;
}

// The pin of a context text field.
inline const std::string& pin_of(std::string_view field) {
    const Pins& p = sdk_pins();
    if (field == "spec_revision") return p.spec_revision;
    if (field == "commitment_model") return p.commitment_model;
    if (field == "hash_profile") return p.hash_profile;
    return p.hash_suite;
}

// A context text `s` at `path` against its pin.
inline void check_pin(const std::string& path, std::string_view field, std::string_view s) {
    if (s != pin_of(field))
        throw ReadError(path + ": " + shown(s) + " is not this renderer's pin " + shown(pin_of(field)) + " [G1072]");
}

// [G1072] Every text of `root`, a description that passed the format's schema, against its rule. The
// walk follows the format's own schema tables, as the validator does, so it reaches every text field
// the description holds, and a field with no rule is refused too. It keeps its frames on the heap.
inline void check(const ::logos::sdk::cbor::Value& root) {
    namespace cbor = ::logos::sdk::cbor;
    namespace sch = ::logos::sdk::schema;
    const sch::Document& doc = ::logos::sdk::gen::doc_lcn_NS_description::document;
    constexpr std::string_view prefix = "lcn.description.";
    const cbor::Value* system = root.find("system");
    const bool is_system = system != nullptr && system->is(cbor::Kind::Bool) && system->as_bool();
    const cbor::Value* context = root.find("context");
    const cbor::Value* model = context != nullptr ? context->find("commitment_model") : nullptr;
    const std::string_view commitment_model = model != nullptr ? model->text_view() : std::string_view{};
    // The context's pins first, as each document's `model_id` is held to the context's model.
    for (const std::string_view f : {"spec_revision", "commitment_model", "hash_profile", "hash_suite"}) {
        const cbor::Value* t = context != nullptr ? context->find(f) : nullptr;
        if (t != nullptr && t->is(cbor::Kind::Text))
            check_pin("description.context." + std::string(f), f, t->text_view());
    }

    struct Item {
        std::uint32_t node;
        const cbor::Value* v;
        std::string path;
        std::string_view decl, field;
    };
    std::vector<Item> stack;
    const std::uint32_t top = sch::find_decl(doc, "lcn.description.description");
    stack.push_back(Item{doc.decls[top].body, &root, "description", "description", {}});
    while (!stack.empty()) {
        Item it = std::move(stack.back());
        stack.pop_back();
        const sch::Node& n = doc.nodes[it.node];
        switch (n.kind) {
        case sch::NodeKind::LocalRef: {
            const sch::Decl& to = doc.decls[n.child];
            stack.push_back(Item{to.body, it.v, std::move(it.path), to.name.substr(prefix.size()), {}});
            break;
        }
        case sch::NodeKind::Choice: {
            const std::uint32_t arm = sch::select(doc, n.child, *it.v);
            if (arm == sch::kNone) throw ReadError(it.path + ": not as the format's schema has it");
            stack.push_back(Item{doc.indices[n.first + arm], it.v, std::move(it.path), it.decl, it.field});
            break;
        }
        case sch::NodeKind::Map:
            for (std::uint32_t i = n.count; i-- > 0;) {
                const sch::Field& f = doc.fields[n.first + i];
                if (const cbor::Value* x = it.v->find(f.name))
                    stack.push_back(Item{f.node, x, it.path + "." + std::string(f.name), it.decl, f.name});
            }
            break;
        case sch::NodeKind::List:
            for (std::size_t i = it.v->items().size(); i-- > 0;)
                stack.push_back(Item{n.child, &it.v->items()[i], it.path + "[" + std::to_string(i) + "]", it.decl,
                                     it.field});
            break;
        case sch::NodeKind::Tuple:
            for (std::uint32_t i = n.count; i-- > 0;)
                stack.push_back(Item{doc.indices[n.first + i], &it.v->items()[i],
                                     it.path + "[" + std::to_string(i) + "]", it.decl, it.field});
            break;
        case sch::NodeKind::Primitive: {
            if (n.scalar != sch::Scalar::Tstr) break;
            const Rule* rule = rule_of(it.decl, it.field);
            if (rule == nullptr)
                throw ReadError(it.path + ": lcn.description." + std::string(it.decl) + "." + std::string(it.field) +
                                " has no rule in this reader [G1072]");
            const std::string_view s = it.v->text_view();
            const char* want = nullptr;
            switch (*rule) {
            case Rule::Segment:
                if (!segment(s))
                    want = "a schema identifier: a lowercase ASCII letter, then lowercase letters, digits and single "
                           "underscores, ending in a letter or digit (INTERFACE §1.3)";
                break;
            case Rule::Qualified:
                if (!qualified(s)) want = "a qualified schema name: schema identifiers joined by `.` (INTERFACE §1.3)";
                break;
            case Rule::Qualified128:
                if (!qualified(s) || s.size() > 128)
                    want = "a qualified schema name of at most 128 bytes: schema identifiers joined by `.` (INTERFACE "
                           "§1.3, §1.4)";
                break;
            case Rule::Module:
                if (!module(s, is_system))
                    want = is_system ? "a module name: [a-z][a-z0-9_]*, at most 64 bytes, without `_call_` or "
                                       "`_publish_` (RUNTIME §1.3)"
                                     : "a module name: [a-z][a-z0-9_]*, at most 64 bytes, without `_call_` or "
                                       "`_publish_` (RUNTIME §1.3), and not `logos_` outside a system description "
                                       "(INTERFACE §1.3)";
                break;
            case Rule::CIdent:
                if (!c_ident(s)) want = "a C identifier: [A-Za-z_][A-Za-z0-9_]*";
                break;
            case Rule::CType:
                if (!c_type(s))
                    want = "a C type: an optional `const `, a C identifier, then `*` or ` const*` any number of times";
                break;
            case Rule::Key:
                if (!key(s)) want = "a C def's key: a qualified schema name, optionally `#` and [A-Za-z0-9_]+";
                break;
            case Rule::Label:
                if (!label(s)) want = "a case label: a C identifier or decimal digits";
                break;
            case Rule::ModelId:
                if (s != commitment_model) want = "the context's commitment_model";
                break;
            case Rule::Pin:
                check_pin(it.path, it.field, s);
                break;
            case Rule::Headers:  // the whole list, after the walk
            case Rule::Free:
            case Rule::Unwritten:
                break;
            }
            if (want != nullptr) throw ReadError(it.path + ": " + shown(s) + " is not " + want + " [G1072]");
            break;
        }
        case sch::NodeKind::Literal:
        case sch::NodeKind::ImportedRef:
            break;
        }
    }
    // The C headers the description names, which the rendered header includes: the ones `describe` writes.
    const cbor::Value* c = root.find("c");
    const cbor::Value* documents = root.find("documents");
    const std::string stem(c->find("stem")->text_view());
    const cbor::Value* role = documents->items().size() == 1 ? documents->items()[0].find("role") : nullptr;
    const bool common = root.find("binding") == nullptr && role != nullptr && role->text_view() == "common";
    std::vector<std::string> want = {"logos_types.h"};
    if (!common) want.insert(want.begin(), stem + "_types.h");
    const std::vector<cbor::Value>& headers = c->find("headers")->items();
    bool same = headers.size() == want.size();
    for (std::size_t i = 0; same && i < want.size(); ++i) same = headers[i].text_view() == want[i];
    if (!same) {
        std::string list;
        for (const std::string& h : want) list += (list.empty() ? "" : ", ") + h;
        throw ReadError("description.c.headers: not exactly " + list + " [G1072]");
    }
}

}  // namespace names

// The declarations the description's names lead to, before anything is rendered. The renderer finds a
// declaration by its document and name, and reads its body as one of the kind it expects; construction
// writes no name of another kind (Fable's sec-a-reader review §2.1, §2.3; sec-a-cpp review §1, §6).
// The configuration document follows the description's documents, as the renderer numbers it.
//
// - [SPEC COMMITMENT §9.1 l.960, §3 l.207] Each document's declarations are in strictly ascending
//   order of name, bytewise, as construction writes them (common's `checkConstructed`). So no name is
//   declared twice, and every lookup finds the one declaration.
// - [SPEC COMMITMENT §3.1] [G153] Every reference names a type of a document the description holds, and
//   following references from a type's body reaches a node that is not a reference, or the common
//   schema, without coming back to a type: `a = b`, `b = a` has no value ("reference expansion yields
//   no finite structural outcome"), through local and imported references alike. The renderer follows
//   each reference to its end (`resolve_node`) and would never return from a cycle. Each declaration is
//   followed once: the walk remembers the declarations known to end.
// - [IMPL] The surface's calls and events, the C layout's defs, halves and methods, and the
//   configuration's root each name a declaration of the kind the renderer reads there.
inline void check_references(const Description& d) {
    using Decl = std::pair<std::size_t, std::size_t>;  // (document, declaration)
    const std::size_t count = d.documents.size() + (d.configuration ? 1 : 0);
    auto document = [&](std::size_t i) -> const Document& {
        return i < d.documents.size() ? d.documents[i] : d.configuration->document;
    };
    auto where = [&](std::size_t i) -> std::string {
        if (i < d.documents.size()) return "description.documents[" + std::to_string(i) + "]";
        return "description.configuration.document";
    };
    auto declaration = [&](const Decl& x) -> const Declaration& { return document(x.first).declarations[x.second]; };
    std::map<std::pair<std::size_t, std::string>, std::size_t> index;
    for (std::size_t di = 0; di < count; ++di) {
        const std::vector<Declaration>& decls = document(di).declarations;
        for (std::size_t j = 0; j < decls.size(); ++j) {
            if (j > 0 && !(decls[j - 1].name < decls[j].name))
                throw ReadError(where(di) + ".declarations[" + std::to_string(j) + "].name: " +
                                names::shown(decls[j].name) + " does not come after " +
                                names::shown(decls[j - 1].name) + ": declarations are in ascending order of name");
            index.emplace(std::pair{di, decls[j].name}, j);
        }
    }
    // The declaration `name` of document `di`, one of `kinds`. A refusal begins with `head`: the field
    // that names it and ": ", or the document and ": a reference to ".
    auto named = [&](const std::string& head, std::size_t di, const std::string& name,
                     std::initializer_list<std::string_view> kinds) -> Decl {
        if (di >= count)
            throw ReadError(head + names::shown(name) + " in document " + std::to_string(di) +
                            ", which the description has not");
        const auto it = index.find({di, name});
        if (it == index.end())
            throw ReadError(head + names::shown(name) + ", which " + where(di) + " does not declare");
        const Declaration& x = document(di).declarations[it->second];
        bool kind = false;
        for (const std::string_view k : kinds) kind = kind || x.kind == k;
        if (!kind || !x.body) {
            std::string want;
            for (const std::string_view k : kinds) want += std::string(want.empty() ? "" : " or ") + std::string(k);
            throw ReadError(head + names::shown(name) + ", which is a " + x.kind + ", not a " + want);
        }
        return {di, it->second};
    };
    // References: each names a type.
    auto followed = [](const Node& n) {
        return n.kind == NodeKind::LocalRef || (n.kind == NodeKind::ImportedRef && !n.common);
    };
    auto target = [&](std::size_t di, const Node& n) -> Decl {
        const std::string head = where(di) + ": a reference to ";
        if (n.kind != NodeKind::ImportedRef) return named(head, di, n.target, {"type"});
        // An imported type is in one of the description's documents, never the configuration.
        if (n.document >= d.documents.size())
            throw ReadError(head + names::shown(n.target) + " in document " + std::to_string(n.document) +
                            ", which the description has not");
        return named(head, n.document, n.target, {"type"});
    };
    for (std::size_t di = 0; di < count; ++di)
        for (const Node& n : document(di).nodes)
            if (followed(n)) (void)target(di, n);
    // No cycle. `ends`: the declarations whose chain of references is known to end.
    std::set<Decl> ends;
    for (std::size_t di = 0; di < count; ++di) {
        const std::vector<Declaration>& decls = document(di).declarations;
        for (std::size_t j = 0; j < decls.size(); ++j) {
            if (!decls[j].body || ends.count({di, j}) != 0) continue;
            std::vector<Decl> seen{{di, j}};
            std::map<Decl, std::size_t> at{{{di, j}, 0}};
            const Node* n = &document(di).nodes[*decls[j].body];
            std::size_t cd = di;
            while (followed(*n)) {
                const Decl t = target(cd, *n);
                if (ends.count(t) != 0) break;
                if (const auto again = at.find(t); again != at.end()) {
                    std::string cycle;
                    for (std::size_t k = again->second; k < seen.size(); ++k)
                        cycle += (cycle.empty() ? "" : ", ") + declaration(seen[k]).name;
                    throw ReadError(where(t.first) + ".declarations[" + std::to_string(t.second) + "]: the types " +
                                    cycle + " form a cycle of references [G153]");
                }
                at.emplace(t, seen.size());
                seen.push_back(t);
                cd = t.first;
                n = &document(cd).nodes[*declaration(t).body];
            }
            ends.insert(seen.begin(), seen.end());
        }
    }
    // The other names.
    for (std::size_t i = 0; i < d.surface_methods.size(); ++i) {
        const SurfaceCall& m = d.surface_methods[i];
        const std::string at = "description.surface.methods[" + std::to_string(i) + "]";
        (void)named(at + ".request: ", m.doc, m.request, {"method-request"});
        (void)named(at + ".response: ", m.doc, m.response, {"method-response"});
    }
    for (std::size_t i = 0; i < d.surface_events.size(); ++i)
        (void)named("description.surface.events[" + std::to_string(i) + "].id: ", d.surface_events[i].doc,
                    d.surface_events[i].id, {"event"});
    for (std::size_t i = 0; i < d.c.defs.size(); ++i) {
        const CDef& x = d.c.defs[i];
        (void)named("description.c.defs[" + std::to_string(i) + "].key: ", x.doc, x.key.substr(0, x.key.find('#')),
                    {"type", "method-request", "method-response", "event"});
    }
    for (std::size_t i = 0; i < d.c.halves.size(); ++i)
        (void)named("description.c.halves[" + std::to_string(i) + "].name: ", d.c.halves[i].doc, d.c.halves[i].name,
                    {"method-request", "method-response"});
    for (std::size_t i = 0; i < d.c.methods.size(); ++i) {
        const CMethod& m = d.c.methods[i];
        const std::string at = "description.c.methods[" + std::to_string(i) + "]";
        (void)named(at + ".request: ", m.doc, m.request, {"method-request"});
        (void)named(at + ".response: ", m.doc, m.response, {"method-response"});
    }
    if (d.configuration)
        (void)named("description.configuration.root: ", d.documents.size(), d.configuration->root, {"type"});
}

// [IMPL] The fields of the C layout the renderer writes a provider's C conversions, and a typed call's,
// from, against the schema, as common's C mapping (`cmap`) writes them (Fable's sec-a-cpp review,
// addendum; its repin-0113 review §3.1, §3.2). Runs after `check_references`, so every name here leads
// to a declaration of its kind. Not checked here (Fable's repin-0113 review §3.3, §6.2): the members'
// and cases' names, the `recursive` and `by_pointer` flags, a parameter's member index, a C type name
// used twice, and the roles a node's members have beyond these (a byte string def's first member, an
// optional field's presence member). Some of these can lead to a wrong memory access. `lcn-common
// describe --check` compares the whole description with what common writes.
// - Each C def stands for the node its key and path name, and its `def` is the one that node needs: a
//   map, list, tuple or byte string is a struct; a choice is a choice (the common error code's, an
//   enum), and each case names one of its arms; any other type is an alias.
// - Each member of a def or a half stands for a node at its path, and has what its role needs: an
//   array, a size equal to its fixed-size byte string's; a list, its element type and a count; a byte
//   string's pointer, its length; each at the same path.
// - A value member's C type, and a list member's element type, is the one its type has: following
//   the references from the member's node to their end, the struct or choice def of the node reached,
//   the fixed common struct of the common type reached, or the common empty byte string's or tuple's;
//   else a scalar's. The renderer picks a conversion by that name alone, and hands it the member as
//   `void*`.
// - A C method's request and response are those of the surface call of its bare name, which a typed
//   call takes its schema nodes from; a typed call's parameter for an array member has that member's
//   size, and only such a parameter has one.
inline void check_c_layout(const Description& d) {
    auto document = [&](std::size_t i) -> const Document& {
        return i < d.documents.size() ? d.documents[i] : d.configuration->document;
    };
    auto body = [&](std::size_t di, std::string_view name) -> std::uint32_t {
        for (const Declaration& x : document(di).declarations)
            if (x.name == name) return *x.body;
        throw ReadError("no declaration " + names::shown(std::string(name)));  // check_references has refused it
    };
    // The node `path` leads to from node `ni` of document `di`, or none.
    auto node_at = [&](std::size_t di, std::uint32_t ni,
                       const std::vector<Segment>& path) -> std::optional<std::uint32_t> {
        for (const Segment& seg : path) {
            const Node& n = document(di).nodes[ni];
            switch (seg.kind) {
                case Segment::Kind::Field: {
                    const auto f = std::find_if(n.fields.begin(), n.fields.end(),
                                                [&](const Field& x) { return x.name == seg.field; });
                    if (n.kind != NodeKind::Map || f == n.fields.end()) return std::nullopt;
                    ni = f->node;
                    break;
                }
                case Segment::Kind::ListElement:
                    if (n.kind != NodeKind::List) return std::nullopt;
                    ni = n.element;
                    break;
                case Segment::Kind::TuplePosition:
                case Segment::Kind::ChoiceArm:
                    if (n.kind != (seg.kind == Segment::Kind::TuplePosition ? NodeKind::Tuple : NodeKind::Choice) ||
                        seg.index >= n.items.size())
                        return std::nullopt;
                    ni = n.items[seg.index];
                    break;
            }
        }
        return ni;
    };
    auto bstr = [](const Node& n) { return n.kind == NodeKind::Primitive && n.scalar == "bstr"; };
    // Where a chain of references from node `ni` of document `di` ends: a node, or a common type.
    struct Reached {
        std::size_t doc = 0;
        std::uint32_t node = 0;
        std::optional<std::string> common;  // the common type's name
    };
    auto reach = [&](std::size_t di, std::uint32_t ni) -> Reached {
        for (;;) {  // check_references has refused a cycle
            const Node& n = document(di).nodes[ni];
            if (n.kind == NodeKind::ImportedRef && n.common) return Reached{0, 0, n.target};
            if (n.kind != NodeKind::LocalRef && n.kind != NodeKind::ImportedRef) return Reached{di, ni, std::nullopt};
            if (n.kind == NodeKind::ImportedRef) di = n.document;
            ni = body(di, n.target);
        }
    };
    // The struct and choice defs by C type, and the node each stands for.
    std::map<std::string, std::pair<std::size_t, std::uint32_t>> def_of_ctype;
    std::map<std::pair<std::size_t, std::uint32_t>, std::string> ctype_of_node;
    for (std::size_t i = 0; i < d.c.defs.size(); ++i) {
        const CDef& x = d.c.defs[i];
        if (x.def != "struct" && x.def != "choice") continue;
        const std::optional<std::uint32_t> ni = node_at(x.doc, body(x.doc, x.key.substr(0, x.key.find('#'))), x.path);
        if (!ni) throw ReadError("description.c.defs[" + std::to_string(i) + "].path: leads to no node of " +
                                 names::shown(x.key));
        def_of_ctype.emplace(x.type_name, std::pair{std::size_t{x.doc}, *ni});
        ctype_of_node.emplace(std::pair{std::size_t{x.doc}, *ni}, x.type_name);
    }
    // The common C structs a module's layout names without a def of its own (render.hpp
    // `is_common_c_struct`), and the common type each stands for: a declaration of the common schema
    // (whose own description has a def for it), or, with no name, an empty byte string or tuple.
    static const std::map<std::string, std::string, std::less<>> fixed = {
        {"logos_schema_commitment_t", "logos.schema_commitment"},
        {"logos_value_commitment_t", "logos.value_commitment"},
        {"logos_error_detail_t", "logos.error_detail"},
        {"logos_invalid_params_reason_t", "logos.invalid_params_reason"},
        {"logos_invalid_params_path_segment_t", "logos.invalid_params_path_segment"},
        {"logos_invalid_params_detail_t", "logos.invalid_params_detail"},
        {"logos_bstr_size_0_t", ""},
        {"logos_tuple_size_0_t", ""},
    };
    // The C type a value of node `ni` of document `di` has where the renderer converts it as an aggregate,
    // or "" for a scalar's.
    auto ctype_of = [&](std::size_t di, std::uint32_t ni) -> std::string {
        const Reached r = reach(di, ni);
        if (r.common) {
            for (const auto& [ct, name] : fixed)
                if (name == *r.common) return ct;
            return "";
        }
        if (const auto it = ctype_of_node.find({r.doc, r.node}); it != ctype_of_node.end()) return it->second;
        const Node& n = document(r.doc).nodes[r.node];
        if (bstr(n) && n.sized && n.max == 0) return "logos_bstr_size_0_t";
        if (n.kind == NodeKind::Tuple && n.items.empty()) return "logos_tuple_size_0_t";
        return "";
    };
    auto aggregate_ctype = [&](const std::string& ct) { return def_of_ctype.count(ct) != 0 || fixed.count(ct) != 0; };
    auto members = [&](const std::string& at, std::size_t di, std::uint32_t root, const std::vector<Member>& ms) {
        for (std::size_t j = 0; j < ms.size(); ++j) {
            const Member& m = ms[j];
            const std::string here = at + ".members[" + std::to_string(j) + "]";
            const std::optional<std::uint32_t> ni = node_at(di, root, m.path);
            if (!ni) throw ReadError(here + ".path: leads to no node of its type");
            const Node& n = document(di).nodes[*ni];
            auto beside = [&](std::string_view role) {
                return std::any_of(ms.begin(), ms.end(),
                                   [&](const Member& x) { return x.path == m.path && x.role == role; });
            };
            auto refuse = [&](const std::string& why) {
                throw ReadError(here + ": " + names::shown(m.role) + " " + why);
            };
            if (m.role == "array") {
                if (!m.array_size) refuse("member without its size");
                if (!bstr(n) || !n.sized || n.min != n.max || n.min != *m.array_size)
                    refuse("member of " + std::to_string(*m.array_size) + " bytes, for a node that is not a byte " +
                           "string of exactly that size");
            } else if (m.role == "list" || m.role == "count") {
                if (n.kind != NodeKind::List) refuse("member for a node that is not a list");
                if (m.role == "list" && !m.element) refuse("member without its element type");
                if (!beside(m.role == "list" ? "count" : "list"))
                    refuse("member without its " + std::string(m.role == "list" ? "count" : "list") + " member");
            } else if (m.role == "bytes" || m.role == "len") {
                if (!bstr(n)) refuse("member for a node that is not a byte string");
                if (!beside(m.role == "bytes" ? "len" : "bytes"))
                    refuse("member without its " + std::string(m.role == "bytes" ? "len" : "bytes") + " member");
            }
            // The C type the renderer picks a conversion by: the one of the type at the member's path.
            auto held = [&](const std::string& field, const std::string& ct, std::uint32_t node) {
                const std::string want = ctype_of(di, node);
                if ((aggregate_ctype(ct) || !want.empty()) && ct != want)
                    throw ReadError(here + "." + field + ": " + names::shown(ct) + ", and its type's is " +
                                    (want.empty() ? std::string("a scalar's") : names::shown(want)));
            };
            if (m.role == "value") held("ctype", m.ctype, *ni);
            if (m.role == "list" && m.element) held("element", *m.element, n.element);
        }
    };
    for (std::size_t i = 0; i < d.c.defs.size(); ++i) {
        const CDef& x = d.c.defs[i];
        const std::string at = "description.c.defs[" + std::to_string(i) + "]";
        const std::optional<std::uint32_t> ni = node_at(x.doc, body(x.doc, x.key.substr(0, x.key.find('#'))), x.path);
        if (!ni) throw ReadError(at + ".path: leads to no node of " + names::shown(x.key));
        const Node& n = document(x.doc).nodes[*ni];
        const bool aggregate = n.kind == NodeKind::Map || n.kind == NodeKind::List || n.kind == NodeKind::Tuple;
        const std::string want = aggregate || bstr(n) ? "struct" : n.kind == NodeKind::Choice ? "choice" : "alias";
        if (x.def != want && !(x.def == "enum" && want == "choice"))
            throw ReadError(at + ".def: " + names::shown(x.def) + ", and " + names::shown(x.key) + " needs " +
                            names::shown(want));
        for (std::size_t k = 0; k < x.cases.size(); ++k)
            if (x.cases[k].arm >= n.items.size())
                throw ReadError(at + ".cases[" + std::to_string(k) + "].arm: " + std::to_string(x.cases[k].arm) +
                                ", and the choice has " + std::to_string(n.items.size()) + " arms");
        members(at, x.doc, *ni, x.members);
    }
    for (std::size_t i = 0; i < d.c.halves.size(); ++i) {
        const Half& h = d.c.halves[i];
        members("description.c.halves[" + std::to_string(i) + "]", h.doc, body(h.doc, h.name), h.members);
    }
    for (std::size_t i = 0; i < d.c.methods.size(); ++i) {
        const CMethod& m = d.c.methods[i];
        // The surface call the renderer finds by its bare name (render.hpp `surface_call_for`).
        for (const SurfaceCall& sc : d.surface_methods) {
            if (sc.bare != m.bare) continue;
            if (sc.doc != m.doc || sc.request != m.request || sc.response != m.response)
                throw ReadError("description.c.methods[" + std::to_string(i) + "]: " + names::shown(m.bare) +
                                " has the request and response of document " + std::to_string(m.doc) + "'s " +
                                names::shown(m.request) + " and " + names::shown(m.response) +
                                ", and its surface call those of document " + std::to_string(sc.doc) + "'s " +
                                names::shown(sc.request) + " and " + names::shown(sc.response));
            break;
        }
        for (std::size_t k = 0; k < m.params.size(); ++k) {
            const Param& p = m.params[k];
            const std::string at = "description.c.methods[" + std::to_string(i) + "].params[" + std::to_string(k) + "]";
            const bool request = p.role == "request-member";
            const Member* member = nullptr;
            if ((request || p.role == "response-member") && p.member)
                for (const Half& h : d.c.halves)
                    if (h.doc == m.doc && h.name == (request ? m.request : m.response) && *p.member < h.members.size())
                        member = &h.members[*p.member];
            const bool array = member != nullptr && member->role == "array";
            if (array != p.array_size.has_value() || (array && *p.array_size != *member->array_size))
                throw ReadError(at + ".array_size: " + (p.array_size ? std::to_string(*p.array_size) : "none") +
                                ", and its member's is " +
                                (array ? std::to_string(*member->array_size) : std::string("none")));
        }
    }
}

// [G601] Reads `format` and `version` before anything else, and refuses any version but this
// renderer's one, naming both; then the whole description, checked against the format's schema, and
// [G1072] every text in it against its rule.
inline Description read(std::span<const std::uint8_t> bytes) {
    namespace cbor = ::logos::sdk::cbor;
    auto v = cbor::decode(bytes);
    if (!v) throw ReadError(std::string("not one Logos deterministic-CBOR item: ") + v.error().what);
    if (!v->is(cbor::Kind::Map)) throw ReadError("description: not a map");
    const cbor::Value* format = v->find("format");
    if (format == nullptr || !format->is(cbor::Kind::Text) || format->text_view() != kFormatName)
        throw ReadError(std::string("description.format: not \"") + kFormatName + "\"");
    const cbor::Value* version = v->find("version");
    if (version == nullptr || !version->is(cbor::Kind::Uint))
        throw ReadError("description.version: not an unsigned integer");
    if (version->arg() != kFormatVersion)
        throw ReadError("description.version: format version " + std::to_string(version->arg()) +
                        ", and this renderer accepts version " + std::to_string(kFormatVersion) + " only");
    auto r = ::logos::sdk::decode<::lcn::description::Description>(bytes);
    if (!r) throw ReadError(reader::path_text(r.error().path) + ": not as the format's schema has it");
    names::check(*v);
    const ::lcn::description::Description& x = *r;
    // [IMPL] The context's other pins, as the Rust SDK's reader and common's compare them.
    const names::Pins& pins = names::sdk_pins();
    if (reader::bytes(x.context.common_root) != pins.common_root)
        throw ReadError("description.context.common_root: not this renderer's pin, the common schema root " +
                        reader::hex_of(pins.common_root));
    if (x.context.c_mapping_revision != pins.c_mapping_revision)
        throw ReadError("description.context.c_mapping_revision: " + std::to_string(x.context.c_mapping_revision) +
                        " is not this renderer's pin " + std::to_string(pins.c_mapping_revision));
    Description d;
    d.format = kFormatName;
    d.version = kFormatVersion;
    d.context.spec_revision = x.context.spec_revision;
    d.context.commitment_model = x.context.commitment_model;
    d.context.hash_profile = x.context.hash_profile;
    d.context.hash_suite = x.context.hash_suite;
    d.context.common_root = reader::bytes(x.context.common_root);
    d.context.c_mapping_revision = x.context.c_mapping_revision;
    d.context.c_context_markers = x.context.c_context_markers;
    d.context.rc_schema_root.assign(kSdkRuntimeControlRoot, kSdkRuntimeControlRoot + sizeof(kSdkRuntimeControlRoot));
    d.system = x.system;
    if (x.binding) {
        Binding b;
        b.module = x.binding->module;
        b.module_c = x.binding->module_c;
        b.provider = x.binding->provider;
        b.exports = reader::symbols_of(x.binding->exports);
        b.async_api = x.binding->async_api;
        b.call_surface = x.binding->call_surface;
        b.accepts_admission_reference = x.binding->accepts_admission_reference;
        if (b.accepts_admission_reference && !b.provider)
            throw ReadError("description.binding.accepts_admission_reference: requires a provider module binding");
        d.binding = std::move(b);
    }
    for (const auto& doc : x.documents) d.documents.push_back(reader::document_of(doc));
    if (x.configuration) {
        Configuration c;
        c.document = reader::document_of(x.configuration->document);
        c.root = x.configuration->root;
        c.live = x.configuration->live;
        d.configuration = std::move(c);
    }
    for (const auto& m : x.surface.methods)
        d.surface_methods.push_back(SurfaceCall{m.bare, m.name, m.namespace_, m.request, m.response,
                                                reader::bytes(m.contract), m.doc, m.sensitive_request,
                                                m.sensitive_response});
    for (const auto& e : x.surface.events)
        d.surface_events.push_back(SurfaceEmit{e.id, e.namespace_, reader::bytes(e.contract), e.doc});
    d.c = reader::layout_of(x.c);
    check_references(d);
    check_c_layout(d);
    return d;
}

}  // namespace lcg

#endif  // LOGOS_CPP_GEN_READ_HPP
