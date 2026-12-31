// bridge.hpp: a host app's bridge in C++, from its `.bridge` file (`lcn-common bridge`; logos-sdk-common's
// docs/LCN-COMMON.md, DECISIONS G1420, G1421) and the descriptions of the contracts that it names.
//
// What is the same for every app is in `logos/sdk/host_bridge.hpp`. Written here is what differs: the class with one
// typed client for each binding, what each route request asks for, the Runtime Control methods that the app calls, and
// the module's factory. A request names exactly the file's lists, since the rules made from the same file allow exactly
// those: a Runtime refuses a route that asks for one method more.
//
// The descriptions can be other files than the ones that `lcn-common bridge` read, so each is held against the `.bridge`
// file here. Otherwise an old one would give a class whose calls the rules refuse.
#ifndef LOGOS_CPP_GEN_BRIDGE_HPP
#define LOGOS_CPP_GEN_BRIDGE_HPP

#include "read.hpp"
#include "render.hpp"

#include "gen/lcn_NS_bridge.hpp"

#include <logos/sdk/cbor.hpp>
#include <logos/sdk/codec.hpp>

#include <algorithm>
#include <array>
#include <cstdint>
#include <map>
#include <set>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace lcg::bridge {

using ::lcn::bridge::Binding;
using ::lcn::bridge::Binding_Reach;
using ::lcn::bridge::Bridge;

inline constexpr std::uint64_t kBridgeVersion = 1;
inline constexpr const char* kBridgeFormat = "logos-host-bridge";

// [IMPL] (DECISIONS G1420) The rules that `bridge.cddl` cannot express, as common's `checkBridge` has them.
inline void check(const Bridge& b) {
    namespace cbor = ::logos::sdk::cbor;
    // By the deterministic-CBOR bytes of two texts: a shorter one comes first.
    const auto before = [](const std::string& a, const std::string& c) {
        return a.size() != c.size() ? a.size() < c.size() : a < c;
    };
    const auto refuse = [](const std::string& why) { throw ReadError("bridge: " + why); };
    if (!names::module(b.module, false)) refuse("the module name " + names::shown(b.module) + " is not one");
    if (b.bindings.empty()) refuse("it has no binding");
    std::map<std::string, std::string> without_underscores;
    std::map<std::array<std::uint8_t, 32>, std::string> contracts;
    const auto ascending = [](const auto& xs) { return std::ranges::adjacent_find(xs, std::greater_equal<>()) == xs.end(); };
    for (std::size_t i = 0; i < b.bindings.size(); ++i) {
        const Binding& x = b.bindings[i];
        if (!names::segment(x.alias))
            refuse("the alias " + names::shown(x.alias) + " is not lowercase words joined by single underscores");
        if (i > 0 && !before(b.bindings[i - 1].alias, x.alias)) refuse("the bindings are not in the order of their aliases");
        std::string plain = x.alias;
        std::erase(plain, '_');
        if (const auto [at, fresh] = without_underscores.emplace(plain, x.alias); !fresh)
            refuse("the aliases " + at->second + " and " + x.alias + " differ only in underscores");
        if (const auto [at, fresh] = contracts.emplace(x.contract.schema_root, x.alias); !fresh)
            refuse("the bindings " + at->second + " and " + x.alias + " name one contract");
        if (x.methods.empty() && x.events.empty()) refuse("the binding " + x.alias + " has no method and no event");
        if (!ascending(x.methods) || !ascending(x.events))
            refuse("a list of the binding " + x.alias + " is not strictly ascending");
    }
    for (std::size_t i = 0; i < b.runtime_control.size(); ++i) {
        const std::string& m = b.runtime_control[i];
        if (m == "establish_route" || m == "renew_route" || m == "close_route")
            refuse("the bridge itself calls " + m + " for its routes, so the app does not name it");
        if (!names::segment(m)) refuse(names::shown(m) + " is not the bare name of a method");
        if (i > 0 && !before(b.runtime_control[i - 1], m)) refuse("the Runtime Control methods are not in order, each once");
    }
}

