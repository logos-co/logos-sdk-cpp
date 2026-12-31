# `logos-sdk-cpp` Architecture Guide

> **Audience:** module authors writing a Logos module in C++, and contributors to this SDK.
>
> **Specification baseline:** logos-lips `draft/logos-core-module-specs` at `91b1e4cd` (C mapping revision 8, Runtime Control vtable ABI v6, Invocation Context ABI v2), which reaches this repository through `logos-sdk-common` (`flake.lock` names its commit).
>
> > [!WARNING]
> > **Provisional `[D32]` Overlay Notice:** Local builds and conformance checks in this tree include provisional `shared-module-host` overlay material alongside the `91b1e4cd` upstream baseline pending upstream review.
>
> **Companion documents:** [MODULE-KIT.md](MODULE-KIT.md) (the author's guide), the [README](../README.md) (headers and checks), [template/README.md](../template/README.md), and `logos-sdk-common`'s `docs/ARCHITECTURE.md` and `docs/ROUTE-LEASE.md`.
>
> **Labels:** as in the README, `[Gn]` / `[In]` name rows of `logos-core-nim`'s `docs/DECISIONS.md` (G600–G649 and I180–I189 are the SDK work's). This guide names a row only where the code's own comment does.

---

## Table of Contents

1. [Purpose, Scope & Position](#1-purpose-scope--position)
2. [Specification-to-Code Traceability](#2-specification-to-code-traceability)
3. [Source Layout](#3-source-layout)
4. [Build: CMake & Nix](#4-build-cmake--nix)
5. [Code Generation (`logos-cpp-gen`)](#5-code-generation-logos-cpp-gen)
6. [The Module Author's View](#6-the-module-authors-view)
7. [C++ Specifics](#7-c-specifics)
8. [Known Limits](#8-known-limits)
9. [Deep-Dive Documentation Index](#9-deep-dive-documentation-index)

---

## 1. Purpose, Scope & Position

### What This Repository Is

`logos-sdk-cpp` is a header-only C++20 SDK over the C ABI of the Logos Core module specs. A module written with it is a shared library that exports the INTERFACE §2.6 symbols itself, with no Nim runtime inside it. The SDK serves both roles a module can have:

- **Provider:** a module serving its contract (`provider.hpp`): init, dispatch, typed calls, configuration, events, the deferred provider API, destroy.
- **Consumer:** a module calling others through routes it opens with Runtime Control (`consumer.hpp`): `RouteSet`, `Route`, `Subscription`, `PreparedCall`, `AsyncCall<T>`, `RouteLease`, and generated typed clients.

Beside the headers it ships `logos-cpp-gen`, which renders a binding description into C++ types, codecs, validators, the export lists and the C entry glue; `logos-module-check`, which checks a built library; a CMake package (`LogosSdk`); two Nix functions, `lib.mkLogosCppModule` for a module and `lib.mkLogosCppHostBridge` for the bridge of an app that contains the Runtime; and a template module.

### What It Is Not

- **Not a code deriver.** `logos-cpp-gen` reads binding descriptions that `logos-sdk-common`'s `lcn-common describe` writes; it does not parse CDDL. It formats what the description holds and derives nothing, except the schema response a client's routes carry, which it encodes as `logos-sdk-common`'s `schemaResponse` does (a check compares the two).
- **Not linked to the core.** The SDK includes the C header and never redeclares a C type; Runtime Control is reached through the `logos_runtime_control_binding_t` vtable passed to `_MODULE_init`. Module libraries link with `-z defs`, so they can have no undefined reference to a core library.
- **No dependencies of its own.** Nothing is vendored or fetched: the SDK uses the C++20 standard library, threads and `logos_types.h`. Its CBOR codec, UTF-8 check and schema validator are its own, ported rule for rule from the Nim code. It has no hash implementation: roots are copied from the description.
- **Not run on Windows or on a phone by CI.** The Windows build of the tests is run by hand (`run-suite.ps1`); phone builds are built and audited only.
- **Builds only through Nix.** There is no root `CMakeLists.txt`; the installable package is assembled by Nix. Module projects use the CMake package from that prefix.

### Position Relative to `logos-sdk-common` and the Core

```mermaid
flowchart TB
  subgraph Common["logos-sdk-common (flake input only)"]
    LCNC["lcn-common\n(logos-types, describe)"]
    LCNF["lcn-conform\n(check, vectors, coload, consumer)"]
    DATA[".lcnbd files, CBOR vectors,\nfixture contracts, Nim reference code,\nandroid-ndk, mobile-audit"]
  end

  subgraph ThisRepo["logos-sdk-cpp"]
    HDRS["include/logos/sdk/*.hpp\n(provider, consumer, codec, runtime)"]
    GEN["logos-cpp-gen\n(render, client, bridge, sources, schema)"]
    CHECK["logos-module-check"]
    PKG["LogosSdk CMake package,\nlib.mkLogosCppModule"]
  end

  subgraph Module["A C++ module project"]
    CDDL["contract.cddl"]
    OUT["generated/<stem>.hpp, _module.cpp,\n.map/.exp, _client.hpp"]
    IMPL["author's class + create_<module>()"]
    LIB["lib<module>.so / .dylib"]
  end

  subgraph Core["logos-core-nim"]
    HOST["Runtime (direct_dynamic, direct_static)\nor Module Host (hosted_dynamic)"]
  end

  CDDL --> LCNC
  LCNC -->|".lcnbd + <stem>_types.h"| GEN
  GEN --> OUT
  HDRS --> LIB
  OUT --> LIB
  IMPL --> LIB
  PKG --> LIB
  CHECK -->|"exports, C++ runtime, versions"| LIB
  LCNF -->|"conformance"| LIB
  DATA -->|"goldens, vectors, differentials"| ThisRepo
  HOST -->|"loads, calls _MODULE_init\nwith the Runtime Control vtable"| LIB
```

The only flake input is `logos-sdk-common`, whose `nixpkgs` this flake follows. From it the SDK takes: `lcn-common` (to write `logos_types.h` and each binding's description and `<stem>_types.h`); `lcn-conform`; `android-ndk` and `mobile-audit`; every committed `.lcnbd` (the list must match what `logos-sdk-common` commits); the 231 CBOR oracle vectors; `description.cddl`; the `watch_module` fixture contract; and Nim reference code, which four verdict programs in `tests/nim/` import and which is built inside `logos-sdk-common`'s `lcn-common` derivation. The route-lease rules are `logos-sdk-common`'s `docs/ROUTE-LEASE.md`.

A module built with the SDK is loaded by a host as a shared library in placement `direct` (`direct_dynamic`, in the Runtime process) or `process` (`hosted_dynamic`, in a Module Host); on a phone it is linked into the app and registered `direct_static`.

---

## 2. Specification-to-Code Traceability

All section headings below exist at `91b1e4cd`.

| Specification | Sections | Implementation |
|---|---|---|
| **INTERFACE** | §1.3–§1.4.1 (sensitive payloads), §2.1–§2.4 C mapping (rev 8, `logos_value_commitment_t`), §2.5 Runtime Control vtable v6 (`schema_root`, `connect_remote`, `RemoteRuntimeControl`, `IFC-0503`–`0507`), §2.6 lifecycle symbols & `accepts_admission_reference`, §2.7 / §2.7.1 / §2.7.2 memory, §2.8 concurrency, §2.9.1–§2.9.3 async & IC v2 (`logos_caller_view_t` union, `CallerKind::Admission`), §3.5, §4.4–§4.6, §5.1–§5.2 | `abi.hpp`, `cbor.hpp`, `failure.hpp`, `payload.hpp`, `owner.hpp`, `arena.hpp`, `wipe.hpp`, `guard.hpp`, `provider.hpp`, `consumer.hpp`, `codec.hpp`, `schema.hpp`; the renderer's `<stem>_module.cpp` |
| **RUNTIME** | §2.2 (by line: a host never unmaps a module), §7.5 calling other modules, §9.3.2 & §9.3.11–§9.3.16 (invocation descriptors, route access, request keys, route methods, `renew_route_response.session` outcomes & effective expiry bounds, subscriptions) | `guard.hpp` (terminate-handler pin), `consumer.hpp` |
| **CONFIG** | §6 startup delivery, §8 live reconfiguration | `provider.hpp` configured init and `apply_configuration` |
| **COMMITMENT** | §3.1 schema-model construction, §9.1 canonical schema objects | `schema.hpp` |

The repository keeps no spectrace ledger; it is checked by `lcn-conform` and by byte-level differentials against `logos-sdk-common`'s Nim code (§4).

---

## 3. Source Layout

| Path | Role |
|---|---|
| `include/logos/sdk/` | The SDK, namespace `logos::sdk`, hidden visibility; `sdk.hpp` includes all but `host_bridge.hpp`. |
| `config.hpp` | The C++20 floor, `LOGOS_SDK_EXCEPTIONS`, `LOGOS_SDK_HIDDEN`, `fatal` and `LOGOS_SDK_REQUIRE`. |
| `abi.hpp` | `logos_types.h` and its C++ view: `ErrorCode`, limits, ABI versions, views, layout `static_assert`s. |
| `expected.hpp` | `Expected<T, E>` (C++20 has no `std::expected`); `Result<T>` is `Expected<T, Failure>`. |
| `cbor.hpp`, `utf8.hpp` | Logos deterministic CBOR; strict UTF-8 and `utf8_cut`. |
| `failure.hpp`, `payload.hpp` | Failures, normalization, per-thread diagnostics; a payload's decode step. |
| `owner.hpp`, `arena.hpp` | `ResponseOwner`, `TypedResponse`, `DispatchBuffer`, response storage; `CallArena`. |
| `wipe.hpp` | `secure_zero`, `wipe`, `Sensitive<T>`. |
| `guard.hpp` | The exception catch, the failed state, panic text, the terminate handler. |
| `executor.hpp`, `resume.hpp`, `task.hpp` | Serial executor, posted resume, `Task<T>`, `TaskTracker`. |
| `runtime.hpp` | The instance's threads: lazy service thread, confined module thread and `Poster`, confined publisher, blocking lanes, `ReleaseSet`. |
| `provider.hpp` | ABI checks, `Services`, `Invocation`, `ModuleInit`, the entry helpers the generated exports call, shared and confined. |
| `lease_term.hpp` | How long a lease's handle lives and when to renew it: plain values, no I/O. |
| `consumer.hpp` | `RouteSet`, `RemoteRuntimeControl`, `Route`, `Subscription`, `PreparedCall`, `AsyncCall<T>`, `RouteLease`, `ClientRoute`. |
| `host_bridge.hpp` | Namespace `logos::host`: the part of a host app's bridge that is the same for every app, over one `RouteLease` for each contract, and one more for each that its worker uses; the worker itself, and the subscriptions that make no thread wait (MODULE-KIT §7.2). |
| `codec.hpp`, `schema.hpp` | `Box<T>`, coders, `decode<T>` / `encode<T>`, `wipe_typed`; schema tables and validator. |
| `gen/` | Committed renders shipped with the SDK: the common schema, `lcn.storage_fetch`, Runtime Control. |
| `cmake/LogosSdkConfig.cmake` | The hand-written CMake package config; `nix/c6.nix` writes its version file. |
| `VERSION` | The SDK's version, which the CMake version file carries. |
| `tools/logos-cpp-gen/` | The renderer: CLI, description reader, model, `render.hpp`, schema response, `bridge.hpp` (a host app's bridge), and its readers' own renders of the two formats' descriptions. |
| `tools/logos-module-check.py` | Binary checker of a built module library. |
| `nix/` | `checks.nix` (compiler legs, headers, oracle, report, `lib`, dev shell), `c2.nix` (renderer, goldens, differentials), `c3.nix`–`c6.nix` (conformance and packaging), `mkLogosCppModule.nix`, `host-bridge.nix`, `mobile.nix`, `mobile-module.nix`, iOS build scripts. |
| `template/` | `greeter_module`: CMake project, contract, implementation, README. |
| `tests/` | Unit suites (one program with its own harness), oracle and differential drivers, C/C++ layout, the probe library and C host, renderer checks, test modules, goldens, Nim verdict programs, `run-leg.sh`. |

The flake's source set is `cmake`, `include`, `template`, `tests` and `tools`, and `nix/c6.nix` reads `VERSION`; documentation changes rebuild nothing.

---

## 4. Build: CMake & Nix

### The CMake Package

`find_package(LogosSdk [<version>] REQUIRED)` against an installed prefix (`CMAKE_PREFIX_PATH` or `LogosSdk_DIR`) provides:

- `LogosSdk::sdk`: an interface target with the include directory, `cxx_std_20` and `Threads::Threads`, and on Windows `bcrypt`.
- `LOGOS_SDK_INCLUDE_DIR`, `LOGOS_CPP_GEN`, `LOGOS_MODULE_CHECK`.
- `logos_configure_module_target(TARGET t [EXPORTS_MAP f.map] [EXPORTS_EXP f.exp] [PLACEMENT direct|process] [SHARED_RUNTIME] [NO_EXCEPTIONS])`, which:
  - validates the placement; `SHARED_RUNTIME` requires `PLACEMENT process` and is refused on Windows, and `process` is refused on Android and iOS;
  - links `LogosSdk::sdk`, sets PIC and hidden visibility (inline functions too), `-fno-exceptions` for `NO_EXCEPTIONS`, and `-fno-gnu-unique` with GCC off Apple;
  - on Apple, passes the exported-symbols list (and `MACOSX_RPATH` on iOS);
  - on Android, links with `-z defs`, a static libc++, `--exclude-libs,ALL`, 16 KiB maximum page size and the version script;
  - on Windows, links with `-static`, ASLR, DEP and no time stamp, and with a `.def` file written from the version script;
  - on other Unix, links with `-z defs` and the version script, and, unless `SHARED_RUNTIME`, with static libstdc++ and libgcc and `--exclude-libs,ALL`.

The package prefix (`packages.logos-sdk-cpp`) holds `include/logos/…`, `include/logos_types.h`, the C headers the shipped renders include (`include/logos_runtime_control_types.h` and `include/lcn_NS_storage_fetch_types.h`, from `lcn-common describe` through `c2.described`), `bin/logos-cpp-gen`, `bin/logos-module-check`, `lib/cmake/LogosSdk/LogosSdkConfig.cmake` and `LogosSdkConfigVersion.cmake`. The version file is CMake's `write_basic_package_version_file` output for `VERSION`, with `SameMinorVersion` (below 1.0 a minor release may break, so `find_package(LogosSdk 0.1)` accepts 0.1.x at or above the request and refuses 0.2) and `ARCH_INDEPENDENT` (the target is headers only, and the phone builds use the prefix from another architecture's toolchain).

### `lib.mkLogosCppModule`

A Nix function for module projects: given `pname`, `src`, `moduleName`, `libName`, the generated `exportsFile` and `descFile`, `placement` (default `direct`), `sharedRuntime`, a `stdenv` (default gcc 15 on Linux, clang 21 on macOS) and optionally a phone `target` or a Windows package set `windowsPkgs`, it builds the library with CMake against the SDK prefix, runs `logos-module-check` in its check phase, installs `lib/lib<libName>.<ext>`, and exposes `passthru.conformCheck` (`lcn-conform check`). Generating the description and the render is the module project's step, done before.

### `lib.mkLogosCppHostBridge`

From the binding descriptions of the contracts that an app uses, the sources of its bridge: `include/` (the class, the clients, the types, the C headers), `src/` (to compile into the app's program), `<module>.bridge` (for core's `lcn-app-config bridge`) and `<module>.lcnbd` (the bridge's own module, a lifecycle and nothing else). It compiles nothing. Arguments: `moduleName`, `bindings`, `runtimeControl`, `forApple` (MODULE-KIT §7.2).

### Flake Outputs

Systems: `x86_64-linux`, `aarch64-linux`, `aarch64-darwin`.

| Output | Contents |
|---|---|
| `lib` | `mkLogosCppModule`, `mkLogosCppHostBridge`, `mobileTargets`, and on x86_64 Linux `mkWindowsTestSuite`. |
| `packages` | `logos-sdk-cpp` (the prefix), `logos-module-check`, `cppGen` (the renderer), each compiler leg, the `c3-*`…`c6-*` suites, the renderer's derivations (`described`, `rendered`, `goldens`, `schemaResponses`, `accessRoots`, …), `report` (default), the Android template builds and `windows-test-suite` on x86_64 Linux. |
| `checks` | Compiler legs, `c3`–`c6`, the renderer checks, and the Android template builds. |
| `apps` | On `aarch64-darwin`: `build-ios-template`, `build-ios-template-framework`. |
| `devShells.default` | `LOGOS_C_HEADERS` set to the headers derivation. |

### Checks

- **Compiler legs** (`tests/run-leg.sh`): Linux gcc 13, 14, 15 and clang 18, 21; macOS clang 18, 21; C++20 everywhere, C++23 on gcc 15 and clang 21, `-fno-exceptions` on all but gcc 14. Each leg runs the unit suites, the 231 oracle vectors, a differential against the Nim decoder (100,000 inputs plus 200 nested), the C versus C++ layout of `logos_types.h`, and a probe library built as a module and loaded three times by a C host (on Linux again with a shared C++ runtime). It then runs the renderer checks: every render compiled alone and in two translation units, the schema differential, erasure of a marked method's payload, and a module library per binding. Last it builds the bridge that `lib.mkLogosCppHostBridge` makes of four test contracts and starts it through its module's real `_MODULE_init` over a stand-in for the Runtime (`tests/host_bridge/`), and compiles one with odd names.
- **Renderer** (`nix/c2.nix`): `cppGen` builds the renderer and checks it refuses format versions other than 1; `described` re-describes every description from the sources it carries, byte for byte; `goldens` compares renders with the committed ones; `schemaResponses` and `accessRoots` compare the renderer's schema responses and the clients' declaration roots with `logos-sdk-common`'s, and `schemaResponses` reads each client's root with the pattern that apps use at build time too; `clientNames` compiles the client of a contract whose methods have the names of the client's own members; `oneContract` holds each client to one contract, compares an interface described alone with the interface of a module, and expects the refusals.
- **A host app's bridge:** `cppGen` also runs `tests/c2/refuse_bridge.cpp`, every refusal of `logos-cpp-gen bridge`; `hostBridge` compares the test bridge with the committed one and expects the refusals of `lib.mkLogosCppHostBridge`. Nothing here starts a real Runtime.
- **Conformance:** `c3` (eight shared-mode providers: `lcn-conform check`, vectors, `coload` across gcc and clang), `c4` (confined with the deferred API), `c5` (the consumer `watch_module` under `lcn-conform consumer --delivery-bound --lease` and `--lease-remote`, and confined under `--lease-confined`), `c6` (the template through `mkLogosCppModule`, `logos-module-check` over every test module, on Linux gcc and clang modules in a process with the shared C++ runtime preloaded, and `c6-package-consumer`: every header the prefix ships compiled alone with only the prefix's `include/` on the path, as C++20 and the C headers as C11, and a CMake project that finds the package by version, is refused the next minor version for that version (the check reads CMake's reason: the version asked for, and the package considered with its version), and builds and runs a program including every shipped header).
- **Mobile:** the template for Android `x86_64` and `arm64-v8a` (with and without exceptions, and once with the NDK's shared C++ runtime), on x86_64 Linux; the iOS apps build device and simulator frameworks on an arm64 Mac.
- **Windows** (`nix/windows.nix`, a package and not a check): the unit suites, the differentials, the layout, the probe library and its host, the provider test, the test bridge and the conformance modules, built with MinGW-w64 and the UCRT; `logos-module-check` over every DLL, and over a good one with each fault planted in it. `tests/windows/run-suite.ps1` runs them on a Windows machine.

### CI

`.github/workflows/ci.yml`: `nix flake check` on x86_64 Linux and aarch64 macOS (the Android template builds run there as checks; iOS is not built in CI), for every push. The flake's check `clang21-libcxx-asan` runs them on Linux with libc++ and ASan, the one pair that reports a write past a container's size inside its memory. `.github/workflows/nightly.yml`, at night on master's newest commit and on demand (`gh workflow run nightly.yml`): `sanitizers-linux` compiles the unit suites and the test bridge with the runner's `g++` under ASan with UBSan and under TSan, and two jobs build `windows-test-suite`, where the first build of the MinGW compiler takes over 80 minutes, and run it on Windows.

---

## 5. Code Generation (`logos-cpp-gen`)

### Commands

```text
logos-cpp-gen render DESCRIPTION.lcnbd --out:DIR [--confined] [--async-api] [--client]
logos-cpp-gen client DESCRIPTION.lcnbd --out:DIR
logos-cpp-gen bridge APP.bridge --bind:ALIAS=DESCRIPTION.lcnbd ... --out:DIR
logos-cpp-gen stubs  DESCRIPTION.lcnbd --out:DIR [--confined] [--async-api]   (tests)
logos-cpp-gen sources DESCRIPTION.lcnbd --out:DIR   (the carried CDDL sources and describe.args)
logos-cpp-gen schema DESCRIPTION.lcnbd              (the schema response, hex)
```

### Input

A binding description (`.lcnbd`), format `logos-binding-description` version 1, written by `lcn-common describe` from the module's CDDL contract. The reader reads `format` and `version` first and refuses any version but 1, naming both. The reader is itself generated: it decodes through `gen/lcn_NS_description.hpp`, this renderer's render of the format's own description, and a renderer built over it renders that file again unchanged. A changed format needs that bootstrap re-run.

For `bridge`, a host app's `.bridge` file as well (format `logos-host-bridge`, written by `lcn-common bridge`), read in the same way through `gen/lcn_NS_bridge.hpp`, and one description for each of its bindings.

### Outputs

- **`<stem>.hpp`:** C++ types (a map becomes a struct; a choice an `enum class` or a struct holding a `std::variant` with `kind()`; a list a `std::vector`; `tstr` a `std::string`; `bstr` a byte vector or `std::array`; a recursive edge a `logos::sdk::Box`), `Codec<T>` specializations, schema tables in `logos::sdk::gen::doc_<ns>`, and, for a module binding, the provider base class `logos::module::<Module>Base` and the factory declaration.
- **For a module binding:** `<stem>.map` (GNU version script) and `<stem>.exp` (ld64 list), and `<stem>_module.cpp` with the `extern "C"` exports, dispatch by bare method name, the optional async dispatch and `logos_async_provider_api_t` table, and the typed `_CALL_` functions with their C-in, C-out converters.
- **With `--client` or `client`:** `<stem>_client.hpp` with `logos::client::<Module>Client`, for the description's primary contract alone (G1416). The call of a method named by a C++ keyword, or `contract_root` or `schema_response`, has a trailing `_`; so has one that begins with `method_root_` or `event_root_`.

- **For `bridge`:** `<module>_host.hpp` and `<module>_host.cpp` with `logos::host::<Module>`: a typed accessor for each binding over `logos::host::HostBridge`, `events()` with a subscribe for each event, the request lists of its routes, the named Runtime Control methods, and the factory of the bridge's own module.

The exported symbol set comes from the description's binding, not from the renderer, and an unknown symbol kind is an error. Contract roots, document roots and declaration roots are copied from the description. The only bytes the renderer computes are the `logos.schema_response`, and the `schemaResponses` check holds them to `logos-sdk-common`. There is no regeneration script: committed renders are compared byte for byte with fresh ones by the `goldens` check.

---

## 6. The Module Author's View

### A Minimal Module

The template's contract (`template/contracts/greeter_module.cddl`):

```cddl
_module = "greeter_module"

greeter.greet_request = {
  name: tstr .size (1..64),
}

greeter.greet_response = {
  greeting: tstr .size (1..128),
}
```

Its implementation (`template/src/greeter_impl.cpp`): a class derived from the generated base, and the factory the generated exports call:

```cpp
#include "greeter_module.hpp"

namespace {
using namespace logos::sdk;
using logos::module::GreeterModuleBase;

class GreeterModule final : public GreeterModuleBase {
public:
    Result<::greeter::Greet_response> greet(Invocation&, const ::greeter::Greet_request& req) override {
        ::greeter::Greet_response resp;
        resp.greeting = "Hello, " + req.name + "!";
        return resp;
    }
};
}  // namespace

namespace logos { namespace module LOGOS_SDK_HIDDEN {
::logos::sdk::Result<std::unique_ptr<GreeterModuleBase>> create_greeter_module(const ::logos::sdk::ModuleInit&) {
    return std::unique_ptr<GreeterModuleBase>(std::make_unique<GreeterModule>());
}
}}  // namespace logos::module
```

The steps (`template/README.md`):

```sh
lcn-common describe --out:generated contracts/greeter_module.cddl
logos-cpp-gen render generated/greeter_module.lcnbd --out:generated
cmake -B build -DCMAKE_BUILD_TYPE=Release -DLOGOS_GENERATED_DIR=$PWD/generated   # with CMAKE_PREFIX_PATH at the SDK
cmake --build build
logos-module-check build/libgreeter_module.so --exports generated/greeter_module.map --lang cpp --placement direct
lcn-conform check build/libgreeter_module.so --module:greeter_module --desc:generated/greeter_module.lcnbd
```

### Exported Symbols

Generated `extern "C"` functions in `<stem>_module.cpp`, with default visibility, named from the description: `logos_<module>_MODULE_{name,init,destroy}`, and for a provider `…_call_surface`, `…_dispatch`, `…_free` and one `logos_<module>_CALL_<namespace>_<Method>` per method. A live-configured module adds `…_apply_configuration`; `--async-api` adds the description's `async_api` symbol, which returns the `logos_async_provider_api_t` table. Each forwards to a `noexcept` helper in `provider.hpp`.

### Lifecycle

```mermaid
sequenceDiagram
  autonumber
  participant RT as Runtime / Module Host
  participant G as Generated _module.cpp
  participant P as provider.hpp
  participant M as Author's class

  RT->>G: _MODULE_init(input)
  G->>P: shared/confined init
  P->>P: clear diagnostics, set terminate handler, check init input
  P->>M: create_<module>(ModuleInit[, Config]) (module thread if confined)
  M-->>P: unique_ptr<Base> or Failure
  P-->>RT: module pointer or error code
  RT->>G: _MODULE_dispatch / _CALL_<ns>_<Method>
  G->>P: decode + validate request
  P->>M: method(Invocation&, const Req&) or Task<Result<Resp>>
  M-->>P: Result<Resp>
  P-->>RT: response buffer / response owner
  RT->>G: _MODULE_destroy
  G->>P: shared_destroy (5 steps)
  P->>M: destroy(), then the object is destroyed
```

- **Init** clears the diagnostics, installs the terminate handler, and checks the init input: ABI version and `struct_size`, the Runtime Control vtable v5 (including verifying `vtable->schema_root == expected_rc_schema_root` derived from `logos_runtime_control.lcnbd` before any RC call, returning `VERSION_MISMATCH` with `*out_context = nullptr` on mismatch), invocation access (IC v2), `publish` when the contract declares events, configuration bytes, a UTF-8 `state_dir`. Then the author's factory `create_<module>(const ModuleInit&[, const Config&])` runs. `ModuleInit` carries `services`, `state_dir`, the configuration bytes and `configuration_revision`. A failed init releases what the factory opened (including any acquired `RemoteRuntimeControl` bindings) and joins threads; `destroy()` is not called.
- **Apply configuration** (live configuration only): `Result<void> apply_configuration(const Config&)`, after the bytes are checked and decoded; they are wiped afterwards.
- **Calls:** a synchronous method is `Result<Resp> method(Invocation&, const Req&)`. The request is decoded and schema-validated before, and the response encoded and validated after. `LOGOS_CALLER_ADMISSION` (`CallerKind::Admission`) is refused with `MODULE_ERROR` unless the module's binding description opted in with `--accepts-admission-reference` (`accepts_admission_reference: true`). With `--async-api` a method is `Task<Result<Resp>> method(Invocation, Req)`, entered through the deferred provider API (INTERFACE §2.9.2); a synchronous dispatch of such a method waits for it.
- **Events:** generated `publish(services, ev)` and `publish_scoped(inv, ev)`, and with `--async-api` `publish_async`.
- **Services** give `runtime_control()`, `poster()` (confined), `add_lane(LaneConfig)`, `spawn(Task<void>)`, publishing, `report_failure` and counters. **Invocation** gives `caller()`, `is_cancelled()`, `on_cancel`, `wait_for_cancel` and `publish_scoped`. Blocking work goes to a lane: `run_on_lane(lane, inv, method, work)` returns a `Task<Result<Resp>>`.
- **Destroy** runs five steps in both modes: cancel outstanding invocations; call the author's `destroy()` (on the module thread if confined); close lanes, wait up to 2 s and complete survivors `NOT_READY`; sweep the `ReleaseSet` in strict phase order (prepared calls -> subscriptions -> routes -> remote Runtime Control bindings), drain and join the publisher, module and service threads, sweep again and destroy suspended coroutine frames; destroy the module object. Destroying from the instance's own module thread aborts.

### Calling Other Modules

`RouteSet::create(init.services)` and `open_route(request, on_end)` establish a route through Runtime Control; calls and subscriptions then go over the route handle. `RouteSet::connect_remote(endpoint_cbor, expected_contract_root)` acquires a remote Runtime Control binding via the RC v6 `connect_remote` operation, verifying `out_binding.vtable->schema_root == expected_contract_root` and returning a `RemoteRuntimeControl` handle (`conn.route_set()`, `conn.release()`) registered in `ReleaseSet` at `kReleasePhaseRemoteRc` with callback-thread release deferral and active-operation gating (`IFC-0503`–`0507`). `prepare_open_route` / `open_route_async`, `prepare_renew_route` / `renew_route_async`, and `prepare_close_route` / `close_route_async` provide asynchronous route lifecycle operations (with off-thread materialization on the Runtime worker), and `subscribe_rc_raw_bounded` / `subscribe_rc_raw` / `subscribe_rc<Ev>` subscribe to Runtime Control events with a bounded queue and lazy single `observe_subscription_end`. `RouteRecordSummary` decodes `renew_route_response.session` (`RenewalSession` closed CBOR map: `continued` with `revision`/`expires_at`/`valid_for_ms`, `not-continued`, or `unconfirmed`) and `has_invocation`. A `RouteRequest` holds `request_key`, `cardinality`, `contract_root`, `schema_cbor`, `access` and `provider`; access lists are sorted and deduplicated as RUNTIME §9.3.12 requires, and an empty request key is filled with 128 random bits from the operating system. The generated client (`<stem>_client.hpp`) carries the contract root, schema response, `route_request()` and per-method and per-event roots for `access({…})`, and offers per method a blocking `method(req)`, a coroutine `method_async(req, timeout)` returning `AsyncCall<Resp>`, and a callback `prepare_method(req, timeout, on_done)` returning a `PreparedCall`; per event, `subscribe_<event>(on_event, on_end, delivery_bound)`.

**Route lease.** `RouteSet::lease(request, LeaseOptions{clock, on_replaced, monotonic, on_end})` returns a `RouteLease` that keeps one route usable by the rules of `logos-sdk-common`'s ROUTE-LEASE.md (R1–R12): `route(deadline_ms)`, `route_async`, `call(f, deadline_ms)`, `subscribe<Ev>`, `renew_if_due`, `renew_now`, `renew_now_async`, `left_ms`, `close`, `close_async`. It renews when less than `max(validity / 10, 5 s)` is left on the wall clock or the monotonic one, keeps the handle and its subscriptions over a renewal that the Runtime applied to them, and makes a new handle only after an end, a refused call, or the first `not-continued` with a descriptor. After a renewal that gained nothing it pauses for a quarter of what is left. It opens a new route only when a renewal was refused and the handle is gone. `lease_term.hpp` holds these decisions as plain values without I/O; `detail::LeaseShared` in `consumer.hpp` does the work: one renewal at a time (`Job`), the callbacks as queued tasks run outside the lock, and for a confined instance the prepared Runtime Control calls and a helper thread for `materialize_route`, which destroy joins after the module thread has ended. The lease retries only `NOT_AUTHORISED` and `NOT_READY`. A client built from a lease asks it for a handle per call and retries. Over a remote binding the lease ends with the admission or the release and tells its consumer once; `RemoteRuntimeControl::release` closes the leases' routes by name before it gives the binding back, and `release_async` does so in the background.

---

## 7. C++ Specifics

### Memory and Ownership Across the ABI

- **Dispatch responses** are malloc'd with a 16-byte length header; `_MODULE_free` zeroes the whole block before freeing it, and any thread may call it.
- **Typed responses** live in a `CallArena` of C-allocated, zeroed-on-release blocks that becomes the `logos_response_owner_t` (INTERFACE §2.7.1); empty responses get the empty owner.
- **Consumer side:** RAII owners (`ResponseOwner`, move-only and released once; `TypedResponse<Outputs>`; `DispatchBuffer`, released through the same instance's `_MODULE_free`), all with `noexcept` destructors. `PreparedCall` and `AsyncCall<Resp>` implement INTERFACE §2.9.1's four release cases; handles left unreleased are swept at destroy.
- **Diagnostics** live in per-thread storage in this library, cleared at each entry; messages are cut to 512 bytes at a UTF-8 boundary, and invalid statuses become `MODULE_ERROR`.
- **Sensitive payloads** (INTERFACE §1.4.1): the description marks methods, and generated dispatch passes the marks on. The SDK erases its own copies of marked requests and responses (also on allocation failure) and lane results; what the module copies is the module's to erase. `secure_zero` uses `explicit_bzero` on glibc, else `memset` with a barrier; `wipe` zeroes strings and vectors to capacity; `Sensitive<T>` is the one self-wiping type; `wipe_typed` erases generated values. A global `new`/`delete` scan tests it.

### Errors and Exceptions

- **Errors are values:** `Expected` / `Result`, and `ErrorCode` mirrors `LOGOS_ERR_*` 0–9.
- **Exceptions are allowed and caught at the boundary.** Every entry, trampoline, SDK thread and lane worker runs under a catch. The first exception caught answers `MODULE_ERROR` with the fixed text "panic in `<method>`", never `what()`, puts the instance in a failed state (later calls answer that the instance has failed), and sends one prepared `report_failure` to Runtime Control. An exception during init fails init only.
- **`-fno-exceptions` is supported:** `LOGOS_SDK_EXCEPTIONS` guards every catch, the failed state is still checked, and an allocation failure ends the process. The legs and conformance suites build `noexc` variants.
- **Broken preconditions** (a caller that broke the ABI) abort with one line on stderr, as does `Expected` misuse.
- **Terminate handler:** `_MODULE_init` sets one that writes fixed text for SDK-guarded threads and defers to the previous handler elsewhere. On Linux and macOS the library pins itself with `dlopen(RTLD_NOLOAD | RTLD_NODELETE)`, on Windows with `GetModuleHandleExW`, so the handler stays valid; on Android and iOS it does not.

### Threading and Async

- **Shared mode** (default): handlers run concurrently on the Runtime's calling threads, so the module must be thread-safe. A per-instance service thread starts on first need (coroutine resumes, handed-off releases, a deferred report); a synchronous provider starts no SDK thread. Each subscription has a delivery worker, bounded at 1,024 events.
- **Confined mode** (`--confined`): one module thread per instance runs the factory, the handlers, `apply_configuration` and `destroy()`. A `Poster` lets other threads post work and is refused after destroy. A publisher thread is bounded at 64 events or 1 MiB. Blocking consumer and Runtime Control calls on the module thread — or on any UI/event-loop thread marked with `NonBlockingThreadGuard` — are refused with `NOT_READY`. The tree always renders confined together with `--async-api`.
- **Coroutines:** SDK awaitables never resume a coroutine inline in a Runtime callback; they post to the module thread or the service thread. `TaskTracker` destroys suspended root frames at destroy.
- **Lanes:** `LaneConfig{name, workers = 1, queue_bound = 16, Wait | Refuse, Join | Detach}`; `Detach` is for process isolation only.
- **Re-entrancy:** direct subscribers may re-enter on the publishing thread (INTERFACE §2.8), so never publish under a plain mutex.

### FFI, ABI and Linking

- **C headers:** `logos_types.h` from `lcn-common logos-types`, and each binding's `<stem>_types.h` from `lcn-common describe`, included by the renders. `abi.hpp` adds `static_assert`s that the fixed structs are standard-layout and trivially copyable; generated C headers compile as C++17 to C++23.
- **Visibility:** every SDK namespace is hidden, so each module carries its own copy of the SDK and no inline static binds across modules; the export list is still required for `std::` instantiations.
- **Linking:** on Linux, static libstdc++ and libgcc, `--exclude-libs,ALL`, the version script, `-z defs` and (GCC) `-fno-gnu-unique`; on macOS and iOS, the system libc++ and the exported-symbols list; on Windows, `-static` and a `.def` file, so the DLL needs only Windows' own libraries. `win32.hpp` declares the two calls of Windows that the SDK makes, so no module gets `<windows.h>` with it. A module never calls `std::locale::global` with a named locale.
- **ABI versions:** `versioned()` compares `abi_version` and minimum `struct_size` for the init input, Runtime Control vtable, invocation context, route vtable and async-call vtable, answering `VERSION_MISMATCH` on a mismatch. The async provider table carries its version and size. All constants come from the header.
- **`logos-module-check`** checks `NEEDED` (no shared C++ runtime unless `--shared-runtime` with `--placement process`), the exact exports, no `STB_GNU_UNIQUE`, the glibc floor, versioned undefined symbols, no `STATIC_TLS` or `TEXTREL`, the RUNPATH and a non-executable stack; on macOS the exports and the system libc++; of a DLL, on any system, the machine, the exact exports, the imports against its list of Windows' own libraries, ASLR, DEP and no section both writable and executable.

### Mobile

- **Android:** NDK clang, API 33, `x86_64` and `arm64-v8a`, static libc++ whatever `ANDROID_STL` says, 16 KiB pages; built on x86_64 Linux.
- **iOS:** Xcode's clang (not pinned by Nix), iOS 15.0, arm64 device and arm64 simulator (no x86_64 simulator), install name `@rpath/…`, shipped as an ad hoc–signed framework; built on an arm64 Mac.
- Phone libraries are `direct` only, with no shared C++ runtime, and each must pass `logos-sdk-common`'s `mobile-audit` (no `dlopen`, `fork`, `exec*`, `system`, `popen` and the like); a refused library is not written. `mkLogosCppModule { target = … }` builds them; a module's own native dependencies are built in `preConfigure` with `LOGOS_TARGET`, `LOGOS_CC` and `LOGOS_DEPS_PREFIX`.

### Testing

Unit suites in one program with the repository's own harness (CBOR, failures, fatal paths in child processes, the guard, owners, payloads, resume, wipe, the secret scan, provider entries over a fake host, the runtime, the consumer, the lease); the 231 oracle vectors and `lcn-conform vectors`; differentials against `logos-sdk-common`'s Nim code (decoder, schema validator and coders, schema responses, declaration roots); and the conformance suites of §4. Of the sanitizers the flake runs ASan with libc++ on Linux, and only CI the others.

---

## 8. Known Limits

- **Windows:** x86_64 only, MinGW-w64 with the UCRT only. `lcn-conform` does not run there, and the tests are run by hand. The iOS x86_64 simulator is not built; nothing runs a phone library.
- **Exceptions:** what the SDK cannot catch (a second throw, stack overflow, `std::terminate`) ends the process. With `-fno-exceptions` any fatal violation aborts, so a module that relies on throwing code should run `hosted_dynamic`. A thread the module starts itself is not guarded, and an escaped exception there prints `what()` through the previous handler.
- **Coroutines:** code after a `co_await` may never run (destroy ends a suspended handler); in shared mode a handler suspended at `co_await` may resume on a failed instance.
- **Subscriptions:** a typed subscription ends on an event that does not decode, dropping queued events.
- **Route lease:** on a confined module thread the first `lease.route()` always answers `NOT_READY`; a deadline longer than the route's validity is never met; a blocking call inside a handler of the lease's own route costs a renewal and a new handle each time; at a replacement the same event may come twice, and nothing is replayed; a remote binding released with `release` on a confined module thread tells no lease or subscription its end (use `release_async`). If an allocation fails while a renewal's end answers waiting `route_async` callbacks, callbacks already taken from the waiting list can be lost (only when memory runs out).
- **Linking:** `-fno-gnu-unique` is GCC only; a shared C++ runtime is allowed only with process placement, and not on Windows.
- **Confined without `--async-api`** is accepted by the CLI but never built in the tree.
- **Package version:** `VERSION` must be set to the release before its tag; nothing checks it against the tags.

### Documentation Drift Noticed While Writing This Guide

These disagree with the code and are left for a separate change:

- Comments and the README still say "core's" `logos_types.h`, oracle vectors and `lcn_NS_description.lcnbd`, and `lcn-gen describe`; since the split they come from `logos-sdk-common` and `lcn-common` (`abi.hpp`, `tools/logos-cpp-gen/main.cpp`, `read.hpp`, `nix/c2.nix`, `tests/run-leg.sh`, `tests/nim/*_verdict.nim`, `tests/layout/fields.inc`).
- [MODULE-KIT.md](MODULE-KIT.md) implies every compiler runs C++20, C++23 and `-fno-exceptions` on x86_64 Linux only; the README's leg list is the accurate one. It lists the `_module.cpp` symbols without `_MODULE_apply_configuration`, and its §3 says the SDK builds a plain dylib for iOS, while §8 and the iOS apps build the framework.
- `provider.hpp` and the generated `_module.cpp` header call themselves "shared-mode" even for confined renders.
- `tests/run-leg.sh` says the probe is loaded twice; the host loads three copies. `nix/c4.nix` says "full 12-row" verification; it asserts 10 rows plus `panics`.
- `template/README.md` says to point `CMAKE_PREFIX_PATH` at the SDK, but its command omits it.
- The README says everything is built through Nix; the CI sanitizer job uses the runner's `g++`.
- Many comments of the library, the renderer and the tests cite `stepSDK-plan.md`, a workspace document outside this repository. No generated file does.

---

## 9. Deep-Dive Documentation Index

| Document | Topic |
|---|---|
| [MODULE-KIT.md](MODULE-KIT.md) | The author's guide: generation, building and placement, shared and confined mode, lanes, exceptions, sensitive payloads, init and destroy, calling other modules, the route lease, phone targets. |
| [README](../README.md) | The headers, the renderer, and what each check runs. |
| [template/README.md](../template/README.md) | Building and checking the template module. |
| `logos-sdk-common`'s `docs/ARCHITECTURE.md` | The language-neutral base: `lcn-common`, binding descriptions, `lcn-conform`. |
| `logos-sdk-common`'s `docs/ROUTE-LEASE.md` | Route-lease rules R1–R12. |
| `logos-core-nim`'s `docs/ARCHITECTURE.md` | The Runtime and Module Host that load these modules. |
