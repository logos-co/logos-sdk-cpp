# logos-sdk-cpp

> [!WARNING]
> **Provisional Spec Overlay (`D32` — `shared-module-host`):** `master` builds on `logos-sdk-common` with published specs at `91b1e4cd` (C ABI mapping revision 8, Runtime Control vtable v6, Invocation Context v2) plus rebased `spec/overlay/shared-module-host.patch` (proposed amendment `logos-lips` `98328ef0`, awaiting spec-owner acceptance). Builds from `master` do **not** conform to the un-overlaid `91b1e4cd` contracts until the amendment is accepted. Conformant `6cac8335` releases live on `release/v0.1.x`.

The C++ module SDK for Logos Core: header-only C++20 over the C ABI of the Logos Core module specs
(logos-lips, `docs/logos-core/raw/spec-module-interface.md`). A module written with it exports the
INTERFACE §2.6 symbols itself, with no Nim runtime inside it.

Licensed under either of MIT (`LICENSE-MIT`) or Apache 2.0 (`LICENSE-APACHE-v2`), at your option.

The plan is `tier5-plans/stepSDK-plan.md` (draft 4) in the Logos Core workspace; this repository is the
C++ line (C1–C7) of it. Decision labels: `[SPEC X §n]` mandated by a spec, `[Gn]`/`[In]` a recorded
decision (logos-core-nim `docs/DECISIONS.md`; G600–G649 and I180–I189 are the SDK work's), `[IMPL]` this
repository's own default.

Everything is built through Nix (`flake.nix`).

## What is here

`include/logos/sdk/` (namespace `logos::sdk`; `sdk.hpp` includes them all):

| Header | What |
|---|---|
| `config.hpp` | the C++20 floor, the exception switch (`-fno-exceptions` supported, G616), hidden visibility, broken preconditions (G613) |
| `abi.hpp` | core's `logos_types.h` and the C++ view of it: error codes, limits, views |
| `expected.hpp` | `Expected<T, E>`; `Result<T>` is `Expected<T, Failure>` |
| `cbor.hpp`, `utf8.hpp` | the codec (G619): Logos deterministic CBOR, as the kit's two-pass decoder |
| `failure.hpp`, `payload.hpp` | failures, their normalization and per-thread diagnostics (INTERFACE §2.7, §5.1); a payload's decode step |
| `owner.hpp`, `arena.hpp` | response owners, typed responses, dispatch buffers, call arenas (§2.7.1, §2.7.2) |
| `wipe.hpp` | the wipe and `Sensitive<T>` (G276) |
| `guard.hpp` | the exception policy's catch, the failed state (G611, G612) and the terminate handler |
| `executor.hpp`, `resume.hpp`, `task.hpp` | the serial executor, the posted resume, and the coroutine type `Task<T>` with the instance's frame tracker |
| `runtime.hpp` | the instance's threads: the confined module thread and publisher, the service thread, blocking lanes; the release set |
| `provider.hpp` | the provider: `ModuleInit`, `Services`, `Invocation`, `run_on_lane`, and what the exported symbols do, `_MODULE_async_api` included, in shared and confined mode |
| `lease_term.hpp` | how long a route lease's handle lives and when to renew it (ROUTE-LEASE R2, R3): plain values, no I/O |
| `consumer.hpp` | the consumer: `RouteSet` (Runtime Control), `RemoteRuntimeControl`, `Route`, `Subscription`, `PreparedCall`, `AsyncCall<T>`, `RouteLease` |
| `codec.hpp`, `schema.hpp` | what generated code builds on: `Box<T>`, the coders, `decode<T>` and `encode<T>`, the erasure of typed values (`wipe_typed`), and the schema tables and their validator |
| `gen/` | the renders of the system contracts that ship with the SDK: the common schema, storage fetch, runtime control |

`tools/logos-cpp-gen/` is the renderer (stepSDK-plan.md §2.2, §4): from a binding description
(`lcn-common describe`, format version 1) it writes `<stem>.hpp` (types, codec and validators over the
C headers `describe` writes) and, for a module binding, the export lists (`<stem>.map`, `<stem>.exp`)
and `<stem>_module.cpp`, which defines every listed symbol over the author's class. `--confined` and
`--async-api` choose the mode and the deferred provider API; `client` (or `--client`) writes
`<stem>_client.hpp`, the typed consumer of one contract. It formats the description and derives nothing,
except the schema response a client's routes carry: it encodes it from the description's documents as
logos-sdk-common's `schemaResponse` does, and the `schemaResponses` check compares the two for every
description (`logos-cpp-gen schema` prints it). The client's method and event declaration roots are the
subtree roots the description carries; the `accessRoots` check compares them, for every description,
with logos-sdk-common's `declarationRoot` over the documents accepted again from their sources.
Its own reader is its render of the format's description (`gen/`).

`docs/MODULE-KIT.md` is the guide for module authors. `template/` is a module to start from, built with
CMake (`cmake/LogosSdkConfig.cmake`) or with the flake's `lib.mkLogosCppModule`.
An app that contains the Runtime gets its bridge to the modules from `lib.mkLogosCppHostBridge` (§7.2 there).
`tools/logos-module-check.py` (`logos-module-check`) checks a built module library: its exports, its C++
runtime, its symbol versions and its run path; and a DLL for Windows: its exports, that it needs only Windows'
own libraries, ASLR and DEP.

`_MODULE_init` sets a terminate handler whose text is fixed (`guard.hpp`) and, on Linux, macOS and Windows, pins
the library for it. It goes on when that fails: the handler that was there before then still writes an
exception's `what()`. On Android and iOS the library is linked into the app, which never closes it: the pin
is not attempted there, and the handler is always set (G106, G900).

## Checks

Each compiler leg (`nix/checks.nix`, `tests/run-leg.sh`) runs the unit suites, core's 231 oracle
vectors, the differential run against the Nim kit's decoder (100 000 inputs, three option sets), the
layout of every type in `logos_types.h` as the C and the C++ compiler lay it out, and a probe library
built as a module library is (hidden visibility, the export list, on Linux the C++ runtime linked
statically), loaded in copies by a C host; on Linux again with the process's C++ runtime.

The renderer's checks (`nix/c2.nix`): every description core commits, described again from the sources it
carries, byte for byte; the renders compared with the committed goldens (`include/logos/sdk/gen/`,
`tools/logos-cpp-gen/gen/`, `tests/goldens/`); and per leg, every render compiled alone and in two units
of one program, the schema differential against the Nim kit's validators, and a module library over
each binding (hidden visibility, exactly its exports, a stub for the author's factory) and a typed call
of a marked method that must leave none of its payload in freed memory (`tests/c2/marked_call.cpp`), nor
of a request that is refused part-way (`tests/c2/marked_input.cpp`).

The conformance checks build test modules (`tests/modules/`) and run `lcn-conform` on them:

| Checks | What |
|---|---|
| `c3-*` (`nix/c3.nix`) | eight shared-mode providers: `check`, `vectors`, and `coload` of libraries from gcc and clang |
| `c4-*` (`nix/c4.nix`) | the probe and the sensor in confined mode with the deferred API: `check` and `coload` |
| `c5-*` (`nix/c5.nix`) | the consumer `watch_module` against a C++ provider: the end-report orders, the delivery bound and the route lease (`--lease`), also over a remote binding (`--lease-remote`); the same contract rendered confined, for the lease on a confined module thread (`--lease-confined`) |
| `c6-*` (`nix/c6.nix`) | the template built with CMake, `logos-module-check` on every test module, on Linux a gcc and a clang module in a process that has preloaded the shared C++ runtime, and the installed package as a consumer sees it: each shipped header compiled alone against the prefix, and `find_package(LogosSdk <version>)` building a program that includes them all |
| `template-android-*` (`nix/mobile.nix`, x86_64 Linux) | the template built by `mkLogosCppModule` with an Android `target` (CMake and logos-sdk-common's NDK, `android-ndk`) for `x86_64` and `arm64-v8a`, API 33, with exceptions on and off, and once asking the NDK for its shared C++ runtime; logos-sdk-common's `mobile-audit` on each library |

On an arm64 Mac with Xcode, `nix run .#build-ios-template-framework [DIR]` builds the template through
`mkLogosCppModule` with the two iOS targets, arm64 devices and the arm64 simulator, iOS 15.0, with exceptions
on and off, each as `greeter_module.framework`, and runs `mobile-audit` on each library; a library it refuses
is not written. `nix run .#build-ios-template [DIR]` builds the same as plain dylibs (M1.7's shape). Both use
the Xcode that `xcode-select` names (`DEVELOPER_DIR` is not read). Nothing here runs a library on a phone.
`mkLogosCppModule`'s phone targets are in `docs/MODULE-KIT.md` §8.

`nix build .#windows-test-suite` (`nix/windows.nix`, x86_64 Linux) builds the tests for x86_64 Windows: the unit
suites with exceptions on and off, the runs against the Nim kit, the layout, the probe library with its host, and the
conformance modules and the template as DLLs, each checked by `logos-module-check`. `run-suite.ps1` in the result runs
them on a Windows machine. It is a package and not a check, since its first build builds the MinGW compiler;
`.github/workflows/nightly.yml` builds and runs it at night. `lcn-conform` does not run on Windows.

```sh
nix build .#report          # every leg of this system
nix build .#clang21-cxx20   # one leg
nix flake check             # every leg and every check of this system
```

Legs: gcc 13, 14, 15 and clang 18, 21 on Linux; clang 18, 21 on macOS; C++20 and C++23; exceptions on
and off (gcc 13, 15 and clang 18, 21 on Linux; clang 18, 21 on macOS). On the Mac the flake is used as `git+file` (never `path:`).