// The file, or a `ReadError`. Another version is refused by name, before the schema check.
inline Bridge read(std::span<const std::uint8_t> bytes) {
    namespace cbor = ::logos::sdk::cbor;
    const auto v = cbor::decode(bytes);
    const cbor::Value* format = v && v->is(cbor::Kind::Map) ? v->find("format") : nullptr;
    if (format == nullptr || !format->is(cbor::Kind::Text) || format->text_view() != kBridgeFormat)
        throw ReadError("bridge: not a bridge file");
    const cbor::Value* version = v->find("version");
    if (version == nullptr || !version->is(cbor::Kind::Uint) || version->arg() != kBridgeVersion)
        throw ReadError("bridge: a file of format version " +
                        (version != nullptr && version->is(cbor::Kind::Uint) ? std::to_string(version->arg()) : "?") +
                        ", and this renderer accepts version " + std::to_string(kBridgeVersion) + " only");
    auto r = ::logos::sdk::decode<Bridge>(bytes);
    if (!r) throw ReadError("bridge" + reader::path_text(r.error().path).substr(11) + ": not as the bridge format's schema has it");
    check(*r);
    return std::move(*r);
}

// A binding's description, as the command line gives it.
struct Given {
    std::string alias, file;
    Description description;
};

struct Written {
    std::string header_name, header, source_name, source;
};

// [IMPL] The accessors' names that the class has for itself: such an alias takes a trailing `_`, as a C++ keyword does.
inline std::string accessor(const std::string& alias) {
    static const std::set<std::string> own = {"binding", "calls", "create", "events", "on_worker", "runtime_control",
                                              "wait_ready", "wake"};
    return own.contains(alias) ? alias + "_" : Renderer::plain_name(alias);
}

inline std::string list_text(const std::vector<std::string>& names) {
    std::string out;
    for (const std::string& n : names) out += (out.empty() ? "`" : ", `") + n + "`";
    return out.empty() ? "none" : out;
}

// One comment, its names wrapped to the line length of the rest.
inline std::string comment(const std::string& text) {
    std::string out, line;
    std::size_t at = 0;
    while (at < text.size()) {
        const std::size_t end = std::min(text.find(' ', at), text.size());
        const std::string word = text.substr(at, end - at);
        if (!line.empty() && line.size() + 1 + word.size() > 112) {
            out += "    // " + line + "\n";
            line.clear();
        }
        line += (line.empty() ? "" : " ") + word;
        at = end + 1;
    }
    return out + "    // " + line + "\n";
}

