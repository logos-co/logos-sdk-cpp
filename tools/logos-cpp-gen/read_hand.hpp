// read_hand.hpp: the renderer's first description reader, written by hand against
// `description.cddl` (G602, Fable G5: the bootstrap). It decodes the file with the SDK's own codec,
// reads `format` and `version` first and refuses any version but 1, naming both, then reads every
// field strictly: a missing required key, an unknown key or a value of the wrong type is an error that
// names its path. It renders the format's own description: once for the bootstrap, and again each
// time the format changes in place (version 1 before the first push, G601); in the commit after, the
// generated reader replaces it again.
#ifndef LOGOS_CPP_GEN_READ_HAND_HPP
#define LOGOS_CPP_GEN_READ_HAND_HPP

#include "model.hpp"

#include <logos/sdk/cbor.hpp>

#include <cstdint>
#include <initializer_list>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace lcg::hand {

namespace cbor = logos::sdk::cbor;

struct ReadError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

class Obj {
public:
    Obj(const cbor::Value& v, std::string where) : v_(v), where_(std::move(where)) {
        if (!v.is(cbor::Kind::Map)) throw ReadError(where_ + ": not a map");
        for (const cbor::Entry& e : v.entries())
            if (!e.key.is(cbor::Kind::Text)) throw ReadError(where_ + ": a key that is not text");
    }

    // Every key of the map must be one of `keys`.
    void only(std::initializer_list<std::string_view> keys) const {
        for (const cbor::Entry& e : v_.entries()) {
            bool known = false;
            for (std::string_view k : keys) known = known || e.key.text_view() == k;
            if (!known) throw ReadError(where_ + ": unknown key " + std::string(e.key.text_view()));
        }
    }

    bool has(std::string_view k) const { return v_.find(k) != nullptr; }

    const cbor::Value& need(std::string_view k) const {
        const cbor::Value* x = v_.find(k);
        if (x == nullptr) throw ReadError(where_ + ": missing " + std::string(k));
        return *x;
    }

    std::string at(std::string_view k) const { return where_ + "." + std::string(k); }

    std::string text(std::string_view k) const { return text_of(need(k), at(k)); }
    std::optional<std::string> opt_text(std::string_view k) const {
        if (!has(k)) return std::nullopt;
        return text(k);
    }
    std::uint64_t uint(std::string_view k) const { return uint_of(need(k), at(k)); }
    std::uint32_t u32(std::string_view k) const {
        const std::uint64_t n = uint(k);
        if (n > 0xffffffffu) throw ReadError(at(k) + ": past uint32");
        return static_cast<std::uint32_t>(n);
    }
    bool boolean(std::string_view k) const {
        const cbor::Value& x = need(k);
        if (!x.is(cbor::Kind::Bool)) throw ReadError(at(k) + ": not a bool");
        return x.as_bool();
    }
    Bytes bytes(std::string_view k) const { return bytes_of(need(k), at(k)); }
    Bytes digest(std::string_view k) const {
        Bytes b = bytes(k);
        if (b.size() != 32) throw ReadError(at(k) + ": not 32 bytes");
        return b;
    }
    const std::vector<cbor::Value>& list(std::string_view k) const {
        const cbor::Value& x = need(k);
        if (!x.is(cbor::Kind::Array)) throw ReadError(at(k) + ": not an array");
        return x.items();
    }
    Obj obj(std::string_view k) const { return Obj(need(k), at(k)); }
    // `k` must be the literal text `lit`.
    void literal(std::string_view k, std::string_view lit) const {
        if (text(k) != lit) throw ReadError(at(k) + ": not \"" + std::string(lit) + "\"");
    }
    // `k` must be one of `allowed`.
    std::string one_of(std::string_view k, std::initializer_list<std::string_view> allowed) const {
        std::string t = text(k);
        for (std::string_view a : allowed)
            if (t == a) return t;
        throw ReadError(at(k) + ": unknown value \"" + t + "\"");
    }

    static std::string text_of(const cbor::Value& x, const std::string& where) {
        if (!x.is(cbor::Kind::Text) || !x.valid_utf8()) throw ReadError(where + ": not text");
        return std::string(x.text_view());
    }
    static std::uint64_t uint_of(const cbor::Value& x, const std::string& where) {
        if (!x.is(cbor::Kind::Uint)) throw ReadError(where + ": not an unsigned integer");
        return x.arg();
    }
    static Bytes bytes_of(const cbor::Value& x, const std::string& where) {
        if (!x.is(cbor::Kind::Bytes)) throw ReadError(where + ": not a byte string");
        return Bytes(x.data().begin(), x.data().end());
    }

private:
    const cbor::Value& v_;
    std::string where_;
};

