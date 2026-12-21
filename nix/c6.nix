# C6 Packaging, CMake package config, `lib.mkLogosCppModule`, `logos-module-check`,
# template verification, Fable P5 dual-compiler + shared libstdc++ preload coload leg,
# and C7 test-modules bundle (stepSDK-plan.md §4.1, §4.4, §6.4, §6.6, §7.1 C6).
{
  pkgs,
  lcnCommon,
  lcnConform,
  src,
  headers,
  c2,
  c3,
  c4,
  c5,
  # logos-sdk-common's `android-ndk` (null off x86_64 Linux) and `mobile-audit`, for the phone builds
  # `mkLogosCppModule` makes when it is given a `target`.
  androidNdk,
  mobileAudit,
}:
let
  inherit (pkgs) lib;
  isDarwin = pkgs.stdenv.hostPlatform.isDarwin;
  ext = if isDarwin then "dylib" else "so";
  glibcFloor = if isDarwin then null else pkgs.glibc.version;

  logosModuleCheck = pkgs.writeShellApplication {
    name = "logos-module-check";
    runtimeInputs = [
      pkgs.python3
    ] ++ (if isDarwin then [ pkgs.darwin.cctools ] else [ pkgs.binutils ]);
    text = ''
      exec python3 ${../tools/logos-module-check.py} "$@"
    '';
  };

  # [IMPL] The SDK's version, the one `find_package(LogosSdk <version>)` checks: the release this
  # tree becomes, so a tag first sets it in VERSION. Below 1.0 a minor release may break, so a
  # request matches only the same major and minor version, at or below this one (SameMinorVersion).
  sdkVersion = lib.fileContents ../VERSION;

  # The C headers the shipped renders (include/logos/sdk/gen/) include beside `logos_types.h`: each
  # binding's `<stem>_types.h`, as `lcn-common describe` writes it from the description's sources
  # (c2.described, which also checks that describe writes the description itself unchanged).
  shippedCHeaders = [
    "logos_runtime_control_types.h"
    "lcn_NS_storage_fetch_types.h"
  ];

  logosSdkCpp = pkgs.runCommand "logos-sdk-cpp" { nativeBuildInputs = [ pkgs.cmake ]; } ''
    mkdir -p $out/include/logos $out/bin $out/lib/cmake/LogosSdk
    cp -r ${../include/logos}/. $out/include/logos/
    cp ${headers}/include/logos_types.h $out/include/
    ${lib.concatMapStrings (h: ''
      cp ${c2.described}/include/${h} $out/include/
    '') shippedCHeaders}
    cp ${c2.cppGen}/bin/logos-cpp-gen $out/bin/
    cp ${logosModuleCheck}/bin/logos-module-check $out/bin/
    cp ${../cmake/LogosSdkConfig.cmake} $out/lib/cmake/LogosSdk/LogosSdkConfig.cmake
    # ARCH_INDEPENDENT: `LogosSdk::sdk` is headers only, and the Android and iOS builds use this
    # prefix from another architecture's toolchain.
    cat > version.cmake <<'EOF'
    include(CMakePackageConfigHelpers)
    write_basic_package_version_file("''${OUT}" VERSION "''${VERSION}"
      COMPATIBILITY SameMinorVersion ARCH_INDEPENDENT)
    EOF
    cmake -DOUT=$out/lib/cmake/LogosSdk/LogosSdkConfigVersion.cmake -DVERSION=${sdkVersion} \
      -P version.cmake
    chmod +x $out/bin/logos-cpp-gen $out/bin/logos-module-check
    test -s $out/include/logos/sdk/sdk.hpp
    test -s $out/include/logos_types.h
    grep -q 'PACKAGE_VERSION "${sdkVersion}"' $out/lib/cmake/LogosSdk/LogosSdkConfigVersion.cmake
  '';

  # The installed package as a module project sees it, with nothing else on the include path: every
  # header the prefix ships compiles alone, as C++ and the C headers as C too (`-c`: the cc wrapper
  # adds its `-L` flags to `-fsyntax-only`, which -Werror then refuses on macOS); and a CMake project
  # finds the package by its version, refuses the next minor version, and builds and runs a program
  # that includes every shipped header. Every part runs, so one report shows every failure.
  c6PackageConsumer = pkgs.stdenv.mkDerivation {
    name = "c6-package-consumer";
    inherit src;
    nativeBuildInputs = [ pkgs.cmake ];
    dontConfigure = true;
    buildPhase = ''
      inc=${logosSdkCpp}/include
      (cd $inc && find . -type f \( -name '*.h' -o -name '*.hpp' \) | sed 's|^\./||' | LC_ALL=C sort) \
        > headers.txt
      mkdir tu
      {
        echo "=== C6 package consumer: ${logosSdkCpp} ==="
        echo "--- every shipped header alone, -I<prefix>/include only ($(wc -l < headers.txt) headers) ---"
        while read -r h; do
          printf '#include <%s>\n' "$h" > tu/one.cpp
          if c++ -std=c++20 -Wall -Wextra -Wpedantic -Werror -fvisibility=hidden -I$inc \
              -c tu/one.cpp -o tu/one.o > tu/err.txt 2>&1; then
            echo "ok   c++20 $h"
          else
            echo "FAIL c++20 $h"
            head -n 5 tu/err.txt || true
          fi
          case "$h" in
            *.h)
              printf '#include <%s>\n' "$h" > tu/one.c
              if cc -std=c11 -Wall -Wextra -Wpedantic -Werror -I$inc -c tu/one.c -o tu/one.o \
                  > tu/err.txt 2>&1; then
                echo "ok   c11   $h"
              else
                echo "FAIL c11   $h"
                head -n 5 tu/err.txt || true
              fi
              ;;
          esac
        done < headers.txt

        # consumer <find_package version> <EXACT or empty> <ok|refused>
        consumer() {
          echo "--- find_package(LogosSdk $1''${2:+ $2}): expect $3 ---"
          rm -rf b
          if cmake -S tests/c6/consumer -B b -DCMAKE_PREFIX_PATH=${logosSdkCpp} \
              -DLOGOS_SDK_REQUEST="$1" -DLOGOS_SDK_EXACT="$2" \
              -DLOGOS_SDK_EXPECTED_VERSION=${sdkVersion} -DLOGOS_SDK_HEADERS=$PWD/headers.txt \
              > b.log 2>&1; then
            if [ "$3" = refused ]; then
              echo "FAIL found the package for a version it must refuse"
            elif cmake --build b > b.log 2>&1 && ./b/logos_sdk_consumer; then
              echo "ok   found; built and ran a program including all $(wc -l < headers.txt) headers"
            else
              echo "FAIL the consumer did not build or run"
              tail -n 20 b.log || true
            fi
          elif [ "$3" = refused ]; then
            # Refused for its version, not for another reason: CMake names the version asked
            # for and the package it considered, with that package's version. It wraps its
            # message, so the log is read as one line.
            tr -s ' \n' '  ' < b.log > b.flat
            if grep -qF "compatible with requested version \"$1\"" b.flat \
                && grep -qF "LogosSdkConfig.cmake, version: ${sdkVersion}" b.flat; then
              echo "ok   refused for its version: the package is ${sdkVersion}"
            else
              echo "FAIL configure failed, but not for the version"
              grep -v '^--' b.log | head -n 20 || true
            fi
          else
            echo "FAIL configure"
            grep -v '^--' b.log | head -n 20 || true
          fi
        }
        consumer ${sdkVersion} EXACT ok
        consumer ${lib.versions.majorMinor sdkVersion} "" ok
        consumer ${lib.versions.major sdkVersion}.${
          toString (lib.toInt (lib.versions.minor sdkVersion) + 1)
        } "" refused
      } 2>&1 | tee report.txt
      if grep -q '^FAIL' report.txt; then
        echo "FAILED C6 package consumer: $(grep -c '^FAIL' report.txt) failure(s)" | tee -a report.txt
        exit 1
      fi
      echo "PASSED C6 package consumer" | tee -a report.txt
    '';
    installPhase = ''
      mkdir -p $out
      cp report.txt headers.txt $out/
    '';
  };

  # The phone builds (mobile plan M2.4).
  mobileModule = import ./mobile-module.nix {
    inherit
      pkgs
      logosSdkCpp
      androidNdk
      mobileAudit
      ;
  };

  mkLogosCppModule = import ./mkLogosCppModule.nix {
    inherit
      pkgs
      logosSdkCpp
      lcnConform
      glibcFloor
      ;
    mobile = mobileModule;
  };

  # Template verification: describe -> render -> CMake build via mkLogosCppModule ->
  # logos-module-check -> lcn-conform check.
  templateGenerated = pkgs.runCommand "c6-template-generated"
    {
      nativeBuildInputs = [
        lcnCommon
        logosSdkCpp
      ];
    }
    ''
      mkdir -p $out
      lcn-common describe --out:$out ${../template/contracts/greeter_module.cddl}
      logos-cpp-gen render $out/greeter_module.lcnbd --out:$out
      test -s $out/greeter_module.hpp
      test -s $out/greeter_module_module.cpp
      test -s $out/greeter_module.map
      test -s $out/greeter_module.exp
    '';

  templateModule = mkLogosCppModule {
    pname = "logos-cpp-template-greeter";
    version = "0.1.0";
    src = ../template;
    moduleName = "greeter_module";
    exportsFile =
      if isDarwin then "${templateGenerated}/greeter_module.exp" else "${templateGenerated}/greeter_module.map";
    descFile = "${templateGenerated}/greeter_module.lcnbd";
    placement = "direct";
    sharedRuntime = false;
    cmakeFlags = [ "-DLOGOS_GENERATED_DIR=${templateGenerated}" ];
  };

  c6TemplateCmake = pkgs.runCommand "c6-template-cmake" { } ''
    set -euo pipefail
    mkdir -p $out
    {
      echo "=== C6 CMake template verification (mkLogosCppModule + logos-module-check + lcn-conform) ==="
      ls -la ${templateModule}/lib/libgreeter_module.${ext}
      cat ${templateModule.conformCheck}/report.txt
      echo "PASSED C6 template CMake + conformance verification"
    } 2>&1 | tee $out/report.txt
  '';

  # [IMPL] (A429-SC-09) A library name that is not a file name's is refused when the module is evaluated, before any
  # of the build's shell is written.
  c6LibNameRefused =
    let
      tried = builtins.tryEval
        (mkLogosCppModule {
          pname = "logos-cpp-refused-lib-name";
          src = ../template;
          moduleName = "greeter_module";
          libName = "greeter_module$(true)";
          exportsFile = "${templateGenerated}/greeter_module.map";
        }).drvPath;
    in
    assert lib.assertMsg (!tried.success) "mkLogosCppModule took a library name with shell in it";
    pkgs.runCommand "c6-lib-name-refused" { } ''
      echo "ok   mkLogosCppModule refuses a library name with shell in it" | tee $out
    '';

  # Helper library linked dynamically against libstdc++.so.6 (Fable P5).
  sharedCppPreload = pkgs.gcc15Stdenv.mkDerivation {
    name = "c6-shared-cpp-preload";
    inherit src;
    dontConfigure = true;
    buildPhase = ''
      mkdir -p build/lib
      c++ -std=c++20 -O2 -Wall -Wextra -Wpedantic -Werror -fPIC -shared \
        -o build/lib/libshared_cpp_preload.so tests/c6/shared_cpp_preload.cpp
      # Confirm it genuinely pulls in shared libstdc++.so.6.
      readelf -dW build/lib/libshared_cpp_preload.so | grep -q 'NEEDED.*libstdc++.so.6' || {
        echo "FAIL: libshared_cpp_preload.so does not link shared libstdc++.so.6" >&2
        exit 1
      }
    '';
    installPhase = ''
      mkdir -p $out/lib
      cp build/lib/libshared_cpp_preload.so $out/lib/
    '';
  };

  # Fable P5 standing dual-compiler + preloaded shared libstdc++.so.6 coload leg (Linux).
  c6P5DualCoload = pkgs.gcc15Stdenv.mkDerivation {
    name = "c6-p5-dual-coload";
    inherit src;
    nativeBuildInputs = [
      lcnConform
      pkgs.binutils
    ];
    dontConfigure = true;
    buildPhase = ''
      set -euo pipefail
      c++ -std=c++20 -O2 -Wall -Wextra -Wpedantic -Werror -pthread \
        -Iinclude -I${headers}/include -I${c2.described}/include \
        -o test_p5_dual_coload tests/c6/test_p5_dual_coload.cpp -ldl

      preload="${sharedCppPreload}/lib/libshared_cpp_preload.so"
      gcc_meter="${c3.packages.c3-modules-gcc15}/lib/libmeter_module.so"
      clang_sensor="${c3.packages.c3-modules-clang21}/lib/libsensor_module.so"
      gcc_probe="${c4.packages.c4-modules-gcc15}/lib/libconform_probe_module.so"
      clang_meter="${c3.packages.c3-modules-clang21}/lib/libmeter_module.so"

      {
        echo "=== C6 Fable P5 dual-compiler + preloaded shared libstdc++.so.6 coload ==="
        echo "--- Preload + GCC 15 meter_module + Clang 21 sensor_module (RTLD_LOCAL & RTLD_GLOBAL, both orders) ---"
        ./test_p5_dual_coload "$preload" "$gcc_meter" meter_module "$clang_sensor" sensor_module

        echo "--- Preload + GCC 15 conform_probe_module (confined+async) + Clang 21 meter_module (shared) ---"
        ./test_p5_dual_coload "$preload" "$gcc_probe" conform_probe_module "$clang_meter" meter_module

        echo "--- LD_PRELOAD=libshared_cpp_preload.so lcn-conform coload (both orders) ---"
        LD_PRELOAD="$preload" lcn-conform coload \
          "$gcc_meter" "$clang_sensor" \
          --module-a:meter_module --module-b:sensor_module
        LD_PRELOAD="$preload" lcn-conform coload \
          "$clang_sensor" "$gcc_meter" \
          --module-a:sensor_module --module-b:meter_module
        LD_PRELOAD="$preload" lcn-conform coload \
          "$gcc_probe" "$clang_meter" \
          --module-a:conform_probe_module --module-b:meter_module
        LD_PRELOAD="$preload" lcn-conform coload \
          "$clang_meter" "$gcc_probe" \
          --module-a:meter_module --module-b:conform_probe_module

        echo "PASSED C6 Fable P5 dual-compiler + shared libstdc++ preload coload"
      } 2>&1 | tee report.txt
    '';
    installPhase = ''
      mkdir -p $out
      cp report.txt $out/
    '';
  };

  expExt = if isDarwin then "exp" else "map";
  floorFlag = lib.optionalString (glibcFloor != null) "--glibc-floor ${glibcFloor}";

  sharedModuleExports = [
    { name = "meter_module"; dir = c2.rendered; }
    { name = "sensor_module"; dir = c2.rendered; }
    { name = "shapes_module"; dir = c2.rendered; }
    { name = "tuner_module"; dir = c2.rendered; }
    { name = "metrics_only_module"; dir = c2.renderedExtra; }
    { name = "idle_module"; dir = c2.renderedExtra; }
    { name = "coverage_module"; dir = c2.rendered; }
    { name = "conform_probe_module"; dir = c2.rendered; }
  ];

  checkSharedSet =
    label: c3Pkg: c5Pkg:
    ''
      echo "--- logos-module-check (${label}: 8 shared C3 modules + watch_module) ---"
      ${lib.concatMapStrings (m: ''
        logos-module-check ${c3Pkg}/lib/lib${m.name}.${ext} \
          --exports ${m.dir}/${m.name}.${expExt} \
          --lang cpp --placement direct ${floorFlag}
      '') sharedModuleExports}
      logos-module-check ${c5Pkg}/lib/libwatch_module.${ext} \
        --exports ${c5.watchRendered}/watch_module.${expExt} \
        --lang cpp --placement direct ${floorFlag}
    '';

  checkConfinedSet =
    label: c4Pkg:
    ''
      echo "--- logos-module-check (${label}: confined+async C4 modules) ---"
      logos-module-check ${c4Pkg}/lib/libconform_probe_module.${ext} \
        --exports ${c4.renderedConfined}/conform_probe_module.${expExt} \
        --lang cpp --placement direct ${floorFlag}
      logos-module-check ${c4Pkg}/lib/libsensor_module.${ext} \
        --exports ${c4.renderedConfined}/sensor_module.${expExt} \
        --lang cpp --placement direct ${floorFlag}
    '';

  # Comprehensive logos-module-check over every built test module + P2 negative checks.
  c6ModuleCheck = pkgs.runCommand "c6-module-check" { nativeBuildInputs = [ logosSdkCpp ]; } ''
    set -euo pipefail
    mkdir -p $out
    {
      echo "=== C6 logos-module-check suite ==="
      ${if isDarwin then ''
        ${checkSharedSet "clang21" c3.packages.c3-modules-clang21 c5.packages.c5-watch-clang21}
        ${checkSharedSet "clang21-noexc" c3.packages.c3-modules-clang21-noexc c5.packages.c5-watch-clang21-noexc}
        ${checkConfinedSet "clang21" c4.packages.c4-modules-clang21}
        ${checkConfinedSet "clang21-noexc" c4.packages.c4-modules-clang21-noexc}
      '' else ''
        ${checkSharedSet "gcc15" c3.packages.c3-modules-gcc15 c5.packages.c5-watch-gcc15}
        ${checkSharedSet "gcc15-noexc" c3.packages.c3-modules-gcc15-noexc c5.packages.c5-watch-gcc15-noexc}
        ${checkSharedSet "clang21" c3.packages.c3-modules-clang21 c5.packages.c5-watch-clang21}
        ${checkConfinedSet "gcc15" c4.packages.c4-modules-gcc15}
        ${checkConfinedSet "gcc15-noexc" c4.packages.c4-modules-gcc15-noexc}
        ${checkConfinedSet "clang21" c4.packages.c4-modules-clang21}
      ''}

      echo "--- Negative check (Fable P2): --shared-runtime with --placement direct MUST fail ---"
      sample_lib="${if isDarwin then c3.packages.c3-modules-clang21 else c3.packages.c3-modules-gcc15}/lib/libmeter_module.${ext}"
      if logos-module-check "$sample_lib" \
          --exports ${c2.rendered}/meter_module.${expExt} \
          --lang cpp --placement direct --shared-runtime 2>/dev/null; then
        echo "FAIL: logos-module-check accepted --shared-runtime with --placement direct" >&2
        exit 1
      fi
      echo "ok   P2 negative check: --shared-runtime --placement direct rejected"

      ${lib.optionalString (!isDarwin) ''
        echo "--- Negative check: shared libstdc++.so.6 library under --placement direct MUST fail ---"
        if logos-module-check ${sharedCppPreload}/lib/libshared_cpp_preload.so \
            --exports ${c2.rendered}/meter_module.map \
            --lang cpp --placement direct 2>/dev/null; then
          echo "FAIL: logos-module-check accepted shared libstdc++.so.6 under --placement direct" >&2
          exit 1
        fi
        echo "ok   shared libstdc++.so.6 rejected under --placement direct"
      ''}

      echo "PASSED C6 logos-module-check suite"
    } 2>&1 | tee $out/report.txt
  '';

  # Bundled test modules for C7 hosted cross-language acceptance (C++ <-> Nim <-> Rust).
  bundleModules =
    {
      name,
      c3Pkg,
      c4Pkg,
      c5Pkg,
    }:
    pkgs.runCommand name { } ''
      mkdir -p $out/lib
      cp ${c3Pkg}/lib/libmeter_module.${ext} $out/lib/
      cp ${c4Pkg}/lib/libsensor_module.${ext} $out/lib/
      cp ${c4Pkg}/lib/libconform_probe_module.${ext} $out/lib/
      cp ${c5Pkg}/lib/libwatch_module.${ext} $out/lib/
    '';

  testModulesDefault = bundleModules {
    name = "logos-sdk-cpp-test-modules";
    c3Pkg = if isDarwin then c3.packages.c3-modules-clang21 else c3.packages.c3-modules-gcc15;
    c4Pkg = if isDarwin then c4.packages.c4-modules-clang21 else c4.packages.c4-modules-gcc15;
    c5Pkg = if isDarwin then c5.packages.c5-watch-clang21 else c5.packages.c5-watch-gcc15;
  };

  testModulesClang = bundleModules {
    name = "logos-sdk-cpp-test-modules-clang";
    c3Pkg = c3.packages.c3-modules-clang21;
    c4Pkg = c4.packages.c4-modules-clang21;
    c5Pkg = c5.packages.c5-watch-clang21;
  };

  linuxChecks = {
    c6-template-cmake = c6TemplateCmake;
    c6-lib-name-refused = c6LibNameRefused;
    c6-module-check = c6ModuleCheck;
    c6-p5-dual-coload = c6P5DualCoload;
    c6-package-consumer = c6PackageConsumer;
  };

  darwinChecks = {
    c6-template-cmake = c6TemplateCmake;
    c6-lib-name-refused = c6LibNameRefused;
    c6-module-check = c6ModuleCheck;
    c6-package-consumer = c6PackageConsumer;
  };
in
{
  inherit
    logosModuleCheck
    logosSdkCpp
    mkLogosCppModule
    mobileModule
    templateGenerated
    ;
  checks = if isDarwin then darwinChecks else linuxChecks;
  packages =
    {
      logos-module-check = logosModuleCheck;
      logos-sdk-cpp = logosSdkCpp;
      test-modules = testModulesDefault;
      test-modules-clang = testModulesClang;
      c6-template-module = templateModule;
    }
    // (if isDarwin then darwinChecks else linuxChecks);
}
