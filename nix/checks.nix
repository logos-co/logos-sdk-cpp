# The C++ SDK's checks (stepSDK-plan.md §7.1). Per compiler leg (tests/run-leg.sh), C1's: the unit
# suites, core's oracle vectors, the differential run against the Nim kit's decoder, the layout against
# the C compiler, and the probe library built as a module library is; and C2's: the goldens compiled,
# the schema differential against the Nim kit's validators, and a module library over each golden with
# export lists. C2's inputs and its own checks are in nix/c2.nix.
{
  pkgs,
  common,
  lcnCommon,
  lcnConform,
  # logos-sdk-common's `android-ndk` (null off x86_64 Linux) and `mobile-audit`.
  androidNdk,
  mobileAudit,
  src,
}:
let
  inherit (pkgs) lib;
  isDarwin = pkgs.stdenv.hostPlatform.isDarwin;

  # The differential corpus: [IMPL] 100000 inputs from a fixed seed, plus diff_gen's 200 nested ones.
  corpusCount = 100000;
  corpusSeed = 20261126;

  # INTERFACE §5.2's C types, as logos-sdk-common's lcn-common writes them.
  headers = pkgs.runCommand "logos-c-headers" { nativeBuildInputs = [ lcnCommon ]; } ''
    mkdir -p $out/include
    lcn-common logos-types --out:$out/include
    test -s $out/include/logos_types.h
  '';

  # Oracle vectors (`oracle/dcbor.py`'s), one `expect<TAB>hex<TAB>note` line each, and how many
  # the JSON holds, so a vector the extraction misses fails the leg.
  oracleVectors = pkgs.runCommand "c1-oracle-vectors" { } ''
    mkdir -p $out
    json=${common}/tests/vectors/cbor/decode.json
    awk '
      function val(s) { sub(/^[^:]*: *"/, "", s); sub(/", *$/, "", s); sub(/"$/, "", s); return s }
      /^ *"hex":/ { h = val($0) }
      /^ *"expect":/ { e = val($0) }
      /^ *"note":/ { n = val($0) }
      /^  },?$/ { if (h != "" || e != "") print e "\t" h "\t" n; h = ""; e = ""; n = "" }
    ' $json > $out/vectors.tsv
    grep -c '"hex":' $json > $out/count
    test "$(wc -l < $out/vectors.tsv)" -eq "$(cat $out/count)"
  '';

  corpus = pkgs.runCommandCC "c1-diff-corpus" { } ''
    c++ -std=c++20 -O2 -o diff_gen ${../tests/diff_gen.cpp}
    mkdir -p $out
    ./diff_gen ${toString corpusCount} ${toString corpusSeed} > $out/corpus.hex
  '';

  # The reference decoder on the corpus: the verdict program compiled inside logos-sdk-common's
  # lcn-common derivation.
  nimVerdict = lcnCommon.overrideAttrs (old: {
    pname = "c1-cbor-verdict";
    postUnpack = (old.postUnpack or "") + ''
      cp ${../tests/nim/c1_cbor_verdict.nim} $sourceRoot/c1_cbor_verdict.nim
    '';
    buildPhase = ''
      runHook preBuild
      nim c -d:release --outdir:build/bin c1_cbor_verdict.nim
      runHook postBuild
    '';
    installPhase = ''
      install -Dm755 build/bin/c1_cbor_verdict $out/bin/c1-cbor-verdict
    '';
    meta = (old.meta or { }) // {
      mainProgram = "c1-cbor-verdict";
    };
  });
  nimVerdicts = pkgs.runCommand "c1-nim-verdicts" { } ''
    mkdir -p $out
    ${nimVerdict}/bin/c1-cbor-verdict ${corpus}/corpus.hex $out/verdicts.txt
  '';

  c2 = import ./c2.nix {
    inherit
      pkgs
      common
      lcnCommon
      src
      headers
      ;
  };

  c3 = import ./c3.nix {
    inherit
      pkgs
      lcnConform
      src
      headers
      c2
      ;
  };

  c4 = import ./c4.nix {
    inherit
      pkgs
      lcnConform
      src
      headers
      c2
      c3
      ;
  };

  c5 = import ./c5.nix {
    inherit
      pkgs
      common
      lcnCommon
      lcnConform
      src
      headers
      c2
      c3
      ;
  };

  c6 = import ./c6.nix {
    inherit
      pkgs
      lcnCommon
      lcnConform
      src
      headers
      c2
      c3
      c4
      c5
      androidNdk
      mobileAudit
      ;
  };

  # A host app's bridge, from descriptions to sources.
  hostBridge = import ./host-bridge.nix {
    inherit pkgs lcnCommon;
    inherit (c2) cppGen;
  };
  # [IMPL] The bridge of the tests: common's own (`testing/generated/app_bridge.bridge`), without the binding whose
  # reach this SDK has not yet. Its sources are goldens (`tests/host_bridge/goldens`), away from the
  # test that includes the header: a compiler would take the one beside it.
  testBridge = hostBridge.mkLogosCppHostBridge {
    moduleName = "app_bridge";
    bindings = {
      meter.description = "${c2.descriptions}/meter_module.lcnbd";
      probe = {
        description = "${c2.descriptions}/conform_probe.lcnbd";
        methods = [ "counts" ];
        events = [ ];
      };
      ledger = {
        description = "${c2.descriptions}/ledger_module.lcnbd";
        reach = "facade";
      };
      sensor.description = "${c2.descriptions}/sensor_module.lcnbd";
    };
    runtimeControl = [
      "list_modules"
      "set_provider_export"
    ];
  };

  # Aliases that are C++ keywords or names of the class's own members, bindings with events only, a contract that says
  # nothing of its own, and no Runtime Control method (tests/host_bridge/names.cpp).
  testBridgeNames = hostBridge.mkLogosCppHostBridge {
    moduleName = "names";
    bindings = {
      class = {
        description = "${c2.descriptions}/meter_module.lcnbd";
        methods = [ ];
      };
      create.description = "${c2.descriptions}/sensor_module.lcnbd";
      binding.description = "${c2.descriptions}/shapes_module.lcnbd";
      wake.description = "${c2.descriptions}/ledger_module.lcnbd";
      wait_ready.description = "${c2.descriptions}/tuner_module.lcnbd";
      runtime_control.description = "${c2.descriptions}/coverage_module.lcnbd";
      on_worker.description = "${c2.descriptions}/conform_probe.lcnbd";
      end.description = "${c2.descriptions}/beacon_module.lcnbd";
      events.description = "${c2.descriptions}/metrics_provider.lcnbd";
      calls.description = "${c2.descriptions}/lcn_NS_storage_fetch.lcnbd";
      shared.description = "${c2.descriptions}/fetch_fake_module.lcnbd";
    };
  };

  # The goldens of the tests' bridge, and what the function itself refuses.
  hostBridgeCheck =
    let
      refused =
        args:
        !(builtins.tryEval
          (hostBridge.mkLogosCppHostBridge ({ moduleName = "app_bridge"; bindings = { }; } // args)).drvPath
        ).success;
      meter = extra: { bindings.meter = { description = "${c2.descriptions}/meter_module.lcnbd"; } // extra; };
      cases = {
        "a module name with a space" = { moduleName = "app bridge"; };
        "an alias with a comma" = { bindings."a,b".description = "x"; };
        "another reach" = meter { reach = "remote"; };
        "a method with a comma" = meter { methods = [ "read,x" ]; };
        "an event with a quote" = meter { events = [ "a'b" ]; };
        "a key that it does not know" = meter { method = [ "read" ]; };
        "a Runtime Control method with a comma" = { runtimeControl = [ "a,b" ]; };
      };
      taken = lib.attrNames (lib.filterAttrs (_: args: !refused args) cases);
    in
    assert lib.assertMsg (taken == [ ]) "mkLogosCppHostBridge takes ${lib.concatStringsSep ", " taken}";
    assert lib.assertMsg (!refused (meter { })) "mkLogosCppHostBridge refuses a plain binding";
    pkgs.runCommand "host-bridge-goldens" { } ''
      fail=0
      for f in include/app_bridge_host.hpp src/app_bridge_host.cpp; do
        diff -u ${src}/tests/host_bridge/goldens/$(basename $f) ${testBridge}/$f >&2 || fail=1
      done
      [ $fail = 0 ] || { echo "the bridge's sources differ from the committed goldens" >&2; exit 1; }
      touch $out
    '';

  # The template module for Android and iOS (mobile plan M1.7).
  mobile = import ./mobile.nix {
    inherit pkgs mobileAudit;
    inherit (c6)
      logosSdkCpp
      templateGenerated
      mkLogosCppModule
      mobileModule
      ;
    template = ../template;
  };

  # The tests for x86_64 Windows, built on x86_64 Linux.
  windows = import ./windows.nix {
    inherit
      pkgs
      src
      headers
      c2
      c3
      c4
      c5
      ;
    c1 = { inherit oracleVectors corpus nimVerdicts layoutRef; };
    inherit (c6) logosSdkCpp mkLogosCppModule templateGenerated;
    inherit testBridge;
  };
  forWindows = pkgs.stdenv.hostPlatform.system == "x86_64-linux";

  # The layout as the default C compiler of this system lays it out; every leg must agree with it.
  layoutRef = pkgs.runCommandCC "c1-layout-ref" { } ''
    cc -std=c11 -I${headers}/include -I${../tests/layout} -o probe ${../tests/layout}/probe_c.c
    ./probe > $out
  '';

  leg =
    {
      name,
      stdenv,
      compiler,
      std ? "c++20",
      exceptions ? true,
    }:
    stdenv.mkDerivation {
      name = "leg-${name}";
      inherit src;
      dontConfigure = true;
      buildPhase = ''
        export CC=cc CXX=c++ STD=${std} EXCEPTIONS=${if exceptions then "1" else "0"} COMPILER=${compiler}
        export HEADERS=${headers}/include ORACLE_TSV=${oracleVectors}/vectors.tsv
        export ORACLE_COUNT=$(cat ${oracleVectors}/count) CORPUS=${corpus}/corpus.hex
        export NIM_VERDICTS=${nimVerdicts}/verdicts.txt LAYOUT_REF=${layoutRef}
        ${c2.legEnv}
        export BRIDGE=${testBridge} BRIDGE_NAMES=${testBridgeNames}
        mkdir work
        cd work
        # As it runs, so that a step that does not end shows where it is.
        if ! (set -o pipefail; sh ../tests/run-leg.sh 2>&1 | tee ../report.txt); then
          exit 1
        fi
        cd ..
      '';
      installPhase = ''
        mkdir -p $out
        cp report.txt $out/
      '';
    };

  # [IMPL] The compilers of core's nixpkgs (release-25.11). Its oldest are gcc 13 and clang 18, so
  # those are the C++20 floor the legs hold; C2 adds the floor without exceptions (Fable's C2 check §8).
  linuxLegs = {
    gcc13-cxx20 = { stdenv = pkgs.gcc13Stdenv; compiler = "gcc"; };
    gcc13-noexc = { stdenv = pkgs.gcc13Stdenv; compiler = "gcc"; exceptions = false; };
    gcc14-cxx20 = { stdenv = pkgs.gcc14Stdenv; compiler = "gcc"; };
    gcc15-cxx20 = { stdenv = pkgs.gcc15Stdenv; compiler = "gcc"; };
    gcc15-cxx23 = { stdenv = pkgs.gcc15Stdenv; compiler = "gcc"; std = "c++23"; };
    gcc15-noexc = { stdenv = pkgs.gcc15Stdenv; compiler = "gcc"; exceptions = false; };
    clang18-cxx20 = { stdenv = pkgs.llvmPackages_18.stdenv; compiler = "clang"; };
    clang18-noexc = { stdenv = pkgs.llvmPackages_18.stdenv; compiler = "clang"; exceptions = false; };
    clang21-cxx20 = { stdenv = pkgs.llvmPackages_21.stdenv; compiler = "clang"; };
    clang21-cxx23 = { stdenv = pkgs.llvmPackages_21.stdenv; compiler = "clang"; std = "c++23"; };
    clang21-noexc = { stdenv = pkgs.llvmPackages_21.stdenv; compiler = "clang"; exceptions = false; };
  };
  darwinLegs = {
    clang18-cxx20 = { stdenv = pkgs.llvmPackages_18.stdenv; compiler = "clang"; };
    clang18-noexc = { stdenv = pkgs.llvmPackages_18.stdenv; compiler = "clang"; exceptions = false; };
    clang21-cxx20 = { stdenv = pkgs.llvmPackages_21.stdenv; compiler = "clang"; };
    clang21-cxx23 = { stdenv = pkgs.llvmPackages_21.stdenv; compiler = "clang"; std = "c++23"; };
    clang21-noexc = { stdenv = pkgs.llvmPackages_21.stdenv; compiler = "clang"; exceptions = false; };
  };
  legs = lib.mapAttrs (name: a: leg (a // { inherit name; })) (if isDarwin then darwinLegs else linuxLegs);

  # The unit suites with libc++ and AddressSanitizer. Only this pair knows a container's size: libc++ marks the memory
  # past it, and a read or write there is reported although it is inside the allocation. The Linux legs and the
  # sanitizer steps of `.github/workflows/nightly.yml` have libstdc++, which marks nothing. On Linux only: one system is
  # enough for it, and the Darwin legs have libc++ without the sanitizer.
  libcxxAsan = pkgs.llvmPackages_21.libcxxStdenv.mkDerivation {
    name = "clang21-libcxx-asan";
    inherit src;
    dontConfigure = true;
    hardeningDisable = [ "all" ];
    buildPhase = ''
      . tests/unit-flags.sh
      c++ -std=c++20 -O1 -g -fno-omit-frame-pointer -fsanitize=address,undefined -fno-sanitize-recover=all \
        $unitflags -Iinclude -I${headers}/include -Itests -o unit tests/unit_main.cpp tests/test_*.cpp
      # libc++, or the check would show nothing.
      readelf -dW unit | grep NEEDED | grep 'libc++'
      # addr2line, which the compiler's tools have, gives a report its names.
      ASAN_OPTIONS=detect_leaks=1:strict_string_checks=1:allow_addr2line=1 CHECK_PROGRESS=1 timeout -k 10 900 ./unit
    '';
    installPhase = "touch $out";
  };

  report = pkgs.runCommand "sdk-cpp-report" { } ''
    {
      echo "C++ SDK checks, ${pkgs.stdenv.hostPlatform.system}"
      echo "core headers: ${headers}"
      echo "oracle vectors: $(cat ${oracleVectors}/count); corpus: $(wc -l < ${corpus}/corpus.hex) inputs (seed ${toString corpusSeed})"
      echo "C2: $(wc -l < ${c2.goldens}/goldens.txt) golden files; $(wc -l < ${c2.schemaCorpus}/corpus.tsv) schema values; $(cat ${c2.schemaVerdicts}/summary.txt)"
      echo "C2 described again:"
      sed 's/^/  /' ${c2.described}/described.txt
      ${lib.concatStrings (
        lib.mapAttrsToList (n: d: ''
          echo
          echo "### ${n}"
          cat ${d}/report.txt
        '') legs
      )}
    } > $out
  '';
in
{
  lib = {
    inherit (c6) mkLogosCppModule;
    inherit (hostBridge) mkLogosCppHostBridge;
    # The phone targets `mkLogosCppModule` builds for on this host (nix/mobile-module.nix).
    mobileTargets = c6.mobileModule.targets;
  }
  // lib.optionalAttrs forWindows {
    # The SDK's tests with the caller's own Windows compiler: `mkWindowsTestSuite { windowsPkgs = ...; }`.
    mkWindowsTestSuite = windows.mkSuite;
  };
  packages =
    legs
    // c3.packages
    // c4.packages
    // c5.packages
    // c6.packages
    // mobile.packages
    // {
      inherit testBridge testBridgeNames;
      hostBridge = hostBridgeCheck;
      inherit (c2)
        descriptions
        readerHeaders
        cppGen
        described
        rendered
        renderedExtra
        stubs
        goldens
        schemaCorpus
        schemaVerdict
        schemaVerdicts
        schemaResponseRef
        schemaResponses
        declarationRootRef
        accessRoots
        clientNames
        oneContract
        aliasCycleGen
        aliasCycle
        ;
      inherit
        headers
        oracleVectors
        corpus
        nimVerdict
        nimVerdicts
        layoutRef
        report
        ;
      default = report;
    }
    # Packages, and not checks: the first build of them builds the Windows compiler, which takes longer than the
    # job of `nix flake check` may (.github/workflows/nightly.yml has a job of its own).
    // lib.optionalAttrs forWindows {
      windows-test-suite = windows.suite;
      windows-template-module = windows.suite.template;
    };
  checks =
    legs
    // c3.checks
    // c4.checks
    // c5.checks
    // c6.checks
    // mobile.checks
    // lib.optionalAttrs (!isDarwin) { clang21-libcxx-asan = libcxxAsan; }
    // lib.optionalAttrs forWindows { windows-refusals = windows.refusals; }
    // {
      inherit (c2) cppGen described goldens schemaResponses accessRoots clientNames oneContract aliasCycle acceptsAdmission;
      hostBridge = hostBridgeCheck;
    };
  inherit (mobile) apps;
  devShell = pkgs.mkShell {
    LOGOS_C_HEADERS = "${headers}/include";
    shellHook = ''
      echo "logos-sdk-cpp dev shell: core's C headers in \$LOGOS_C_HEADERS"
    '';
  };
}