inline std::string idx(const std::string& where, std::size_t i) { return where + "[" + std::to_string(i) + "]"; }

inline std::vector<std::string> texts(const Obj& o, std::string_view k) {
    std::vector<std::string> out;
    const auto& xs = o.list(k);
    for (std::size_t i = 0; i < xs.size(); ++i) out.push_back(Obj::text_of(xs[i], idx(o.at(k), i)));
    return out;
}

inline Literal literal_of(const Obj& o) {
    Literal l;
    const std::string s = o.one_of("scalar", {"bool", "uint64", "int64", "tstr"});
    if (s == "bool") {
        o.only({"scalar", "value_bool"});
        l.scalar = Literal::Scalar::Bool;
        l.value_bool = o.boolean("value_bool");
    } else if (s == "uint64") {
        o.only({"scalar", "value_unsigned"});
        l.scalar = Literal::Scalar::Uint64;
        l.value_unsigned = o.uint("value_unsigned");
    } else if (s == "int64") {
        o.only({"scalar", "value_signed"});
        l.scalar = Literal::Scalar::Int64;
        const cbor::Value& x = o.need("value_signed");
        if (x.is(cbor::Kind::Uint) && x.arg() <= 0x7fffffffffffffffull)
            l.value_signed = static_cast<std::int64_t>(x.arg());
        else if (x.is(cbor::Kind::Nint) && x.arg() <= 0x7fffffffffffffffull)
            l.value_signed = -1 - static_cast<std::int64_t>(x.arg());
        else
            throw ReadError(o.at("value_signed") + ": not an int64");
    } else {
        o.only({"scalar", "value_text"});
        l.scalar = Literal::Scalar::Tstr;
        l.value_text = o.text("value_text");
    }
    return l;
}

inline PlanLiteral plan_literal_of(const Obj& o) {
    PlanLiteral l;
    const std::string c = o.one_of("cbor", {"bool", "uint", "nint", "tstr"});
    if (c == "bool") {
        o.only({"cbor", "value_bool"});
        l.cbor = PlanLiteral::Cbor::Bool;
        l.value_bool = o.boolean("value_bool");
    } else if (c == "uint") {
        o.only({"cbor", "value_unsigned"});
        l.cbor = PlanLiteral::Cbor::Uint;
        l.value_unsigned = o.uint("value_unsigned");
    } else if (c == "nint") {
        o.only({"cbor", "value_negative"});
        l.cbor = PlanLiteral::Cbor::Nint;
        l.value_negative = o.uint("value_negative");
    } else {
        o.only({"cbor", "value_text"});
        l.cbor = PlanLiteral::Cbor::Tstr;
        l.value_text = o.text("value_text");
    }
    return l;
}

inline std::uint32_t plan_of(Document& d, const Obj& o) {
    Plan p;
    const std::string kind = o.one_of("plan", {"leaf", "test"});
    const auto at = static_cast<std::uint32_t>(d.plans.size());
    d.plans.emplace_back();
    if (kind == "leaf") {
        o.only({"plan", "arm"});
        p.leaf = true;
        p.arm = o.u32("arm");
    } else {
        o.only({"plan", "test", "field", "branches"});
        p.leaf = false;
        const std::string t = o.one_of("test", {"major type", "scalar literal", "tuple length", "map-field literal"});
        p.test = t == "major type"       ? Plan::Test::MajorType
                 : t == "scalar literal" ? Plan::Test::ScalarLiteral
                 : t == "tuple length"   ? Plan::Test::TupleLength
                                         : Plan::Test::FieldLiteral;
        p.field = o.opt_text("field");
        const auto& bs = o.list("branches");
        for (std::size_t i = 0; i < bs.size(); ++i) {
            Obj b(bs[i], idx(o.at("branches"), i));
            b.only({"outcome", "next"});
            Branch br;
            Obj oc = b.obj("outcome");
            const std::string k =
                oc.one_of("outcome", {"major", "literal", "length", "absent", "other", "not-applicable"});
            if (k == "major") {
                oc.only({"outcome", "major"});
                br.outcome.kind = Outcome::Kind::Major;
                const std::uint64_t m = oc.uint("major");
                if (m > 255) throw ReadError(oc.at("major") + ": past uint8");
                br.outcome.major = static_cast<std::uint8_t>(m);
            } else if (k == "literal") {
                oc.only({"outcome", "literal"});
                br.outcome.kind = Outcome::Kind::Literal;
                br.outcome.literal = plan_literal_of(oc.obj("literal"));
            } else if (k == "length") {
                oc.only({"outcome", "length"});
                br.outcome.kind = Outcome::Kind::Length;
                br.outcome.length = oc.uint("length");
            } else {
                oc.only({"outcome"});
                br.outcome.kind = k == "absent" ? Outcome::Kind::Absent
                                  : k == "other" ? Outcome::Kind::Other
                                                 : Outcome::Kind::NotApplicable;
            }
            if (b.has("next")) br.next = plan_of(d, b.obj("next"));
            p.branches.push_back(std::move(br));
        }
    }
    d.plans[at] = std::move(p);
    return at;
}

