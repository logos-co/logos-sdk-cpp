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

  logosSdkCpp = pkgs.runCommand "logos-sdk-cpp" { } ''
    mkdir -p $out/include/logos $out/bin $out/lib/cmake/LogosSdk
    cp -r ${../include/logos}/. $out/include/logos/
    cp ${headers}/include/logos_types.h $out/include/
    cp ${c2.cppGen}/bin/logos-cpp-gen $out/bin/
    cp ${logosModuleCheck}/bin/logos-module-check $out/bin/
    cp ${../cmake/LogosSdkConfig.cmake} $out/lib/cmake/LogosSdk/LogosSdkConfig.cmake
    chmod +x $out/bin/logos-cpp-gen $out/bin/logos-module-check
    test -s $out/include/logos/sdk/sdk.hpp
    test -s $out/include/logos_types.h
  '';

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
        -I${headers}/include \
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
    c6-module-check = c6ModuleCheck;
    c6-p5-dual-coload = c6P5DualCoload;
  };

  darwinChecks = {
    c6-template-cmake = c6TemplateCmake;
    c6-module-check = c6ModuleCheck;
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
