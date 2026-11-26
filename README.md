# logos-sdk-cpp

The C++ module SDK for Logos Core: header-only C++20 over the C ABI of the Logos Core module specs
(logos-lips, `docs/logos-core/raw/spec-module-interface.md`). A module written with it exports the
INTERFACE §2.6 symbols itself, with no Nim runtime inside it.

The plan is `tier5-plans/stepSDK-plan.md` (draft 4) in the Logos Core workspace; this repository is the
C++ line (C1–C7) of it. Decision labels: `[SPEC X §n]` mandated by a spec, `[Gn]`/`[In]` a recorded
decision (logos-core-nim `docs/DECISIONS.md`; G600–G649 and I180–I189 are the SDK work's), `[IMPL]` this
repository's own default.

Everything is built through Nix (`flake.nix`).