inline std::uint32_t node_of(Document& d, const Obj& o) {
    const auto at = static_cast<std::uint32_t>(d.nodes.size());
    d.nodes.emplace_back();
    Node n;
    const std::string k = o.one_of(
        "node", {"primitive", "literal", "map", "list", "tuple", "choice", "local-reference", "imported-reference"});
    if (k == "primitive") {
        o.only({"node", "scalar", "size"});
        n.kind = NodeKind::Primitive;
        n.scalar = o.one_of(
            "scalar", {"bool", "uint8", "uint16", "uint32", "uint64", "int8", "int16", "int32", "int64", "tstr", "bstr"});
        if (o.has("size")) {
            Obj s = o.obj("size");
            s.only({"min", "max"});
            n.sized = true;
            n.min = s.uint("min");
            n.max = s.uint("max");
        }
    } else if (k == "literal") {
        o.only({"node", "literal"});
        n.kind = NodeKind::Literal;
        n.literal = literal_of(o.obj("literal"));
    } else if (k == "map") {
        o.only({"node", "fields", "order"});
        n.kind = NodeKind::Map;
        const auto& fs = o.list("fields");
        for (std::size_t i = 0; i < fs.size(); ++i) {
            Obj f(fs[i], idx(o.at("fields"), i));
            f.only({"name", "optional", "node"});
            Field fl;
            fl.name = f.text("name");
            fl.optional = f.boolean("optional");
            fl.node = node_of(d, f.obj("node"));
            n.fields.push_back(std::move(fl));
        }
        const auto& os = o.list("order");
        for (std::size_t i = 0; i < os.size(); ++i) {
            const std::uint64_t x = Obj::uint_of(os[i], idx(o.at("order"), i));
            if (x >= n.fields.size()) throw ReadError(idx(o.at("order"), i) + ": no such field");
            n.order.push_back(static_cast<std::uint32_t>(x));
        }
        if (n.order.size() != n.fields.size()) throw ReadError(o.at("order") + ": not one index per field");
    } else if (k == "list") {
        o.only({"node", "element"});
        n.kind = NodeKind::List;
        n.element = node_of(d, o.obj("element"));
    } else if (k == "tuple") {
        o.only({"node", "items"});
        n.kind = NodeKind::Tuple;
        const auto& is = o.list("items");
        for (std::size_t i = 0; i < is.size(); ++i) n.items.push_back(node_of(d, Obj(is[i], idx(o.at("items"), i))));
    } else if (k == "choice") {
        o.only({"node", "arms", "plan"});
        n.kind = NodeKind::Choice;
        const auto& as = o.list("arms");
        for (std::size_t i = 0; i < as.size(); ++i) n.items.push_back(node_of(d, Obj(as[i], idx(o.at("arms"), i))));
        n.plan = plan_of(d, o.obj("plan"));
    } else if (k == "local-reference") {
        o.only({"node", "target"});
        n.kind = NodeKind::LocalRef;
        n.target = o.text("target");
    } else {
        o.only({"node", "document", "target", "root", "subtree"});
        n.kind = NodeKind::ImportedRef;
        const cbor::Value& doc = o.need("document");
        if (doc.is(cbor::Kind::Text)) {
            if (doc.text_view() != "common") throw ReadError(o.at("document") + ": not \"common\"");
            n.common = true;
        } else {
            n.document = o.u32("document");
        }
        n.target = o.text("target");
        n.root = o.digest("root");
        n.subtree = o.digest("subtree");
    }
    d.nodes[at] = std::move(n);
    return at;
}

