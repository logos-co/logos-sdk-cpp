# Logos C++ Module Template (`greeter_module`)

Minimal CMake-based Logos native module built against `logos-sdk-cpp` (`find_package(LogosSdk REQUIRED)`).

## Quickstart

1. Generate the binding description and C types header from the CDDL contract:
   ```sh
   mkdir -p generated
   lcn-common describe --out:generated contracts/greeter_module.cddl
   ```

2. Render the C++ types, provider base class, export lists, and C ABI entry glue:
   ```sh
   logos-cpp-gen render generated/greeter_module.lcnbd --out:generated
   ```

3. Configure and build with CMake (pointing `CMAKE_PREFIX_PATH` at `logos-sdk-cpp`):
   ```sh
   cmake -B build -DCMAKE_BUILD_TYPE=Release -DLOGOS_GENERATED_DIR=$PWD/generated
   cmake --build build
   ```

4. Verify ABI and packaging hygiene:
   ```sh
   logos-module-check build/libgreeter_module.so \
     --exports generated/greeter_module.map \
     --lang cpp \
     --placement direct
   ```

5. Run contract conformance checks:
   ```sh
   lcn-conform check build/libgreeter_module.so \
     --module:greeter_module \
     --desc:generated/greeter_module.lcnbd
   ```

For Windows, build it with Nix on x86_64 Linux: `mkLogosCppModule { windowsPkgs = …; }`
([docs/MODULE-KIT.md](../docs/MODULE-KIT.md) §8). `logos-module-check` reads the DLL there.

`-DLOGOS_NO_EXCEPTIONS=ON` builds the module with `-fno-exceptions`. For Android and iOS, configure as
[docs/MODULE-KIT.md](../docs/MODULE-KIT.md) §8 shows and check the library with `mobile-audit` (from
`logos-sdk-common`) in place of `logos-module-check` and `lcn-conform`, which run on a desktop.

See [docs/MODULE-KIT.md](../docs/MODULE-KIT.md) for the complete C++ authoring guide.
