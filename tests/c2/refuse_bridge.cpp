// tests/c2/refuse_bridge.cpp: what `logos-cpp-gen bridge` refuses, and with which words.
//
//   refuse_bridge APP.bridge DESCRIPTIONS
//
// APP.bridge is common's own example: `meter`, `probe`, `sensor`, `ledger` behind the facade and `far_beacon` by Open
// Admission. It reads as it is. Each case below changes one thing in it, or in what the command line gives, and names
// the words of the refusal, so that a rule which is gone shows as a case that goes through.
#include "logos-cpp-gen/bridge.hpp"

#include <algorithm>
#include <cstdint>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <string>
#include <utility>
#include <vector>

namespace {

namespace cbor = ::logos::sdk::cbor;
using lcg::bridge::Bridge;
using lcg::bridge::Given;
using Bytes = std::vector<std::uint8_t>;

int g_cases = 0, g_failed = 0;

Bytes file(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    return Bytes((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}

void refused(const std::string& what, const std::string& words, const std::function<void()>& run) {
    ++g_cases;
    std::string said;
    try {
        run();
        said = "(not refused)";
    } catch (const std::exception& e) {
        said = e.what();
        if (said.find(words) != std::string::npos) return;
    }
    ++g_failed;
    std::cerr << what << ": " << said << "\n    not with: " << words << "\n";
}

// The file's bytes with one of its map's values replaced, or its key removed.
Bytes with(const Bytes& bytes, std::string_view key, std::optional<cbor::Value> value) {
    cbor::Value v = std::move(*cbor::decode(bytes));
    auto& entries = v.entries();
    for (auto e = entries.begin(); e != entries.end(); ++e) {
        if (e->key.text_view() != key) continue;
        if (value) {
            e->value = std::move(*value);
        } else {
            entries.erase(e);
        }
        break;
    }
    return cbor::encode(v);
}

}  // namespace

int main(int argc, char** argv) {
    if (argc != 3) {
        std::cerr << "usage: refuse_bridge APP.bridge DESCRIPTIONS\n";
        return 2;
    }
    const Bytes bytes = file(argv[1]);
    Bridge whole;
    try {
        whole = lcg::bridge::read(bytes);
    } catch (const std::exception& e) {
        std::cerr << argv[1] << ": does not read: " << e.what() << "\n";
        return 1;
    }
    const auto at = [](Bridge& b, std::string_view alias) -> lcg::bridge::Binding& {
        return *std::ranges::find(b.bindings, alias, &lcg::bridge::Binding::alias);
    };

    // The file's own form.
    const auto read = [](const std::string& what, const std::string& words, const Bytes& b) {
        refused(what, words, [&] { (void)lcg::bridge::read(b); });
    };
    read("no file", "not a bridge file", {});
    read("no CBOR map", "not a bridge file", {0x01});
    read("a description", "not a bridge file", file(std::string(argv[2]) + "/meter_module.lcnbd"));
    for (const std::uint64_t version : {std::uint64_t{0}, std::uint64_t{2}, std::uint64_t{1} << 32})
        read("version " + std::to_string(version),
             "format version " + std::to_string(version) + ", and this renderer accepts version 1 only",
             with(bytes, "version", cbor::Value::uint(version)));
    read("no version", "format version ?", with(bytes, "version", std::nullopt));
    read("no module", "not as the bridge format's schema has it", with(bytes, "module", std::nullopt));
    read("bindings that are none", "not as the bridge format's schema has it",
         with(bytes, "bindings", cbor::Value::uint(1)));

    // The rules that its schema cannot express.
    const auto rule = [&](const std::string& what, const std::string& words, const std::function<void(Bridge&)>& change) {
        Bridge b = whole;
        change(b);
        read(what, words, ::logos::sdk::encode_unchecked(b));
    };
    for (const char* name : {"App", "logos_bridge", "a_call_b", "a_publish_b", "a-b"})
        rule(std::string("module ") + name, "the module name", [&](Bridge& b) { b.module = name; });
    for (const std::size_t n : {0, 65})
        rule("a module name of " + std::to_string(n) + " bytes", "bridge.module: not as the bridge format's schema has it",
             [&](Bridge& b) { b.module = std::string(n, 'a'); });
    rule("no binding", "it has no binding", [](Bridge& b) { b.bindings.clear(); });
    for (const char* alias : {"Meter", "m eter", "meter_", "me__ter", "1meter"})
        rule(std::string("alias ") + alias, "is not lowercase words joined by single underscores",
             [&](Bridge& b) { b.bindings.resize(1); b.bindings[0].alias = alias; });
    for (const std::size_t n : {0, 65})
        rule("an alias of " + std::to_string(n) + " bytes",
             "bridge.bindings[0].alias: not as the bridge format's schema has it",
             [&](Bridge& b) { b.bindings[0].alias = std::string(n, 'a'); });
    rule("another order", "not in the order of their aliases", [](Bridge& b) { std::swap(b.bindings[0], b.bindings[1]); });
    rule("one alias twice", "not in the order of their aliases", [](Bridge& b) { b.bindings[1].alias = b.bindings[0].alias; });
    rule("aliases that differ in underscores", "differ only in underscores", [](Bridge& b) {
        b.bindings.resize(2);
        b.bindings[0].alias = "ab_c";
        b.bindings[1].alias = "a_b_c";
    });
    rule("one contract twice", "name one contract", [](Bridge& b) { b.bindings[1].contract = b.bindings[0].contract; });
    rule("a binding with nothing", "has no method and no event", [](Bridge& b) {
        b.bindings[0].methods.clear();
        b.bindings[0].events.clear();
    });
    rule("a list in another order", "is not strictly ascending",
         [&](Bridge& b) { std::ranges::reverse(at(b, "ledger").methods); });
    rule("a method twice", "is not strictly ascending",
         [&](Bridge& b) { at(b, "meter").methods.push_back(at(b, "meter").methods.back()); });
    rule("an event twice", "is not strictly ascending",
         [&](Bridge& b) { at(b, "meter").events.push_back(at(b, "meter").events.back()); });
    for (const char* own : {"establish_route", "renew_route", "close_route"})
        rule(own, "the bridge itself calls", [&](Bridge& b) { b.runtime_control = {own}; });
    rule("a full Runtime Control name", "is not the bare name of a method",
         [](Bridge& b) { b.runtime_control = {"logos.runtime_control.list_modules"}; });
    rule("Runtime Control methods in another order", "are not in order",
         [](Bridge& b) { std::ranges::reverse(b.runtime_control); });
    rule("a Runtime Control method twice", "are not in order",
         [](Bridge& b) { b.runtime_control = {"list_modules", "list_modules"}; });

    // The file against the descriptions that the command line gives.
    const auto describe = [&](const std::string& alias, const std::string& name) {
        const std::string f = name + ".lcnbd";
        return Given{alias, f, lcg::read(file(std::string(argv[2]) + "/" + f))};
    };
    const std::vector<Given> all = {describe("meter", "meter_module"), describe("probe", "conform_probe"),
                                    describe("ledger", "ledger_module"), describe("sensor", "sensor_module")};
    Bridge ours = whole;
    std::erase_if(ours.bindings, [](const auto& b) { return b.alias == "far_beacon"; });
    const auto runtime_control = lcg::read(lcg::kSdkRuntimeControlDescription);
    const auto render = [&](const Bridge& b, const std::vector<Given>& given, const std::string& name = "app.bridge") {
        return lcg::bridge::render(b, name, given, runtime_control);
    };
    try {
        (void)render(ours, all);
    } catch (const std::exception& e) {
        std::cerr << "the four bindings: " << e.what() << "\n";
        return 1;
    }
    const auto rendered = [&](const std::string& what, const std::string& words, const std::function<void(Bridge&, std::vector<Given>&)>& change) {
        Bridge b = ours;
        std::vector<Given> given = all;
        change(b, given);
        refused(what, words, [&] { (void)render(b, given); });
    };
    refused("the reach open-admission", "the binding far_beacon: the reach open-admission is not there yet in C++", [&] {
        std::vector<Given> given = all;
        given.push_back(describe("far_beacon", "beacon_module"));
        (void)render(whole, given);
    });
    rendered("no description", "the binding probe: no description; give --bind:probe=",
             [](Bridge&, auto& given) { given.erase(given.begin() + 1); });
    rendered("an alias that the file has not", "has the alias \"watch\"",
             [&](Bridge&, auto& given) { given.push_back(describe("watch", "meter_module")); });
    rendered("one alias twice", "--bind:meter is given twice", [&](Bridge&, auto& given) { given.push_back(given[0]); });
    rendered("another contract's description", "the binding meter: sensor_module.lcnbd describes another contract",
             [&](Bridge&, auto& given) { given[0] = describe("meter", "sensor_module"); });
    rendered("a method that the contract has not", "the binding meter: app.bridge names a method (", [&](Bridge& b, auto&) {
        at(b, "meter").methods.push_back(at(b, "ledger").methods[0]);
    });
    rendered("an event that the contract has not", "the binding meter: app.bridge names an event (", [&](Bridge& b, auto&) {
        at(b, "meter").events.push_back(at(b, "ledger").events[0]);
    });
    rendered("an event's root among the methods", "names a method (", [&](Bridge& b, auto&) {
        at(b, "meter").methods = at(b, "meter").events;
    });
    // `seal`'s payload is marked: allowed in this Runtime, refused to another one.
    for (const bool local : {false, true}) {
        Bridge b = ours;
        auto& ledger = at(b, "ledger");
        const auto facts = lcg::Renderer(all[2].description, all[2].file).client_facts();
        const auto seal = std::ranges::find(facts.methods, "seal", &lcg::Renderer::ClientFacts::Declared::name);
        std::ranges::copy(seal->root, ledger.methods.emplace_back().begin());
        if (local) {
            ledger.reach = lcg::bridge::Binding_Reach::Local;
            const std::string header = render(b, all).header;
            ++g_cases;
            if (header.find("`seal`") == std::string::npos || header.find("Left out") != std::string::npos) {
                ++g_failed;
                std::cerr << "a marked method in this Runtime: not taken\n";
            }
        } else {
            refused("a marked method behind the facade", "the method seal has a marked payload",
                    [&] { (void)render(b, all); });
        }
    }
    // Two versions of one module's contract: both clients would be `MeterModuleClient`.
    rendered("two contracts of one module", "have clients of one name, MeterModuleClient, for two contracts",
             [&](Bridge& b, auto& given) {
                 auto& sensor = at(b, "sensor");
                 sensor.methods = at(b, "meter").methods;
                 sensor.events = at(b, "meter").events;
                 given[3] = describe("sensor", "meter_module");
                 for (auto& d : given[3].description.documents)
                     if (std::ranges::equal(d.root, at(b, "meter").contract.schema_root)) d.root[0] ^= 1;
                 sensor.contract = at(b, "meter").contract;
                 sensor.contract.schema_root[0] ^= 1;
             });
    rendered("a Runtime Control method that there is not", "Runtime Control has no method \"list_everything\"",
             [](Bridge& b, auto&) { b.runtime_control = {"list_everything"}; });
    for (const char* name : {"host_bridge", "state", "bridge_options", "bridge_callbacks", "binding_state", "call",
                             "calls", "events", "runtime_control", "subscription", "window_thread"})
        rendered(std::string("the module name ") + name, std::string("the module cannot be called ") + name,
                 [&](Bridge& b, auto&) { b.module = name; });
    rendered("a module called as one of its contracts", "the binding meter: meter_module.lcnbd has the name of the bridge's own",
             [](Bridge& b, auto&) { b.module = "meter_module"; });
    refused("a file name that ends its comment", "holds only [A-Za-z0-9._+-]", [&] { (void)render(ours, all, "a\nb"); });

    if (g_failed > 0) return 1;
    std::cout << "bridge files: " << g_cases << " cases, each as it has to be\n";
    return 0;
}