inline Document document_of(const Obj& o) {
    o.only({"place", "role", "namespace", "c_namespace", "module_name", "model_id", "root", "source", "implements",
            "declarations", "c_constants"});
    Document d;
    d.place = o.one_of("place", {"primary", "interface", "supporting", "extends"});
    d.role = o.one_of("role", {"module", "interface", "supporting", "common"});
    d.name_space = o.text("namespace");
    d.c_namespace = o.text("c_namespace");
    d.module_name = o.opt_text("module_name");
    d.model_id = o.text("model_id");
    d.root = o.digest("root");
    d.source = o.text("source");
    const auto& im = o.list("implements");
    for (std::size_t i = 0; i < im.size(); ++i) {
        Bytes b = Obj::bytes_of(im[i], idx(o.at("implements"), i));
        if (b.size() != 32) throw ReadError(idx(o.at("implements"), i) + ": not 32 bytes");
        d.implements.push_back(std::move(b));
    }
    const auto& ds = o.list("declarations");
    for (std::size_t i = 0; i < ds.size(); ++i) {
        Obj x(ds[i], idx(o.at("declarations"), i));
        Declaration decl;
        decl.kind = x.one_of("kind", {"method", "type", "method-request", "method-response", "event"});
        if (decl.kind == "method") {
            x.only({"kind", "name", "subtree", "request", "response", "sensitive_request", "sensitive_response"});
            decl.request = x.text("request");
            decl.response = x.text("response");
            decl.sensitive_request = x.boolean("sensitive_request");
            decl.sensitive_response = x.boolean("sensitive_response");
        } else {
            x.only({"kind", "name", "subtree", "body"});
            decl.body = node_of(d, x.obj("body"));
        }
        decl.name = x.text("name");
        decl.subtree = x.digest("subtree");
        d.declarations.push_back(std::move(decl));
    }
    const auto& cs = o.list("c_constants");
    for (std::size_t i = 0; i < cs.size(); ++i) {
        Obj m(cs[i], idx(o.at("c_constants"), i));
        m.only({"name", "value"});
        d.c_constants.push_back(Macro{m.text("name"), m.text("value")});
    }
    return d;
}

inline std::vector<Segment> path_of(const Obj& o, std::string_view k) {
    std::vector<Segment> out;
    const auto& ss = o.list(k);
    for (std::size_t i = 0; i < ss.size(); ++i) {
        Obj s(ss[i], idx(o.at(k), i));
        Segment g;
        const std::string kind = s.one_of("segment", {"field", "list-element", "tuple-position", "choice-arm"});
        if (kind == "field") {
            s.only({"segment", "field"});
            g.kind = Segment::Kind::Field;
            g.field = s.text("field");
        } else if (kind == "list-element") {
            s.only({"segment"});
            g.kind = Segment::Kind::ListElement;
        } else {
            s.only({"segment", "index"});
            g.kind = kind == "tuple-position" ? Segment::Kind::TuplePosition : Segment::Kind::ChoiceArm;
            g.index = s.u32("index");
        }
        out.push_back(std::move(g));
    }
    return out;
}

inline std::vector<Member> members_of(const Obj& o) {
    std::vector<Member> out;
    const auto& ms = o.list("members");
    for (std::size_t i = 0; i < ms.size(); ++i) {
        Obj m(ms[i], idx(o.at("members"), i));
        m.only({"name", "raw", "role", "ctype", "array_size", "by_pointer", "element", "target", "list_target",
                "recursive", "path"});
        Member x;
        x.name = m.text("name");
        x.raw = m.text("raw");
        x.role = m.one_of("role", {"value", "presence", "bytes", "len", "list", "count", "array", "empty"});
        x.ctype = m.text("ctype");
        if (m.has("array_size")) x.array_size = m.uint("array_size");
        x.by_pointer = m.boolean("by_pointer");
        x.element = m.opt_text("element");
        x.target = m.opt_text("target");
        x.list_target = m.opt_text("list_target");
        x.recursive = m.boolean("recursive");
        x.path = path_of(m, "path");
        out.push_back(std::move(x));
    }
    return out;
}

