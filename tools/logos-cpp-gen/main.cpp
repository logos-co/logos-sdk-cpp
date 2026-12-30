// logos-cpp-gen: the C++ SDK's renderer (stepSDK-plan.md §2.2, §4.4; C2).
//
//   logos-cpp-gen render DESCRIPTION.lcnbd --out:DIR
//       writes `<stem>.hpp` and, for a module binding, its export lists `<stem>.map` (a GNU version
//       script) and `<stem>.exp` (an Apple exported-symbols list) and `<stem>_module.cpp`, which
//       defines every symbol they list
//   logos-cpp-gen client DESCRIPTION.lcnbd --out:DIR
//       writes `<stem>_client.hpp`, the typed client of the description's primary contract, a module's or
//       an interface's; `render --client` writes it too. Both refuse a description that has none, and
//       write no file: render it without `--client`. An interface has a client from its own description,
//       never from a module's (DECISIONS G1416)
//   logos-cpp-gen stubs DESCRIPTION.lcnbd --out:DIR
//       for tests: writes `<stem>_stubs.cpp`, a failing definition of every hook `<stem>_module.cpp`
//       forwards to
//   logos-cpp-gen sources DESCRIPTION.lcnbd --out:DIR
//       writes the sources the description carries and `describe.args`, the `lcn-gen describe`
//       arguments that describe them again (as `lcn-gen describe --check` accepts them)
//   logos-cpp-gen schema DESCRIPTION.lcnbd
//       prints, in hex, the `logos.schema_response` of a route that selects the primary contract: the
//       bytes `<stem>_client.hpp` carries (schema.hpp); `-` for a description with no such contract
//   logos-cpp-gen bridge APP.bridge --bind:ALIAS=DESCRIPTION.lcnbd ... --out:DIR
//       writes `<module>_host.hpp` and `<module>_host.cpp`, a host app's bridge (bridge.hpp): one description
//       for each binding of the file that `lcn-common bridge` wrote. Their clients are `client`'s, and the
//       module's base class is `render`'s, from the module's own description
//
// A description of another format version is refused, naming both versions (G601).
#include "bridge.hpp"
#include "read.hpp"
#include "render.hpp"

#include <cstdio>
#include <exception>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>
#include <utility>
#include <vector>

