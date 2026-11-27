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

#include <logos/sdk/cbor.hpp>
#include <logos/sdk/codec.hpp>

#include <array>
#include <cstdint>
#include <span>
#include <stdexcept>
#include <string>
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

    std::uint32_t plan(const dsc::Plan& p) {
        const auto at = static_cast<std::uint32_t>(d_.plans.size());
        d_.plans.emplace_back();
        Plan out;
        if (const auto* leaf = std::get_if<dsc::Plan_AR_Leaf>(&p.arm)) {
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
                if (b.next) br.next = plan(*b.next);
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
            out.plan = plan(c->plan);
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

// [G601] Reads `format` and `version` before anything else, and refuses any version but this
// renderer's one, naming both; then the whole description, checked against the format's schema.
inline Description read(std::span<const std::uint8_t> bytes) {
    namespace cbor = ::logos::sdk::cbor;
    {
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
    }
    auto r = ::logos::sdk::decode<::lcn::description::Description>(bytes);
    if (!r) throw ReadError(reader::path_text(r.error().path) + ": not as the format's schema has it");
    const ::lcn::description::Description& x = *r;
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
    d.system = x.system;
    if (x.binding) {
        Binding b;
        b.module = x.binding->module;
        b.module_c = x.binding->module_c;
        b.provider = x.binding->provider;
        b.exports = reader::symbols_of(x.binding->exports);
        b.async_api = x.binding->async_api;
        b.call_surface = x.binding->call_surface;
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
    return d;
}

}  // namespace lcg

#endif  // LOGOS_CPP_GEN_READ_HPP
