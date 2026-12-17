// tests/c2/refuse_names.cpp: the renderer's reader refuses a name `describe` could not have written,
// naming the field (G1072; A429-SC-01, A429-SC-04).
//
//   refuse_names --complete
//       the reader's rule table and the format's schema name the same text fields: every text field
//       has a rule, and every rule a field
//   refuse_names DESCRIPTION.lcnbd
//       the description reads; then each text field it holds (the first of each, by path) is set to
//       "x\ny" in turn: a free-text field still reads, any other field is refused, naming that field
//   refuse_names --cases DESCRIPTION.lcnbd...
//       named bad values (an include line, a path, a comment line, `describe.args`, a C declaration,
//       another pin), each refused for its field, and names the rule allows, each read; the context's
//       other pins (common root, C mapping revision) changed, each refused; then declarations
//       `describe` could not have written (`declaration_cases`: reference cycles, references to a
//       method or to nothing, a name declared twice, declarations out of order, a plan's arm out of
//       range, a call's request naming its response), each refused for its declaration, document or
//       field; typed calls without their parameters, and a type that is a list of itself, each refused by
//       the renderer; every case applies to at least one of the descriptions
//   refuse_names --fixtures MANIFEST
//       logos-sdk-common's bad-name fixtures (G1072): each description the manifest names (a line of
//       file, rule and field, tab-separated, beside the files) is refused for its field, and the
//       manifest names every .lcnbd beside it
#include "logos-cpp-gen/read.hpp"
#include "logos-cpp-gen/render.hpp"

#include <logos/sdk/cbor.hpp>

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace cbor = ::logos::sdk::cbor;
namespace sch = ::logos::sdk::schema;