inline std::vector<Symbol> symbols_of(const Obj& o, std::string_view k) {
    std::vector<Symbol> out;
    const auto& xs = o.list(k);
    for (std::size_t i = 0; i < xs.size(); ++i) {
        Obj s(xs[i], idx(o.at(k), i));
        s.only({"kind", "name"});
        out.push_back(Symbol{
            s.one_of("kind", {"name", "init", "destroy", "apply_configuration", "call_surface", "free", "dispatch", "call"}),
            s.text("name")});
    }
    return out;
}

inline std::vector<Macro> macros_of(const Obj& o, std::string_view k, std::string_view value_key) {
    std::vector<Macro> out;
    const auto& xs = o.list(k);
    for (std::size_t i = 0; i < xs.size(); ++i) {
        Obj m(xs[i], idx(o.at(k), i));
        m.only({"name", value_key});
        out.push_back(Macro{m.text("name"), m.text(value_key)});
    }
    return out;
}

inline CLayout layout_of(const Obj& o) {
    o.only({"stem", "headers", "constraints", "defs", "macros", "halves", "methods", "module_constants",
            "module_symbols"});
    CLayout c;
    c.stem = o.text("stem");
    c.headers = texts(o, "headers");
    c.constraints = macros_of(o, "constraints", "aliased");
    const auto& ds = o.list("defs");
    for (std::size_t i = 0; i < ds.size(); ++i) {
        Obj x(ds[i], idx(o.at("defs"), i));
        CDef d;
        d.def = x.one_of("def", {"alias", "struct", "choice", "enum"});
        auto cases = [&] {
            const auto& cs = x.list("cases");
            for (std::size_t j = 0; j < cs.size(); ++j) {
                Obj cc(cs[j], idx(x.at("cases"), j));
                cc.only({"name", "label", "value", "arm"});
                d.cases.push_back(Case{cc.text("name"), cc.text("label"), cc.u32("value"), cc.u32("arm")});
            }
        };
        if (d.def == "alias") {
            x.only({"def", "key", "doc", "type_name", "local_stem", "aliased", "needs"});
            d.aliased = x.text("aliased");
            d.needs = texts(x, "needs");
        } else if (d.def == "enum") {
            x.only({"def", "key", "doc", "path", "type_name", "local_stem", "cases"});
            d.path = path_of(x, "path");
            cases();
        } else {
            if (d.def == "struct")
                x.only({"def", "key", "doc", "path", "type_name", "local_stem", "tag", "forward", "members"});
            else
                x.only({"def", "key", "doc", "path", "type_name", "local_stem", "tag", "forward", "members", "kind_name",
                        "cases"});
            d.path = path_of(x, "path");
            d.tag = x.text("tag");
            d.forward = x.boolean("forward");
            d.members = members_of(x);
            if (d.def == "choice") {
                d.kind_name = x.text("kind_name");
                cases();
            }
        }
        d.key = x.text("key");
        d.doc = x.u32("doc");
        d.type_name = x.text("type_name");
        d.local_stem = x.text("local_stem");
        c.defs.push_back(std::move(d));
    }
    const auto& ms = o.list("macros");
    for (std::size_t i = 0; i < ms.size(); ++i) {
        Obj m(ms[i], idx(o.at("macros"), i));
        m.only({"name", "doc", "value"});
        c.macros.push_back(CLayout::DocMacro{m.text("name"), m.u32("doc"), m.text("value")});
    }
    const auto& hs = o.list("halves");
    for (std::size_t i = 0; i < hs.size(); ++i) {
        Obj h(hs[i], idx(o.at("halves"), i));
        h.only({"name", "doc", "local_stem", "members"});
        c.halves.push_back(Half{h.text("name"), h.u32("doc"), h.text("local_stem"), members_of(h)});
    }
    const auto& mt = o.list("methods");
    for (std::size_t i = 0; i < mt.size(); ++i) {
        Obj m(mt[i], idx(o.at("methods"), i));
        m.only({"component", "name", "bare", "request", "response", "doc", "fn_typedef", "call", "params"});
        CMethod x;
        x.component = m.text("component");
        x.name = m.text("name");
        x.bare = m.text("bare");
        x.request = m.text("request");
        x.response = m.text("response");
        x.doc = m.u32("doc");
        x.fn_typedef = m.text("fn_typedef");
        x.call = m.opt_text("call");
        const auto& ps = m.list("params");
        for (std::size_t j = 0; j < ps.size(); ++j) {
            Obj p(ps[j], idx(m.at("params"), j));
            p.only({"name", "ctype", "array_size", "role", "member"});
            Param q;
            q.name = p.text("name");
            q.ctype = p.text("ctype");
            if (p.has("array_size")) q.array_size = p.uint("array_size");
            q.role = p.one_of("role", {"module", "response-owner", "request", "response", "request-member",
                                       "response-member"});
            if (p.has("member")) q.member = p.u32("member");
            x.params.push_back(std::move(q));
        }
        c.methods.push_back(std::move(x));
    }
    c.module_constants = macros_of(o, "module_constants", "value");
    c.module_symbols = symbols_of(o, "module_symbols");
    return c;
}

