// model.hpp: the renderer's model of a binding description (core's `codegen/description.cddl`,
// format version 1; stepSDK-plan.md §2.2, G601). It holds what the description holds, in its order:
// the renderer formats and never derives. A document's nodes are pooled in reading order (pre-order),
// so a node's index is its row in the generated tables.
#ifndef LOGOS_CPP_GEN_MODEL_HPP
#define LOGOS_CPP_GEN_MODEL_HPP

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace lcg {

inline constexpr std::uint64_t kFormatVersion = 1;
inline constexpr const char* kFormatName = "logos-binding-description";

using Bytes = std::vector<std::uint8_t>;

enum class NodeKind { Primitive, Literal, Map, List, Tuple, Choice, LocalRef, ImportedRef };

// A literal node's value (`lcn.description.literal`).
struct Literal {
    enum class Scalar { Bool, Uint64, Int64, Tstr } scalar = Scalar::Bool;
    bool value_bool = false;
    std::uint64_t value_unsigned = 0;
    std::int64_t value_signed = 0;
    std::string value_text;
};

// A plan's literal (`lcn.description.plan_literal`).
struct PlanLiteral {
    enum class Cbor { Bool, Uint, Nint, Tstr } cbor = Cbor::Bool;
    bool value_bool = false;
    std::uint64_t value_unsigned = 0;
    std::uint64_t value_negative = 0;
    std::string value_text;
};

struct Field {
    std::string name;
    bool optional = false;
    std::uint32_t node = 0;
};

struct Node {
    NodeKind kind = NodeKind::Primitive;
    std::string scalar;  // Primitive
    bool sized = false;
    std::uint64_t min = 0, max = 0;
    Literal literal;               // Literal
    std::vector<Field> fields;     // Map
    std::vector<std::uint32_t> order;
    std::uint32_t element = 0;     // List
    std::vector<std::uint32_t> items;  // Tuple items, Choice arms
    std::uint32_t plan = 0;        // Choice: the plan pool index
    std::string target;            // LocalRef, ImportedRef
    bool common = false;           // ImportedRef: document "common"
    std::uint32_t document = 0;    // ImportedRef: the declaring document's index
    Bytes root, subtree;           // ImportedRef
};

struct Outcome {
    enum class Kind { Major, Literal, Length, Absent, Other, NotApplicable } kind = Kind::Other;
    std::uint8_t major = 0;
    PlanLiteral literal;
    std::uint64_t length = 0;
};

struct Branch {
    Outcome outcome;
    std::optional<std::uint32_t> next;  // the plan pool index
};

struct Plan {
    bool leaf = true;
    std::uint32_t arm = 0;
    enum class Test { MajorType, ScalarLiteral, TupleLength, FieldLiteral } test = Test::MajorType;
    std::optional<std::string> field;
    std::vector<Branch> branches;
};

struct Declaration {
    std::string kind;  // "method", "type", "method-request", "method-response", "event"
    std::string name;
    Bytes subtree;
    std::optional<std::uint32_t> body;  // the node pool index; none for a method
    std::string request, response;      // method
    bool sensitive_request = false, sensitive_response = false;
};

struct Macro {
    std::string name, value;
};

struct Document {
    std::string place, role, name_space, c_namespace;
    std::optional<std::string> module_name;
    std::string model_id;
    Bytes root;
    std::string source;
    std::vector<Bytes> implements;
    std::vector<Declaration> declarations;
    std::vector<Macro> c_constants;
    std::vector<Node> nodes;
    std::vector<Plan> plans;
};

struct Context {
    std::string spec_revision, commitment_model, hash_profile, hash_suite;
    Bytes common_root;
    std::uint64_t c_mapping_revision = 0;
    std::vector<std::string> c_context_markers;
    Bytes rc_schema_root;  // pinned logos.runtime_control schema_root (INTERFACE §5.2)
};

struct Symbol {
    std::string kind, name;
};

struct Binding {
    std::string module, module_c;
    bool provider = false;
    std::vector<Symbol> exports;
    std::optional<std::string> async_api;
    std::optional<Bytes> call_surface;
    bool accepts_admission_reference = false;
};

struct Configuration {
    Document document;
    std::string root;
    bool live = false;
};

struct SurfaceCall {
    std::string bare, name, name_space, request, response;
    Bytes contract;
    std::uint32_t doc = 0;
    bool sensitive_request = false, sensitive_response = false;
};

struct SurfaceEmit {
    std::string id, name_space;
    Bytes contract;
    std::uint32_t doc = 0;
};

struct Segment {
    enum class Kind { Field, ListElement, TuplePosition, ChoiceArm } kind = Kind::Field;
    std::string field;
    std::uint32_t index = 0;
    bool operator==(const Segment&) const = default;
};

struct Member {
    std::string name, raw, role, ctype;
    std::optional<std::uint64_t> array_size;
    bool by_pointer = false;
    std::optional<std::string> element, target, list_target;
    bool recursive = false;
    std::vector<Segment> path;
};

struct Case {
    std::string name, label;
    std::uint32_t value = 0, arm = 0;
};

struct CDef {
    std::string def;  // "alias", "struct", "choice", "enum"
    std::string key;
    std::uint32_t doc = 0;
    std::string type_name;
    std::string local_stem;           // INTERFACE §2.1's stem after `<c_namespace>_` (F8)
    std::string aliased;              // alias
    std::vector<std::string> needs;   // alias
    std::vector<Segment> path;        // struct, choice, enum
    std::string tag;
    bool forward = false;
    std::vector<Member> members;
    std::string kind_name;            // choice
    std::vector<Case> cases;          // choice, enum
};

struct Half {
    std::string name;
    std::uint32_t doc = 0;
    std::string local_stem;  // its capitalized local declaration name (F8)
    std::vector<Member> members;
};

struct Param {
    std::string name, ctype, role;
    std::optional<std::uint64_t> array_size;
    std::optional<std::uint32_t> member;
};

struct CMethod {
    std::string component, name, bare, request, response;
    std::uint32_t doc = 0;
    std::string fn_typedef;
    std::optional<std::string> call;
    std::vector<Param> params;
};

struct CLayout {
    std::string stem;
    std::vector<std::string> headers;
    std::vector<Macro> constraints;  // name, aliased
    std::vector<CDef> defs;
    struct DocMacro {
        std::string name;
        std::uint32_t doc = 0;
        std::string value;
    };
    std::vector<DocMacro> macros;
    std::vector<Half> halves;
    std::vector<CMethod> methods;
    std::vector<Macro> module_constants;
    std::vector<Symbol> module_symbols;
};

struct Description {
    std::string format;
    std::uint64_t version = 0;
    Context context;
    bool system = false;
    std::optional<Binding> binding;
    std::vector<Document> documents;
    std::optional<Configuration> configuration;
    std::vector<SurfaceCall> surface_methods;
    std::vector<SurfaceEmit> surface_events;
    CLayout c;
};

}  // namespace lcg

#endif  // LOGOS_CPP_GEN_MODEL_HPP