namespace {

std::vector<std::uint8_t> read_file(const char* path) {
    std::ifstream f(path, std::ios::binary);
    return std::vector<std::uint8_t>((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}

// The path of a refusal: the text before its first ": ".
std::string refused_at(const std::string& what) { return what.substr(0, what.find(": ")); }

// The value at `path` (`a.b[2].c`, from the description's root), or null.
cbor::Value* at(cbor::Value& root, const std::string& path) {
    cbor::Value* v = &root;
    for (std::size_t i = 0; i < path.size() && v != nullptr;) {
        if (path[i] == '.') ++i;
        if (path[i] == '[') {
            const std::size_t end = path.find(']', i);
            const std::size_t n = std::stoul(path.substr(i + 1, end - i - 1));
            v = v->is(cbor::Kind::Array) && n < v->items().size() ? &v->items()[n] : nullptr;
            i = end + 1;
        } else {
            std::size_t end = path.find_first_of(".[", i);
            if (end == std::string::npos) end = path.size();
            v = v->is(cbor::Kind::Map) ? v->find_mut(path.substr(i, end - i)) : nullptr;
            i = end;
        }
    }
    return v;
}

// Reads `bytes`: the refusal's text, or "" when it reads.
std::string outcome(const std::vector<std::uint8_t>& bytes) {
    try {
        (void)lcg::read(bytes);
        return "";
    } catch (const lcg::ReadError& e) {
        return e.what();
    }
}

// Every text field of the format: a declaration's (after `lcn.description.`) text primitives, through
// lists, choices, tuples and inline maps, not through references.
std::set<std::string> schema_text_fields() {
    const sch::Document& doc = ::logos::sdk::gen::doc_lcn_NS_description::document;
    std::set<std::string> out;
    struct Item {
        std::uint32_t node;
        std::string field;
    };
    for (const sch::Decl& d : doc.decls) {
        const std::string decl(d.name.substr(std::string_view("lcn.description.").size()));
        std::vector<Item> stack{{d.body, ""}};
        while (!stack.empty()) {
            const Item it = stack.back();
            stack.pop_back();
            const sch::Node& n = doc.nodes[it.node];
            if (n.kind == sch::NodeKind::Map) {
                for (std::uint32_t i = 0; i < n.count; ++i)
                    stack.push_back({doc.fields[n.first + i].node, std::string(doc.fields[n.first + i].name)});
            } else if (n.kind == sch::NodeKind::List) {
                stack.push_back({n.child, it.field});
            } else if (n.kind == sch::NodeKind::Choice || n.kind == sch::NodeKind::Tuple) {
                for (std::uint32_t i = 0; i < n.count; ++i) stack.push_back({doc.indices[n.first + i], it.field});
            } else if (n.kind == sch::NodeKind::Primitive && n.scalar == sch::Scalar::Tstr) {
                out.insert(decl + "." + it.field);
            }
        }
    }
    return out;
}

int complete() {
    const std::set<std::string> fields = schema_text_fields();
    std::set<std::string> rules;
    for (const lcg::names::Entry& e : lcg::names::kRules) rules.insert(std::string(e.field));
    int fail = 0;
    for (const std::string& f : fields)
        if (!rules.contains(f)) {
            std::cerr << "lcn.description." << f << ": a text field with no rule in the reader\n";
            fail = 1;
        }
    for (const std::string& r : rules)
        if (!fields.contains(r)) {
            std::cerr << "lcn.description." << r << ": a rule for no text field of the format\n";
            fail = 1;
        }
    if (rules.size() != std::size(lcg::names::kRules)) {
        std::cerr << "a field with two rules\n";
        fail = 1;
    }
    if (fail == 0) std::cout << "the format's " << fields.size() << " text fields each have one rule\n";
    return fail;
}

// The fields `x\ny` may hold: free text, written only escaped, and texts the renderer writes nowhere.
bool free_text(const std::string& field) {
    for (const char* f : {"source", "value_text", "value"})
        if (field == f) return true;
    return false;
}

int sweep(const char* file) {
    const std::vector<std::uint8_t> bytes = read_file(file);
    if (const std::string e = outcome(bytes); !e.empty()) {
        std::cerr << file << ": does not read: " << e << "\n";
        return 1;
    }
    const cbor::Value root = *cbor::decode(bytes);
    // Each text leaf's path, the first of each shape (array indices left out).
    std::vector<std::pair<std::string, std::string>> leaves;  // path from the root, its last key
    std::set<std::string> shapes;
    struct Item {
        const cbor::Value* v;
        std::string path, shape, key;
    };
    std::vector<Item> stack{{&root, "", "", ""}};
    while (!stack.empty()) {
        const Item it = stack.back();
        stack.pop_back();
        if (it.v->is(cbor::Kind::Map)) {
            for (std::size_t i = it.v->entries().size(); i-- > 0;) {
                const cbor::Entry& e = it.v->entries()[i];
                const std::string k(e.key.text_view());
                stack.push_back({&e.value, it.path + (it.path.empty() ? "" : ".") + k, it.shape + "." + k, k});
            }
        } else if (it.v->is(cbor::Kind::Array)) {
            for (std::size_t i = it.v->items().size(); i-- > 0;)
                stack.push_back({&it.v->items()[i], it.path + "[" + std::to_string(i) + "]", it.shape + "[]", it.key});
        } else if (it.v->is(cbor::Kind::Text) && shapes.insert(it.shape).second) {
            leaves.emplace_back(it.path, it.key);
        }
    }
    int fail = 0, by_rule = 0, by_schema = 0, free = 0;
    for (const auto& [path, key] : leaves) {
        cbor::Value w = root;
        *at(w, path) = cbor::Value::text("x\ny");
        const std::string e = outcome(cbor::encode(w));
        const std::string field = "description." + path;
        if (free_text(key)) {
            if (!e.empty()) {
                std::cerr << file << ": " << field << " is free text, and `x\\ny` there is refused: " << e << "\n";
                fail = 1;
            }
            ++free;
            continue;
        }
        if (e.empty()) {
            std::cerr << file << ": " << field << " = `x\\ny` reads\n";
            fail = 1;
            continue;
        }
        const std::string where = refused_at(e);
        if (e.find("not as the format's schema has it") != std::string::npos &&
            (field == where || field.starts_with(where + ".") || field.starts_with(where + "["))) {
            ++by_schema;  // a literal of the format's schema
        } else if (where == field || (key == "headers" && where == "description.c.headers") ||
                   (key == "commitment_model" && where.ends_with(".model_id"))) {
            ++by_rule;
        } else {
            std::cerr << file << ": " << field << " = `x\\ny` refused for another field: " << e << "\n";
            fail = 1;
        }
    }
    if (fail == 0)
        std::cout << file << ": " << leaves.size() << " text fields: " << by_rule << " refused by their rule, "
                  << by_schema << " by the format's schema, " << free << " free\n";
    return fail;
}

// A plan leaf of `plan` (a description's plan map), or null.
cbor::Value* plan_leaf(cbor::Value& plan) {
    if (const cbor::Value* kind = plan.find("plan"); kind != nullptr && kind->text_view() == "leaf") return &plan;
    if (cbor::Value* branches = plan.find_mut("branches"); branches != nullptr)
        for (cbor::Value& b : branches->items())
            if (cbor::Value* next = b.find_mut("next"); next != nullptr)
                if (cbor::Value* leaf = plan_leaf(*next); leaf != nullptr) return leaf;
    return nullptr;
}

// Declarations `describe` could not have written, in the first document: its first two type
// declarations `a` and `b` changed, each case's change, and the start of the refusal it must give. The
// count of each case applied goes to `applied`.
// - [SPEC COMMITMENT §3.1] [G153] references: `a` and `b` naming each other, `a` naming itself, a
//   method, and a type no document declares;
// - [SPEC COMMITMENT §9.1] `a` declared twice, the second naming the first (Fable's sec-a-cpp review
//   §1), and two declarations out of order;
// - [IMPL] a plan's arm beyond the choice's arms (review §2), and a surface call whose request names
//   the method's response (review §6a).
int declaration_cases(const char* file, const cbor::Value& root, std::vector<int>& applied) {
    const cbor::Value* docs = root.find("documents");
    if (docs == nullptr || docs->items().empty()) return 0;
    const cbor::Value& doc0 = docs->items()[0];
    const std::vector<cbor::Value>& decls = doc0.find("declarations")->items();
    std::vector<std::size_t> types;
    std::string method;
    std::size_t chosen = decls.size();  // the first type whose body is a choice with a plan leaf
    for (std::size_t i = 0; i < decls.size(); ++i) {
        const std::string_view kind = decls[i].find("kind")->text_view();
        if (kind == "type") types.push_back(i);
        if (kind == "method" && method.empty()) method = decls[i].find("name")->text_view();
        if (kind == "type" && chosen == decls.size()) {
            cbor::Value body = *decls[i].find("body");
            if (cbor::Value* plan = body.find_mut("plan"); plan != nullptr && plan_leaf(*plan) != nullptr) chosen = i;
        }
    }
    if (types.size() < 2) return 0;
    const std::size_t a = types[0], b = types[1];
    const std::string an(decls[a].find("name")->text_view()), bn(decls[b].find("name")->text_view());
    const std::string doc = "description.documents[0]";
    const std::string at_a = doc + ".declarations[" + std::to_string(a) + "]";
    const cbor::Value* methods = root.find("surface")->find("methods");
    const bool call = methods != nullptr && !methods->items().empty();
    auto ref = [](const std::string& target) {
        std::vector<cbor::Entry> es;
        es.push_back(cbor::Entry{cbor::Value::text("node"), cbor::Value::text("local-reference")});
        es.push_back(cbor::Entry{cbor::Value::text("target"), cbor::Value::text(target)});
        return cbor::Value::map(std::move(es));
    };
    auto declarations = [](cbor::Value& w) -> std::vector<cbor::Value>& {
        return w.find_mut("documents")->items()[0].find_mut("declarations")->items();
    };
    struct DeclCase {
        std::string what;
        bool applies;
        std::function<void(cbor::Value&)> change;
        std::string refusal;
    };
    const std::string choice = chosen < decls.size() ? std::string(decls[chosen].find("name")->text_view()) : "";
    std::size_t arms = 0;
    if (!choice.empty()) arms = decls[chosen].find("body")->find("arms")->items().size();
    const std::vector<DeclCase> all = {
        {an + " = " + bn + ", " + bn + " = " + an, true,
         [&](cbor::Value& w) {
             *declarations(w)[a].find_mut("body") = ref(bn);
             *declarations(w)[b].find_mut("body") = ref(an);
         },
         at_a + ": the types " + an + ", " + bn + " form a cycle"},
        {an + " = " + an, true, [&](cbor::Value& w) { *declarations(w)[a].find_mut("body") = ref(an); },
         at_a + ": the types " + an + " form a cycle"},
        {an + " = " + method, !method.empty(),
         [&](cbor::Value& w) { *declarations(w)[a].find_mut("body") = ref(method); },
         doc + ": a reference to " + lcg::names::shown(method) + ", which is a method, not a type"},
        {an + " = x.nowhere", true, [&](cbor::Value& w) { *declarations(w)[a].find_mut("body") = ref("x.nowhere"); },
         doc + ": a reference to \"x.nowhere\", which " + doc + " does not declare"},
        {an + " declared again, naming itself", true,
         [&](cbor::Value& w) {
             std::vector<cbor::Value>& ds = declarations(w);
             cbor::Value again = ds[a];
             *again.find_mut("body") = ref(an);
             ds.insert(ds.begin() + static_cast<std::ptrdiff_t>(a) + 1, std::move(again));
         },
         doc + ".declarations[" + std::to_string(a + 1) + "].name: " + lcg::names::shown(an) + " does not come after " +
             lcg::names::shown(an)},
        {"the first two declarations swapped", true,
         [&](cbor::Value& w) { std::swap(declarations(w)[0], declarations(w)[1]); },
         doc + ".declarations[1].name: "},
        {choice + "'s plan naming arm " + std::to_string(arms), !choice.empty(),
         [&](cbor::Value& w) {
             cbor::Value* leaf = plan_leaf(*declarations(w)[chosen].find_mut("body")->find_mut("plan"));
             *leaf->find_mut("arm") = cbor::Value::uint(arms);
         },
         std::string(doc0.find("namespace")->text_view()) + ":" + choice + ".plan: a plan's arm " +
             std::to_string(arms) + ", and the choice has " + std::to_string(arms) + " arms"},
        {"surface.methods[0].request naming the response", call,
         [&](cbor::Value& w) {
             cbor::Value& m = w.find_mut("surface")->find_mut("methods")->items()[0];
             *m.find_mut("request") = *m.find("response");
         },
         "description.surface.methods[0].request: "},
    };
    applied.resize(all.size());
    int fail = 0;
    for (std::size_t i = 0; i < all.size(); ++i) {
        if (!all[i].applies) continue;
        cbor::Value w = root;
        all[i].change(w);
        ++applied[i];
        const std::string e = outcome(cbor::encode(w));
        if (!e.starts_with(all[i].refusal)) {
            std::cerr << file << ": " << all[i].what << ": " << (e.empty() ? "reads" : "refused as `" + e + "`")
                      << ", not as `" << all[i].refusal << "`\n";
            fail = 1;
        }
    }
    return fail;
}

struct Case {
    std::string path, value;
    bool refused;           // refused, naming `path` (or `where`), or read
    std::string where{};    // the field the refusal names, when not `path`
    bool not_system = false;
};

// [IMPL] A type that is a list of itself, `a = [* a]` (Fable's sec-a-cpp review §6 b): the first
// document's first list type made a list of itself, and named by an arm of its first choice of a type.
// The reader reads it, as the common schema allows it, and the renderer refuses it, naming the type.
// 0: refused so; 1: not; -1: no such list and choice.
int list_of_itself(const char* file, const cbor::Value& root) {
    cbor::Value w = root;
    if (w.find("documents")->items().empty()) return -1;
    std::vector<cbor::Value>& decls = w.find_mut("documents")->items()[0].find_mut("declarations")->items();
    cbor::Value *list = nullptr, *arm = nullptr;
    for (cbor::Value& x : decls) {
        cbor::Value* body = x.find_mut("body");
        if (x.find("kind")->text_view() != "type" || body == nullptr) continue;
        if (list == nullptr && body->find("node")->text_view() == "list") list = &x;
        if (arm == nullptr && body->find("node")->text_view() == "choice")
            for (cbor::Value& a : body->find_mut("arms")->items())
                if (a.find("node")->text_view() != "literal") {
                    arm = &a;
                    break;
                }
    }
    if (list == nullptr || arm == nullptr) return -1;
    const std::string name(list->find("name")->text_view());
    auto ref = [&] {
        std::vector<cbor::Entry> es;
        es.push_back(cbor::Entry{cbor::Value::text("node"), cbor::Value::text("local-reference")});
        es.push_back(cbor::Entry{cbor::Value::text("target"), cbor::Value::text(name)});
        return cbor::Value::map(std::move(es));
    };
    *list->find_mut("body")->find_mut("element") = ref();
    *arm = ref();
    const std::vector<std::uint8_t> bytes = cbor::encode(w);
    if (const std::string e = outcome(bytes); !e.empty()) {
        std::cerr << file << ": " << name << " as a list of itself is refused by the reader: " << e << "\n";
        return 1;
    }
    std::string e;
    try {
        (void)lcg::Renderer(lcg::read(bytes), "x.lcnbd").run();
    } catch (const lcg::RenderError& x) {
        e = x.what();
    }
    const std::string want = "the types " + name + " are a list of themselves through aliases alone";
    if (!e.starts_with(want)) {
        std::cerr << file << ": " << name << " as a list of itself: "
                  << (e.empty() ? "rendered" : "refused as `" + e + "`") << ", not as `" << want << "`\n";
        return 1;
    }
    return 0;
}

int cases(int argc, char** argv) {
    const std::vector<Case> all = {
        // A429-SC-04: the stem is a file name too.
        {"c.stem", "../../x", true},
        {"c.stem", "x/y", true},
        {"c.stem", "x.y", true},
        // An include line.
        {"c.headers[0]", "x.h\"\n#include <cstdlib>\n//", true, "c.headers"},
        // `describe.args` (c2.nix reads it with mapfile): a second argument.
        {"binding.module", "meter_module\n--system", true},
        {"configuration.root", "tuner.config\n--live-reconfiguration", true},
        // The module name grammar.
        {"binding.module", "logos_x", true, "", true},
        {"binding.module", "a_call_b", true},
        {"binding.module", "a_publish_b", true},
        {"binding.module", "A", true},
        {"binding.module", "a__b_", false},  // a module name may hold `__` and end in `_`
        {"binding.module_c", "x;y", true},
        // af8508c's comment lines: a newline ends the comment.
        {"surface.methods[0].bare", "m`\nstatic int x = f();\n//", true},
        {"surface.events[0].id", "e`\nstatic int x = f();\n//", true},
        // Names that become C++ names, namespaces and declarations.
        {"documents[0].c_namespace", "x::y", true},
        {"documents[0].namespace", "a.B", true},
        {"documents[0].declarations[0].name", "a..b", true},
        {"documents[0].model_id", "logos.commitment-model.other", true},
        // Names of declarations the description does not have (Fable's sec-a-cpp review §6a).
        {"surface.methods[0].response", "x.nowhere", true},
        {"surface.events[0].id", "x.nowhere", true},
        {"c.defs[0].key", "x.nowhere", true},
        {"c.halves[0].name", "x.nowhere", true},
        {"c.methods[0].request", "x.nowhere", true},
        {"configuration.root", "x.nowhere", true},
        // The context's pins: this renderer's own (common's fixture `pin.lcnbd` is the first).
        {"context.hash_suite", "logos.hash-profile.2026-08.choice-index", true},
        {"context.spec_revision", "0000000000000000000000000000000000000000", true},
        {"context.hash_profile", "logos.hash-profile.2026-09", true},
        {"context.commitment_model", "logos.commitment-model.2026-11", true},
        {"c.methods[0].params[0].ctype", "int; void f()", true},
        {"c.methods[0].params[0].ctype", "const const x", true},
        {"c.defs[0].type_name", "x y", true},
        {"c.defs[0].key", "a.b#", true},
        // Free text: written only escaped.
        {"documents[0].source", "x\n\"y\" */ \\", false},
    };
    std::vector<int> applied(all.size(), 0), declared;
    int fail = 0;
    for (int a = 2; a < argc; ++a) {
        const std::vector<std::uint8_t> bytes = read_file(argv[a]);
        const cbor::Value root = *cbor::decode(bytes);
        fail |= declaration_cases(argv[a], root, declared);
        const cbor::Value* system = root.find("system");
        for (std::size_t i = 0; i < all.size(); ++i) {
            const Case& c = all[i];
            if (c.not_system && system != nullptr && system->as_bool()) continue;
            cbor::Value w = root;
            cbor::Value* v = at(w, c.path);
            if (v == nullptr || !v->is(cbor::Kind::Text)) continue;
            *v = cbor::Value::text(c.value);
            ++applied[i];
            const std::string e = outcome(cbor::encode(w));
            const std::string want = "description." + (c.where.empty() ? c.path : c.where);
            if (c.refused && (e.empty() || refused_at(e) != want)) {
                std::cerr << argv[a] << ": " << c.path << " = " << lcg::names::shown(c.value) << ": "
                          << (e.empty() ? "reads" : "refused as `" + e + "`") << ", not refused for " << want << "\n";
                fail = 1;
            } else if (!c.refused && !e.empty()) {
                std::cerr << argv[a] << ": " << c.path << " = " << lcg::names::shown(c.value) << " is refused: " << e
                          << "\n";
                fail = 1;
            }
        }
    }
    for (std::size_t i = 0; i < all.size(); ++i)
        if (applied[i] == 0) {
            std::cerr << "case " << all[i].path << " = " << lcg::names::shown(all[i].value)
                      << " applies to none of the descriptions\n";
            fail = 1;
        }
    for (std::size_t i = 0; i < declared.size() || i == 0; ++i)
        if (i >= declared.size() || declared[i] == 0) {
            std::cerr << "declaration case " << i << " applies to none of the descriptions\n";
            fail = 1;
        }
    // The context's other pins, which are not texts.
    if (argc > 2) {
        const cbor::Value root = *cbor::decode(read_file(argv[2]));
        for (const char* field : {"common_root", "c_mapping_revision"}) {
            cbor::Value w = root;
            cbor::Value* v = w.find_mut("context")->find_mut(field);
            if (v->is(cbor::Kind::Bytes))
                *v = cbor::Value::bytes(std::vector<std::uint8_t>(32, 0));
            else
                *v = cbor::Value::uint(v->arg() + 1);
            const std::string e = outcome(cbor::encode(w));
            if (refused_at(e) != std::string("description.context.") + field) {
                std::cerr << argv[2] << ": another " << field << ": "
                          << (e.empty() ? "reads" : "refused as `" + e + "`") << "\n";
                fail = 1;
            }
        }
    }
    // [IMPL] A typed call's C parameters (Fable's sec-a-cpp review §6a): one without the module or
    // response-owner parameter, or with a member parameter that names no member, is refused by the
    // renderer, not followed into an empty pointer or optional.
    int typed = 0;
    for (int a = 2; a < argc; ++a) {
        const lcg::Description d = lcg::read(read_file(argv[a]));
        if (!d.binding) continue;
        for (std::size_t i = 0; i < d.c.methods.size(); ++i) {
            const lcg::CMethod& m = d.c.methods[i];
            bool exported = false;
            for (const lcg::Symbol& sym : d.binding->exports) exported = exported || (m.call && sym.name == *m.call);
            if (!exported) continue;
            for (std::size_t k = 0; k < m.params.size(); ++k) {
                const std::string& role = m.params[k].role;
                const bool member = role == "request-member" || role == "response-member";
                if (role != "module" && !member) continue;
                lcg::Description w = d;
                if (member)
                    w.c.methods[i].params[k].member.reset();
                else
                    w.c.methods[i].params.erase(w.c.methods[i].params.begin() + static_cast<std::ptrdiff_t>(k));
                const std::string want = member ? "names no member" : "no module or response-owner parameter";
                std::string e;
                try {
                    (void)lcg::Renderer(w, "x.lcnbd").run();
                } catch (const lcg::RenderError& x) {
                    e = x.what();
                }
                if (e.find(want) == std::string::npos) {
                    std::cerr << argv[a] << ": C method " << m.name << " without its " << role << " parameter: "
                              << (e.empty() ? "rendered" : "refused as `" + e + "`") << "\n";
                    fail = 1;
                }
                ++typed;
            }
        }
    }
    if (typed == 0) {
        std::cerr << "no typed call to take a parameter from\n";
        fail = 1;
    }
    int lists = 0;
    for (int a = 2; a < argc; ++a) {
        const int r = list_of_itself(argv[a], *cbor::decode(read_file(argv[a])));
        if (r >= 0) ++lists;
        if (r == 1) fail = 1;
    }
    if (lists == 0) {
        std::cerr << "no choice to name a type that is a list of itself\n";
        fail = 1;
    }
    // The description's file name goes into comment lines.
    if (argc > 2) {
        const lcg::Description d = lcg::read(read_file(argv[2]));
        for (const char* name : {"x.lcnbd\n#include <cstdlib>", "x */.lcnbd", "x\\.lcnbd", ""}) {
            try {
                (void)lcg::Renderer(d, name);
                std::cerr << "the file name " << lcg::names::shown(name) << " is rendered\n";
                fail = 1;
            } catch (const lcg::RenderError&) {
            }
        }
    }
    if (fail == 0)
        std::cout << all.size() << " cases, " << declared.size() << " declaration cases, " << typed
                  << " typed-call parameters and " << lists << " lists of themselves over " << argc - 2
                  << " descriptions, each applied\n";
    return fail;
}

// [DECISIONS G1072] logos-sdk-common's bad-name fixtures, as its manifest lists them.
int fixtures(const char* manifest) {
    const std::filesystem::path dir = std::filesystem::path(manifest).parent_path();
    std::ifstream in(manifest);
    if (!in) {
        std::cerr << manifest << ": cannot read it\n";
        return 2;
    }
    int fail = 0;
    std::set<std::string> listed;
    std::string line;
    while (std::getline(in, line)) {
        if (line.empty() || line.starts_with("#")) continue;
        const std::size_t a = line.find('\t'), b = line.find('\t', a == std::string::npos ? a : a + 1);
        if (a == std::string::npos || b == std::string::npos || line.find('\t', b + 1) != std::string::npos) {
            std::cerr << manifest << ": `" << line << "` is not file, rule and field\n";
            return 2;
        }
        const std::string file = line.substr(0, a), field = line.substr(b + 1);
        listed.insert(file);
        const std::string want = "description." + field + ": ";
        const std::string e = outcome(read_file((dir / file).c_str()));
        if (!e.starts_with(want)) {
            std::cerr << file << ": " << (e.empty() ? "reads" : "refused as `" + e + "`") << ", not for " << field
                      << "\n";
            fail = 1;
        }
    }
    for (const auto& f : std::filesystem::directory_iterator(dir))
        if (f.path().extension() == ".lcnbd" && listed.count(f.path().filename().string()) == 0) {
            std::cerr << f.path().filename().string() << ": not in the manifest\n";
            fail = 1;
        }
    if (listed.empty()) {
        std::cerr << manifest << ": no fixture\n";
        fail = 1;
    }
    if (fail == 0) std::cout << listed.size() << " bad-name fixtures, each refused for its field\n";
    return fail;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc == 2 && std::string(argv[1]) == "--complete") return complete();
    if (argc >= 3 && std::string(argv[1]) == "--cases") return cases(argc, argv);
    if (argc == 3 && std::string(argv[1]) == "--fixtures") return fixtures(argv[2]);
    if (argc == 2) return sweep(argv[1]);
    std::cerr << "usage: refuse_names --complete | DESCRIPTION.lcnbd | --cases DESCRIPTION.lcnbd... | --fixtures "
                 "MANIFEST\n";
    return 2;
}
