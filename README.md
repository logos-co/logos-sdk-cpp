# logos-sdk-cpp

The C++ module SDK for Logos Core: header-only C++20 over the C ABI of the Logos Core module specs
(logos-lips, `docs/logos-core/raw/spec-module-interface.md`). A module written with it exports the
INTERFACE §2.6 symbols itself, with no Nim runtime inside it.

Licensed under either of MIT (`LICENSE-MIT`) or Apache 2.0 (`LICENSE-APACHE-v2`), at your option.

The plan is `tier5-plans/stepSDK-plan.md` (draft 4) in the Logos Core workspace; this repository is the
C++ line (C1–C7) of it. Decision labels: `[SPEC X §n]` mandated by a spec, `[Gn]`/`[In]` a recorded
decision (logos-core-nim `docs/DECISIONS.md`; G600–G649 and I180–I189 are the SDK work's), `[IMPL]` this
repository's own default.

Everything is built through Nix (`flake.nix`).

## What is here (C1, C2)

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
| `guard.hpp` | the exception policy's catch and the failed state (G611, G612) |
| `executor.hpp`, `resume.hpp` | the serial executor and the posted resume |
| `codec.hpp`, `schema.hpp` | what generated code builds on (C2): `Box<T>`, the coders, `decode<T>` and `encode<T>`, and the schema tables and their validator |
| `hooks.hpp` | the hooks a generated `<stem>_module.cpp` forwards to (C3 implements them) |
| `gen/` | the renders of the system contracts that ship with the SDK: the common schema, storage fetch, runtime control |

`tools/logos-cpp-gen/` is the renderer (C2, stepSDK-plan.md §2.2, §4): from a binding description
(core's `lcn-gen describe`, format version 1) it writes `<stem>.hpp` (types, codec and validators over
the C headers `lcn-gen describe` writes) and, for a module binding, the export lists (`<stem>.map`,
`<stem>.exp`) and `<stem>_module.cpp`, which defines every listed symbol. It formats the description
and derives nothing. Its own reader is its render of the format's description (`gen/`).

The provider and consumer surfaces (C3–C5) come later.

## Checks

Each compiler leg (`nix/checks.nix`, `tests/run-leg.sh`) runs the unit suites, core's 231 oracle
vectors, the differential run against the Nim kit's decoder (100 000 inputs, three option sets), the
layout of every type in `logos_types.h` as the C and the C++ compiler lay it out, and a probe library
built as a module library is (hidden visibility, the export list, on Linux the C++ runtime linked
statically), loaded twice by a C host.

C2's checks (`nix/c2.nix`): every description core commits, described again from the sources it
carries, byte for byte; the renders compared with the committed goldens (`include/logos/sdk/gen/`,
`tools/logos-cpp-gen/gen/`, `tests/goldens/`); and per leg, every render compiled alone and in two units
of one program, the schema differential against the Nim kit's validators, and a module library over
each binding (hidden visibility, exactly its exports, the hooks stubbed).

```sh
nix build .#report          # every leg of this system
nix build .#clang21-cxx20   # one leg
```

Legs: gcc 13, 14, 15 and clang 18, 21 on Linux; clang 18, 21 on macOS; C++20 and C++23; exceptions on
and off (gcc 13, 15 and clang 18, 21 on Linux; clang 18, 21 on macOS). On the Mac the flake is used as `git+file` (never `path:`).