namespace {

int usage() {
    std::cerr << "usage: logos-cpp-gen render DESCRIPTION.lcnbd --out:DIR [--confined] [--async-api] [--client]\n"
                 "       logos-cpp-gen client DESCRIPTION.lcnbd --out:DIR\n"
                 "       logos-cpp-gen stubs DESCRIPTION.lcnbd --out:DIR [--confined] [--async-api]\n"
                 "       logos-cpp-gen sources DESCRIPTION.lcnbd --out:DIR\n"
                 "       logos-cpp-gen schema DESCRIPTION.lcnbd\n"
                 "       logos-cpp-gen bridge APP.bridge --bind:ALIAS=DESCRIPTION.lcnbd ... --out:DIR\n";
    return 2;
}

std::vector<std::uint8_t> read_file(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    if (!f) throw std::runtime_error("cannot read " + path);
    return std::vector<std::uint8_t>(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
}

void write_file(const std::string& path, const std::string& text) {
    std::ofstream f(path, std::ios::binary);
    if (!f) throw std::runtime_error("cannot write " + path);
    f << text;
    if (!f) throw std::runtime_error("cannot write " + path);
}

std::string base_name(const std::string& path) {
    const std::size_t slash = path.find_last_of('/');
    return slash == std::string::npos ? path : path.substr(slash + 1);
}

// [IMPL] As `lcn-gen describe --check` (core's `recheckDescription`) accepts the sources again.
void sources(const lcg::Description& d, const std::string& out) {
    std::string args;
    auto arg = [&](const std::string& a) { args += a + "\n"; };
    if (d.documents.size() == 1 && d.documents[0].role == "common" && !d.binding) {
        arg("--common");
        write_file(out + "/describe.args", args);
        return;
    }
    if (d.system) arg("--system");
    bool has_primary = false, has_extends = false;
    for (const lcg::Document& x : d.documents) {
        has_primary = has_primary || x.place == "primary";
        has_extends = has_extends || x.place == "extends";
    }
    if (d.binding) {
        bool own = false;
        for (const lcg::Document& x : d.documents)
            if (x.place == "primary")
                own = x.role == "module" && x.module_name && *x.module_name == d.binding->module && !has_extends;
        if (!own) arg("--module:" + d.binding->module);
    }
    int i = 0, s = 0, e = 0;
    for (const lcg::Document& x : d.documents) {
        std::string file;
        if (x.place == "primary") {
            file = "primary.cddl";
            write_file(out + "/" + file, x.source);
            arg(file);
            continue;
        }
        if (x.place == "interface") {
            file = "interface-" + std::to_string(i++) + ".cddl";
            arg("--interface:" + file);
        } else if (x.place == "supporting") {
            file = "supporting-" + std::to_string(s++) + ".cddl";
            arg("--supporting:" + file);
        } else {
            file = "extends-" + std::to_string(e++) + ".cddl";
            arg("--extends:" + file);
        }
        write_file(out + "/" + file, x.source);
    }
    if (!has_primary && !d.binding) throw std::runtime_error("a contract set with no primary document");
    if (d.configuration) {
        write_file(out + "/configuration.cddl", d.configuration->document.source);
        arg("--configuration:configuration.cddl");
        arg("--configuration-root:" + d.configuration->root);
        if (d.configuration->live) arg("--live-reconfiguration");
    }
    if (d.binding && d.binding->accepts_admission_reference) arg("--accepts-admission-reference");
    write_file(out + "/describe.args", args);
}

int bridge(const std::string& input, const std::vector<std::string>& args) {
    std::string out;
    std::vector<std::pair<std::string, std::string>> binds;  // alias, file
    for (const std::string& arg : args) {
        const std::size_t eq = arg.find('=');
        if (arg.rfind("--out:", 0) == 0) {
            out = arg.substr(6);
        } else if (arg.rfind("--bind:", 0) == 0 && eq != std::string::npos) {
            binds.emplace_back(arg.substr(7, eq - 7), arg.substr(eq + 1));
        } else {
            return usage();
        }
    }
    if (out.empty()) return usage();
    std::string at = input;
    try {
        const lcg::bridge::Bridge b = lcg::bridge::read(read_file(input));
        std::vector<lcg::bridge::Given> given;
        for (const auto& [alias, file] : binds) {
            at = file;
            given.push_back({alias, base_name(file), lcg::read(read_file(file))});
        }
        at = input;
        const lcg::bridge::Written w =
            lcg::bridge::render(b, base_name(input), given, lcg::read(lcg::kSdkRuntimeControlDescription));
        write_file(out + "/" + w.header_name, w.header);
        write_file(out + "/" + w.source_name, w.source);
    } catch (const std::exception& e) {
        std::cerr << "logos-cpp-gen: " << at << ": " << e.what() << "\n";
        return 1;
    }
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc == 3 && std::string(argv[1]) == "schema") {
        try {
            const lcg::Description d = lcg::read(read_file(argv[2]));
            std::cout << (lcg::has_routable_primary(d) ? lcg::hex(lcg::schema_response(d)) : std::string("-")) << "\n";
        } catch (const std::exception& e) {
            std::cerr << "logos-cpp-gen: " << argv[2] << ": " << e.what() << "\n";
            return 1;
        }
        return 0;
    }
    if (argc < 4) return usage();
    const std::string command = argv[1], input = argv[2];
    if (command == "bridge") return bridge(input, std::vector<std::string>(argv + 3, argv + argc));
    std::string out;
    lcg::RenderOptions opts;
    for (int i = 3; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg.rfind("--out:", 0) == 0) {
            out = arg.substr(6);
        } else if (arg == "--confined") {
            opts.confined = true;
        } else if (arg == "--async-api") {
            opts.async_api = true;
        } else if (arg == "--client") {
            opts.client = true;
        } else {
            return usage();
        }
    }
    if (out.empty()) return usage();
    if ((command == "sources" || command == "client") && (opts.confined || opts.async_api || opts.client))
        return usage();
    try {
        const std::vector<std::uint8_t> bytes = read_file(input);
        const lcg::Description d = lcg::read(bytes);
        if (command == "render") {
            const lcg::Rendered r = lcg::Renderer(d, base_name(input), opts).run();
            write_file(out + "/" + r.header_name, r.header);
            if (r.map_name) write_file(out + "/" + *r.map_name, *r.map);
            if (r.exp_name) write_file(out + "/" + *r.exp_name, *r.exp);
            if (r.module_name) write_file(out + "/" + *r.module_name, *r.module);
            if (r.client_name) write_file(out + "/" + *r.client_name, *r.client);
        } else if (command == "client") {
            write_file(out + "/" + d.c.stem + "_client.hpp", lcg::Renderer(d, base_name(input), opts).client_only());
        } else if (command == "stubs") {
            write_file(out + "/" + d.c.stem + "_stubs.cpp", lcg::Renderer(d, base_name(input), opts).stubs());
        } else if (command == "sources") {
            sources(d, out);
        } else {
            return usage();
        }
    } catch (const std::exception& e) {
        std::cerr << "logos-cpp-gen: " << input << ": " << e.what() << "\n";
        return 1;
    }
    return 0;
}