// [G601] Reads `format` and `version` before anything else, and refuses any version but this
// renderer's one, naming both.
inline Description read(std::span<const std::uint8_t> bytes) {
    auto v = cbor::decode(bytes);
    if (!v) throw ReadError(std::string("not one Logos deterministic-CBOR item: ") + v.error().what);
    Obj o(*v, "description");
    const std::string format = o.text("format");
    if (format != kFormatName) throw ReadError("description.format: \"" + format + "\", not \"" + kFormatName + "\"");
    const std::uint64_t version = o.uint("version");
    if (version != kFormatVersion)
        throw ReadError("description.version: format version " + std::to_string(version) +
                        ", and this renderer accepts version " + std::to_string(kFormatVersion) + " only");
    o.only({"format", "version", "context", "system", "binding", "documents", "configuration", "surface", "c"});
    Description d;
    d.format = format;
    d.version = version;
    {
        Obj c = o.obj("context");
        c.only({"spec_revision", "commitment_model", "hash_profile", "hash_suite", "common_root",
                "c_mapping_revision", "c_context_markers"});
        d.context.spec_revision = c.text("spec_revision");
        d.context.commitment_model = c.text("commitment_model");
        d.context.hash_profile = c.text("hash_profile");
        d.context.hash_suite = c.text("hash_suite");
        d.context.common_root = c.digest("common_root");
        d.context.c_mapping_revision = c.u32("c_mapping_revision");
        d.context.c_context_markers = texts(c, "c_context_markers");
    }
    d.system = o.boolean("system");
    if (o.has("binding")) {
        Obj b = o.obj("binding");
        b.only({"module", "module_c", "provider", "exports", "async_api", "call_surface"});
        Binding x;
        x.module = b.text("module");
        x.module_c = b.text("module_c");
        x.provider = b.boolean("provider");
        x.exports = symbols_of(b, "exports");
        x.async_api = b.opt_text("async_api");
        if (b.has("call_surface")) x.call_surface = b.bytes("call_surface");
        d.binding = std::move(x);
    }
    const auto& docs = o.list("documents");
    for (std::size_t i = 0; i < docs.size(); ++i) d.documents.push_back(document_of(Obj(docs[i], idx(o.at("documents"), i))));
    if (o.has("configuration")) {
        Obj c = o.obj("configuration");
        c.only({"document", "root", "live"});
        Configuration x;
        x.document = document_of(c.obj("document"));
        x.root = c.text("root");
        x.live = c.boolean("live");
        d.configuration = std::move(x);
    }
    {
        Obj s = o.obj("surface");
        s.only({"methods", "events"});
        const auto& ms = s.list("methods");
        for (std::size_t i = 0; i < ms.size(); ++i) {
            Obj m(ms[i], idx(s.at("methods"), i));
            m.only({"bare", "name", "namespace", "request", "response", "contract", "doc", "sensitive_request",
                    "sensitive_response"});
            d.surface_methods.push_back(SurfaceCall{m.text("bare"), m.text("name"), m.text("namespace"),
                                                    m.text("request"), m.text("response"), m.digest("contract"),
                                                    m.u32("doc"), m.boolean("sensitive_request"),
                                                    m.boolean("sensitive_response")});
        }
        const auto& es = s.list("events");
        for (std::size_t i = 0; i < es.size(); ++i) {
            Obj e(es[i], idx(s.at("events"), i));
            e.only({"id", "namespace", "contract", "doc"});
            d.surface_events.push_back(SurfaceEmit{e.text("id"), e.text("namespace"), e.digest("contract"), e.u32("doc")});
        }
    }
    d.c = layout_of(o.obj("c"));
    return d;
}

}  // namespace lcg::hand

#endif  // LOGOS_CPP_GEN_READ_HAND_HPP