// `source` is the `.bridge` file's name. `runtime_control` is the pinned `logos.runtime_control` description.
inline Written render(const Bridge& b, const std::string& source, const std::vector<Given>& given,
                      const Description& runtime_control) {
    const auto refuse = [&](const std::string& why) { throw RenderError(why); };
    if (!std::ranges::all_of(source, [](char c) { return names::word(c) || c == '.' || c == '+' || c == '-'; }))
        refuse("the bridge file's name is written into the rendered files' comments, so it holds only [A-Za-z0-9._+-]");

    // [IMPL] The names that `logos/sdk/host_bridge.hpp` has in the namespace of the module's class, and the classes in it.
    const std::string cls = Renderer::class_name(b.module);
    static const std::set<std::string> own = {
        "BindingState", "BridgeCallbacks", "BridgeOptions", "Call",         "Calls",       "Events",
        "HostBridge",   "RuntimeControl",  "State",         "Subscription", "WindowThread"};
    if (own.contains(cls)) refuse("the module cannot be called " + b.module + ": the SDK has a class " + cls + " of its own");

    struct Bound {
        const Binding* binding;
        Renderer::ClientFacts facts;
        std::vector<const Renderer::ClientFacts::Declared*> methods, events;  // the file's
        std::vector<std::string> other_methods, other_events;                 // the contract's others
        std::vector<std::string> marked;                                      // methods that may not leave the Runtime
    };
    std::vector<Bound> bound;
    std::map<std::string, std::string> classes;  // a client's name: its alias
    for (const Given& g : given) {
        if (std::ranges::none_of(b.bindings, [&](const Binding& x) { return x.alias == g.alias; }))
            refuse("no binding of " + source + " has the alias " + names::shown(g.alias));
        if (std::ranges::count(given, g.alias, &Given::alias) > 1) refuse("--bind:" + g.alias + " is given twice");
    }
    for (const Binding& x : b.bindings) {
        const std::string in = "the binding " + x.alias + ": ";
        const auto g = std::ranges::find(given, x.alias, &Given::alias);
        if (g == given.end()) refuse(in + "no description; give --bind:" + x.alias + "=DESCRIPTION.lcnbd");
        // [IMPL] Step 3 of the host app bridge: a route there needs a connection of its own first.
        if (x.reach == Binding_Reach::Open_admission) refuse(in + "the reach open-admission is not there yet in C++");
        // Both would be the header `<name>.hpp`.
        if (g->description.c.stem == b.module) refuse(in + g->file + " has the name of the bridge's own module, " + b.module);
        Bound o{&x, Renderer(g->description, g->file).client_facts(), {}, {}, {}, {}, {}};
        const Bytes contract(x.contract.schema_root.begin(), x.contract.schema_root.end());
        if (o.facts.contract != contract)
            refuse(in + g->file + " describes another contract (" + hex(o.facts.contract) + ") than " + source +
                   " was made from (" + hex(contract) + "); make both from one description");
        const auto pick = [&](const std::vector<std::array<std::uint8_t, 32>>& roots, const auto& declared, auto& to,
                              std::vector<std::string>& others, const char* kind) {
            for (const auto& root : roots)
                if (std::ranges::none_of(declared, [&](const auto& d) { return std::ranges::equal(d.root, root); }))
                    refuse(in + source + " names " + kind + " (" + hex(Bytes(root.begin(), root.end())) +
                           ") that its contract does not have");
            for (const auto& d : declared) {
                if (std::ranges::any_of(roots, [&](const auto& root) { return std::ranges::equal(d.root, root); })) {
                    to.push_back(&d);
                    // [DECISIONS G1421] A route to another Runtime carries no marked payload.
                    if (d.marked && x.reach != Binding_Reach::Local)
                        refuse(in + "the method " + d.name + " has a marked payload, which may not leave this Runtime");
                } else {
                    (d.marked && x.reach != Binding_Reach::Local ? o.marked : others).push_back(d.name);
                }
            }
        };
        pick(x.methods, o.facts.methods, o.methods, o.other_methods, "a method");
        pick(x.events, o.facts.events, o.events, o.other_events, "an event");
        if (const auto [at, fresh] = classes.emplace(o.facts.cls, x.alias); !fresh)
            refuse("the bindings " + at->second + " and " + x.alias + " have clients of one name, " + o.facts.cls +
                   ", for two contracts");
        bound.push_back(std::move(o));
    }
    std::vector<Renderer::CallFacts> calls;
    {
        std::vector<Renderer::CallFacts> known = Renderer(runtime_control, "logos_runtime_control.lcnbd").call_facts();
        for (const std::string& m : b.runtime_control) {
            const auto at = std::ranges::find(known, m, &Renderer::CallFacts::bare);
            if (at == known.end()) refuse("Runtime Control has no method " + names::shown(m));
            calls.push_back(*at);
        }
    }

    const std::string guard = "LOGOS_CPP_GEN_" + b.module + "_HOST_HPP";
    const std::string made = "generated by logos-cpp-gen from " + source + " (bridge format version 1). Do not edit.\n";
    Written w;
    w.header_name = b.module + "_host.hpp";
    w.source_name = b.module + "_host.cpp";

    std::string& h = w.header;
    h = "// " + w.header_name + ": " + made;
    h += "// The app's bridge `" + b.module + "`: what the app holds to call other modules (logos/sdk/host_bridge.hpp).\n"
         "#ifndef " + guard + "\n#define " + guard + "\n\n";
    h += "#include \"" + b.module + "_static.h\"\n";
    for (const Bound& x : bound) h += "#include \"" + x.facts.header + "\"\n";
    if (!calls.empty()) h += "#include <logos/sdk/gen/logos_runtime_control.hpp>\n";
    h += "#include <logos/sdk/host_bridge.hpp>\n\n#include <cstddef>\n#include <cstdint>\n#include <memory>\n"
         "#include <optional>\n#include <utility>\n\n";
    h += "namespace logos {\nnamespace host LOGOS_SDK_HIDDEN {\n\n";
    h += "class " + cls + " final : public HostBridge {\npublic:\n";
    h += "    // Before the Runtime starts, and once in a process: `NOT_READY` while it has one. Destroy it after\n"
         "    // `logos_runtime_wait_for_shutdown` has answered `LOGOS_OK`, and between the two let go of every client,\n"
         "    // subscription and prepared call that came from it. After any other answer leave all of it alone, and end the\n"
         "    // process with `std::_Exit`: the destructor may wait for ever then.\n";
    h += "    static ::logos::sdk::Result<std::unique_ptr<" + cls + ">> create(BridgeCallbacks callbacks = {},\n"
         "        BridgeOptions options = {});\n\n";
    h += "    // For `logos_runtime_register_binding`. A phone's app registers the table that `lcn-common static-table` makes.\n"
         "    const logos_runtime_native_binding_t& binding() const noexcept { return lcn_" + b.module +
         "_static_binding; }\n\n";
    h += "    // The bindings. Each is the contract's typed client, over a lease that the bridge keeps renewed. Ask for it at\n"
         "    // each use, and in a job of the bridge's worker inside that job: one from before a restart of the bridge's module\n"
         "    // answers `NOT_READY`, and so does each call while the module does not run.\n";
    for (std::size_t i = 0; i < bound.size(); ++i) {
        const Bound& x = bound[i];
        const auto named = [](const auto& xs) {
            std::vector<std::string> out;
            for (const auto* d : xs) out.push_back(d->name);
            return out;
        };
        h += "\n" + comment("`" + x.binding->alias + "`, " +
                            (x.binding->reach == Binding_Reach::Facade ? "on another Runtime behind the facade"
                                                                       : "in this Runtime") +
                            ". Methods: " + list_text(named(x.methods)) + ". Events: " + list_text(named(x.events)) + ".");
        if (!x.other_methods.empty() || !x.other_events.empty())
            h += comment("Refused, since " + source + " leaves them out: " +
                         (x.other_methods.empty() ? "" : "the methods " + list_text(x.other_methods)) +
                         (x.other_methods.empty() || x.other_events.empty() ? "" : "; ") +
                         (x.other_events.empty() ? "" : "the events " + list_text(x.other_events)) + ".");
        if (!x.marked.empty())
            h += comment("Left out, since their marked payloads may not leave this Runtime: " + list_text(x.marked) + ".");
        const std::string client = "::logos::client::" + x.facts.cls;
        h += "    " + client + " " + accessor(x.binding->alias) + "() const { return " + client + "(shared_->lease(" +
             std::to_string(i) + ")); }\n";
    }
    const std::string shared = "std::shared_ptr<::logos::host::detail::BridgeShared>";
    if (std::ranges::any_of(bound, [](const Bound& x) { return !x.methods.empty(); })) {
        const auto of = [](const Bound& x) { return Renderer::class_name(x.binding->alias) + "Calls"; };
        h += "\n    // Calls that make no thread wait: each returns at once, and what it gives is the call, which ends with it\n"
             "    // (`logos::host::Call`). `on_answer` gets the answer or the failure on another thread. `NOT_READY` at once while\n"
             "    // the route is renewed, also when it ends sooner than the call may take.\n";
        h += "    class Calls {\n    public:\n"
             "        explicit Calls(" + shared + " shared) noexcept : shared_(std::move(shared)) {}\n";
        for (std::size_t i = 0; i < bound.size(); ++i) {
            const Bound& x = bound[i];
            if (x.methods.empty()) continue;
            h += "\n        class " + of(x) + " {\n        public:\n"
                 "            explicit " + of(x) + "(" + shared + " shared) noexcept : shared_(std::move(shared)) {}\n";
            for (const auto* d : x.methods) {
                h += "            template <class OnAnswer>\n"
                     "            ::logos::sdk::Result<::logos::host::Call> " + d->call + "(const " + d->request + "& req,\n"
                     "                OnAnswer&& on_answer, std::optional<std::uint64_t> timeout_ms = std::nullopt) const {\n"
                     "                return shared_->call<::logos::client::" + x.facts.cls + ", " + d->response + ">(\n"
                     "                    " + std::to_string(i) + ", std::forward<OnAnswer>(on_answer),\n"
                     "                    [&req, timeout_ms](const auto& client, auto handler) {\n"
                     "                        return client." + d->prepare + "(req, timeout_ms, std::move(handler));\n"
                     "                    });\n            }\n";
            }
            h += "\n        private:\n            " + shared + " shared_;\n        };\n"
                 "        " + of(x) + " " + Renderer::plain_name(x.binding->alias) + "() const { return " + of(x) +
                 "(shared_); }\n";
        }
        h += "\n    private:\n        " + shared + " shared_;\n    };\n"
             "    Calls calls() const { return Calls(shared_); }\n";
    }
    if (std::ranges::any_of(bound, [](const Bound& x) { return !x.events.empty(); })) {
        const auto of = [](const Bound& x) { return Renderer::class_name(x.binding->alias) + "Events"; };
        h += "\n    // Subscriptions that make no thread wait: each returns at once, and what it gives ends at once\n"
             "    // (`logos::host::Subscription`). `on_event` and `on_end` run on other threads. The clients' own `subscribe_…`\n"
             "    // wait, and belong in a job of the bridge's worker.\n";
        h += "    class Events {\n    public:\n"
             "        explicit Events(" + shared + " shared) noexcept : shared_(std::move(shared)) {}\n";
        for (std::size_t i = 0; i < bound.size(); ++i) {
            const Bound& x = bound[i];
            if (x.events.empty()) continue;
            h += "\n        class " + of(x) + " {\n        public:\n"
                 "            explicit " + of(x) + "(" + shared + " shared) noexcept : shared_(std::move(shared)) {}\n";
            for (const auto* d : x.events) {
                // As the client's own function, whose name is made from the event's in the same way.
                const std::string fn = "subscribe_" + d->constant.substr(std::string("event_root_").size());
                h += "            template <class OnEvent>\n"
                     "            ::logos::sdk::Result<::logos::host::Subscription> " + fn + "(OnEvent&& on_event,\n"
                     "                ::logos::sdk::EndCallback on_end = {},\n"
                     "                std::size_t delivery_bound = ::logos::sdk::kMaxSubscriptionDeliveries) const {\n"
                     "                return shared_->subscribe<::logos::client::" + x.facts.cls + ">(\n"
                     "                    " + std::to_string(i) + ", std::forward<OnEvent>(on_event), std::move(on_end),\n"
                     "                    [delivery_bound](const auto& client, auto handler, ::logos::sdk::EndCallback end) {\n"
                     "                        return client." + fn + "(std::move(handler), std::move(end), delivery_bound);\n"
                     "                    });\n            }\n";
            }
            h += "\n        private:\n            " + shared + " shared_;\n        };\n"
                 "        " + of(x) + " " + Renderer::plain_name(x.binding->alias) + "() const { return " + of(x) +
                 "(shared_); }\n";
        }
        h += "\n    private:\n        " + shared + " shared_;\n    };\n"
             "    Events events() const { return Events(shared_); }\n";
    }
    if (!calls.empty()) {
        h += "\n    // The Runtime Control methods that " + source + " names. Each call blocks.\n";
        h += "    class RuntimeControl {\n    public:\n";
        for (const Renderer::CallFacts& c : calls) {
            const std::string flags = c.sensitive_request || c.sensitive_response
                                          ? std::string(", ") + (c.sensitive_request ? "true" : "false") + ", " +
                                                (c.sensitive_response ? "true" : "false")
                                          : "";
            h += "        ::logos::sdk::Result<" + c.response + "> " + c.fn + "(const " + c.request + "& req) const {\n";
            h += "            return shared_->runtime_control<" + c.request + ", " + c.response + ">(" + quoted(c.bare) +
                 ", req" + flags + ");\n        }\n";
        }
        h += "\n    private:\n        friend class " + cls + ";\n"
             "        explicit RuntimeControl(std::shared_ptr<::logos::host::detail::BridgeShared> shared) noexcept\n"
             "            : shared_(std::move(shared)) {}\n"
             "        std::shared_ptr<::logos::host::detail::BridgeShared> shared_;\n    };\n";
        h += "    RuntimeControl runtime_control() const { return RuntimeControl(shared_); }\n";
    }
    h += "\nprivate:\n    using HostBridge::HostBridge;\n};\n\n";
    h += "}  // namespace host\n}  // namespace logos\n\n#endif  // " + guard + "\n";

    std::string& s = w.source;
    s = "// " + w.source_name + ": " + made;
    s += "// The routes that the bridge `" + b.module + "` asks for, and its module.\n";
    s += "#include \"" + w.header_name + "\"\n\n#include \"" + b.module + ".hpp\"\n\n";
    s += "#include <array>\n#include <cstdint>\n#include <memory>\n#include <utility>\n#include <vector>\n\n";
    s += "namespace {\n\n";
    s += "// What each route asks for: exactly the lists of " + source + ", as the rules made from it allow no more.\n";
    s += "std::vector<::logos::host::detail::BindingSpec> bindings() {\n";
    s += "    std::vector<::logos::host::detail::BindingSpec> all(" + std::to_string(bound.size()) + ");\n";
    for (std::size_t i = 0; i < bound.size(); ++i) {
        const Bound& x = bound[i];
        const std::string at = "all[" + std::to_string(i) + "]";
        const auto access = [](const auto& xs) {
            std::string out = "Client::access({";
            for (std::size_t k = 0; k < xs.size(); ++k) out += (k > 0 ? ", " : "") + ("Client::" + xs[k]->constant);
            return out + "})";
        };
        s += "    {\n        using Client = ::logos::client::" + x.facts.cls + ";\n";
        s += "        static_assert(Client::contract_root == std::array<std::uint8_t, 32>" + bytes_init(x.facts.contract) +
             ",\n                      \"" + x.facts.header + " is the client of another contract than " + source +
             " has for `" + x.binding->alias + "`\");\n";
        s += "        " + at + ".alias = " + quoted(x.binding->alias) + ";\n";
        s += "        ::logos::sdk::RouteRequest& r = " + at + ".request;\n";
        s += "        r = Client::route_request();\n";
        s += "        r.access.methods = " + access(x.methods) + ";\n";
        s += "        r.access.publish_events = " + access(x.events) + ";\n";
        s += "        r.access.subscribe_events = r.access.publish_events;\n";
        if (x.binding->reach == Binding_Reach::Facade)
            s += "        " + at + ".handle_refused_hint = \"the listener's address may be missing from the app's rules\";\n";
        s += "    }\n";
    }
    s += "    return all;\n}\n\n}  // namespace\n\n";
    s += "namespace logos {\nnamespace host LOGOS_SDK_HIDDEN {\n\n";
    s += "::logos::sdk::Result<std::unique_ptr<" + cls + ">> " + cls + "::create(BridgeCallbacks callbacks, BridgeOptions options) {\n";
    s += "    auto shared = std::make_shared<detail::BridgeShared>(bindings(), std::move(callbacks), std::move(options));\n";
    s += "    if (auto taken = detail::slot_of<" + cls + ">().take(shared); !taken) {\n"
         "        return ::logos::sdk::unexpected(std::move(taken).error());\n    }\n";
    s += "    return std::unique_ptr<" + cls + ">(new " + cls + "(std::move(shared)));\n}\n\n";
    s += "}  // namespace host\n\nnamespace module LOGOS_SDK_HIDDEN {\n\n";
    s += "::logos::sdk::Result<std::unique_ptr<" + cls + "Base>> create_" + b.module +
         "(const ::logos::sdk::ModuleInit& init) {\n";
    s += "    using Bridge = ::logos::host::" + cls + ";\n";
    s += "    return ::logos::host::detail::BridgeModule<" + cls +
         "Base>::start(::logos::host::detail::slot_of<Bridge>(), init);\n}\n\n";
    s += "}  // namespace module\n}  // namespace logos\n";
    return w;
}

}  // namespace lcg::bridge

#endif  // LOGOS_CPP_GEN_BRIDGE_HPP
