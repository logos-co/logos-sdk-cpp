# The SDK's tests for x86_64 Windows, built on x86_64 Linux: the unit suites, the runs against the Nim kit's decoder and
# validators, the layout, the probe library and its host, and the test modules as DLLs, built with the package's own
# CMake function. Nothing here runs a Windows program: `run-suite.ps1`, beside the programs, does that on a Windows
# machine. What can be judged by reading is judged here: `logos-module-check` over every DLL.
#
# `mkSuite` takes the caller's Windows package set, so that a package built with another MinGW compiler than
# nixpkgs' `pkgsCross.ucrt64` can run the same tests with its own.
{
  pkgs,
  src,
  headers,
  c1,
  c2,
  c3,
  c4,
  c5,
  logosSdkCpp,
  mkLogosCppModule,
  templateGenerated,
  testBridge,
}:
let
  inherit (pkgs) lib;

  # As nix/c3.nix, nix/c4.nix and nix/c5.nix build them.
  modules = [
    { name = "meter_module"; impl = "meter_impl.cpp"; dir = c2.rendered; }
    { name = "sensor_module"; impl = "sensor_impl.cpp"; dir = c2.rendered; }
    { name = "shapes_module"; impl = "shapes_impl.cpp"; dir = c2.rendered; }
    { name = "tuner_module"; impl = "tuner_impl.cpp"; dir = c2.rendered; }
    { name = "metrics_only_module"; impl = "metrics_only_impl.cpp"; dir = c2.renderedExtra; }
    { name = "idle_module"; impl = "idle_impl.cpp"; dir = c2.renderedExtra; }
    { name = "coverage_module"; impl = "coverage_impl.cpp"; dir = c2.rendered; }
    { name = "conform_probe_module"; impl = "conform_probe_impl.cpp"; dir = c2.rendered; }
    { name = "watch_module"; impl = "watch_impl.cpp"; dir = c5.watchRendered; }
    { name = "conform_probe_module"; impl = "conform_probe_confined_impl.cpp"; dir = c4.renderedConfined; out = "confined"; }
    { name = "sensor_module"; impl = "sensor_confined_impl.cpp"; dir = c4.renderedConfined; out = "confined"; }
    { name = "watch_module"; impl = "watch_confined_impl.cpp"; dir = c5.watchRenderedConfined; out = "confined"; }
  ];
  moduleList = lib.concatMapStringsSep ";" (m: "${m.name}|${m.impl}|${m.dir}|${m.out or "shared"}") modules;
  # The steps of run-suite.ps1: one for each module but tuner_module, with exceptions and without, and the others.
  steps = 22 + 2 * (lib.length modules - 1);
  moduleIncludes = lib.concatStringsSep ";" [
    "${headers}/include"
    "${c2.described}/include"
    "${c2.rendered}"
    "${c2.renderedExtra}"
    "${c5.watchDescribed}/include"
  ];

  mkTemplate =
    windowsPkgs:
    mkLogosCppModule {
      pname = "logos-cpp-template-greeter-windows";
      version = "0.1.0";
      src = ../template;
      moduleName = "greeter_module";
      exportsFile = "${templateGenerated}/greeter_module.map";
      cmakeFlags = [ "-DLOGOS_GENERATED_DIR=${templateGenerated}" ];
      inherit windowsPkgs;
    };

  mkSuite =
    { windowsPkgs }:
    let
      template = mkTemplate windowsPkgs;
      build = windowsPkgs.buildPackages;
    in
    windowsPkgs.stdenv.mkDerivation {
      name = "logos-sdk-cpp-windows-test-suite";
      inherit src;
      nativeBuildInputs = [
        build.cmake
        build.python3
        logosSdkCpp
      ];
      dontConfigure = true;
      # The programs run from where they are copied to, and the checks below read what is delivered.
      dontFixup = true;
      buildPhase = ''
        runHook preBuild
        set -eo pipefail
        mkdir -p suite/bin suite/lib suite/data work
        . tests/unit-flags.sh
        # -pthread is POSIX's: the compiler's own thread library needs no flag here.
        warnflags=''${warnflags/-pthread/} unitflags=''${unitflags/-pthread/}
        strict="-O2 $warnflags"
        inc="-Itests/windows/include -Iinclude -I${headers}/include -Itests"
        cxx() { echo "+ $*"; $CXX -std=c++20 "$@"; }
        cc() { echo "+ $*"; $CC -std=c11 -O2 -Wall -Wextra -Wpedantic -Werror -Itests/windows/include -I${headers}/include "$@"; }

        # The unit suites, with exceptions and without: a file at a time, for their size.
        for v in unit unit-noexc; do
          extra=
          if [ $v = unit-noexc ]; then extra=-fno-exceptions; fi
          mkdir work/$v
          printf '%s\n' tests/unit_main.cpp tests/test_*.cpp | xargs -P "''${NIX_BUILD_CORES:-1}" -I{} sh -c '
            o=$1/$(basename "$2" .cpp).o; shift 2
            "$@" -o "$o"
          ' sh work/$v {} $CXX -std=c++20 -O2 $unitflags $extra $inc -I${c2.described}/include -c {}
          cxx -static -o suite/bin/$v.exe work/$v/*.o -lbcrypt -lwinmm
        done

        cxx $strict $inc -static -o suite/bin/oracle.exe tests/oracle.cpp
        cxx $strict $inc -static -o suite/bin/diff_verdict.exe tests/diff_verdict.cpp
        cc -Itests/layout -static -o suite/bin/probe_c.exe tests/layout/probe_c.c
        cxx $strict $inc -Itests/layout -static -o suite/bin/probe_cpp.exe tests/layout/probe_cpp.cpp
        cp ${c1.oracleVectors}/vectors.tsv suite/data/vectors.tsv
        cp ${c1.oracleVectors}/count suite/data/vectors.count
        cp ${c1.corpus}/corpus.hex suite/data/corpus.hex
        cp ${c1.nimVerdicts}/verdicts.txt suite/data/nim-verdicts.txt
        cp ${c1.layoutRef} suite/data/layout-linux.txt

        ${c2.legEnv}
        c2inc="$inc -I$C2_HEADERS -I$C2_READER_HEADERS -Itests/goldens -Itools/logos-cpp-gen/gen -I$C2_EXTRA -Itests/c2"
        cxx $strict $c2inc -static -o suite/bin/link.exe tests/c2/link_a.cpp tests/c2/link_b.cpp -lbcrypt
        cxx $strict $c2inc -static -o suite/bin/schema_check.exe tests/c2/schema_check.cpp
        cxx $strict $c2inc -static -o suite/bin/marked_call.exe tests/c2/marked_call.cpp tests/c2/marked_input.cpp \
          tests/test_secret_scan.cpp tests/goldens/ledger_module_module.cpp
        cxx $strict $inc -static -o suite/bin/windows_first.exe tests/windows/windows_first.cpp -lbcrypt
        # The rendered host bridge, started through the table that an app registers.
        cc -I${testBridge}/include -c -o work/bridge_static.o ${testBridge}/src/app_bridge_static.c
        cxx -O2 $unitflags $inc -I${testBridge}/include -I${c2.described}/include -static -o suite/bin/host_bridge.exe \
          tests/unit_main.cpp tests/host_bridge/test_app_bridge.cpp ${testBridge}/src/*.cpp work/bridge_static.o \
          -lbcrypt -lwinmm
        cp $C2_CORPUS suite/data/schema-corpus.tsv
        cp $C2_VERDICTS suite/data/schema-verdicts.txt

        # The probe library's three copies and their host; its export list is a .def file, as a module's is.
        { echo EXPORTS; sed 's/^/    /' tests/probe/exports.txt; } > work/probe.def
        for v in exc noexc; do
          extra=
          if [ $v = noexc ]; then extra=-fno-exceptions; fi
          mkdir -p suite/lib/probe-$v
          for n in a b c; do
            cxx $strict $inc $extra -Itests/probe -fvisibility=hidden -shared -static -Wl,--no-insert-timestamp \
              -o suite/lib/probe-$v/libc1probe_$n.dll tests/probe/probe.cpp work/probe.def
          done
          for n in a b c; do
            logos-module-check suite/lib/probe-$v/libc1probe_$n.dll --exports tests/probe/exports.txt
          done
        done
        cc -Itests/windows/include/c -Itests/probe -static -o suite/bin/host.exe tests/probe/host.c

        # The test modules.
        for v in exc noexc; do
          extra=OFF
          if [ $v = noexc ]; then extra=ON; fi
          cmake -S tests/windows/modules -B work/modules-$v -G "Unix Makefiles" \
            -DCMAKE_SYSTEM_NAME=Windows -DCMAKE_C_COMPILER=$CC -DCMAKE_CXX_COMPILER=$CXX -DCMAKE_RC_COMPILER=$WINDRES \
            -DCMAKE_BUILD_TYPE=Release -DCMAKE_PREFIX_PATH=${logosSdkCpp} -DLOGOS_NO_EXCEPTIONS=$extra \
            "-DLOGOS_TEST_MODULES=${moduleList}" "-DLOGOS_TEST_INCLUDES=${moduleIncludes}"
          cmake --build work/modules-$v -j "''${NIX_BUILD_CORES:-1}"
          mkdir -p suite/lib/modules-$v
          cp -r work/modules-$v/shared work/modules-$v/confined suite/lib/modules-$v/
          IFS=';' read -ra modules <<< "${moduleList}"
          for m in "''${modules[@]}"; do
            IFS='|' read -r name _ dir mode <<< "$m"
            logos-module-check suite/lib/modules-$v/$mode/lib$name.dll --exports $dir/$name.map
          done
        done
        cp ${template}/lib/libgreeter_module.dll suite/lib/
        cxx $strict $inc -I${c2.described}/include -I${c2.rendered} -static -o suite/bin/test_provider.exe tests/c3/test_provider.cpp
        cp ${c3.vectors}/vectors.cbor suite/data/vectors.cbor

        # Two modules beside a library that uses the compiler's shared C++ runtime, which lies in the program's folder.
        cxx $strict $inc -I${c2.described}/include -static -o suite/bin/test_coload.exe tests/c6/test_p5_dual_coload.cpp
        # What the shared watch_module reads as it starts.
        cxx $strict $inc -I${c2.described}/include -I${c2.rendered} -I${c5.watchRendered} -static -o suite/bin/watch_commands.exe \
          tests/windows/watch_commands.cpp -lbcrypt
        cxx $strict -shared -o suite/bin/shared_cpp_preload.dll tests/c6/shared_cpp_preload.cpp
        dlls() { $OBJDUMP -p "$1" | sed -n 's/^[[:space:]]*DLL Name: //p'; }
        dlls suite/bin/shared_cpp_preload.dll | grep -qx 'libstdc++-6.dll' || { echo "FAIL: the preload has a C++ runtime of its own" >&2; exit 1; }
        for round in 1 2 3; do
          for d in $(for f in suite/bin/*.dll; do dlls $f; done | sort -u); do
            [ -e suite/bin/$d ] && continue
            found=$(for p in $($CXX -print-search-dirs | sed -n 's/^libraries: =//p' | tr ':' ' ') ${lib.getLib windowsPkgs.stdenv.cc.cc}/x86_64-w64-mingw32/lib ${lib.getBin (windowsPkgs.threads.package or windowsPkgs.windows.mcfgthreads)}/bin; do
              [ -e "$p/$d" ] && echo "$p/$d" && break; done || true)
            if [ -n "$found" ]; then cp -L "$found" suite/bin/; fi
          done
        done

        python3 tests/windows/module_check_faults.py ${logosSdkCpp}/bin/logos-module-check \
          suite/lib/modules-exc/shared/libmeter_module.dll ${c2.rendered}/meter_module.map suite/bin/shared_cpp_preload.dll

        # Every program needs Windows' own libraries only: nothing else has to be copied along.
        for f in suite/bin/*.exe; do
          for d in $(dlls $f); do
            case "$d" in
              KERNEL32.dll|ntdll.dll|bcrypt.dll|WINMM.dll|api-ms-win-crt-*) ;;
              *) echo "FAIL: $f needs $d" >&2; exit 1 ;;
            esac
          done
        done
        $CXX --version | head -1 > suite/data/compiler.txt
        echo ${toString steps} > suite/data/rows.count
        cp tests/windows/run-suite.ps1 suite/
        runHook postBuild
      '';
      installPhase = ''
        cp -r suite $out
      '';
      passthru = { inherit template; };
    };
in
{
  inherit mkSuite;
  suite = mkSuite { windowsPkgs = pkgs.pkgsCross.ucrt64; };

  # What a Windows module cannot be, refused when it is evaluated.
  refusals =
    let
      base = {
        pname = "logos-cpp-refused-windows";
        src = ../template;
        moduleName = "greeter_module";
        exportsFile = "${templateGenerated}/greeter_module.map";
      };
      refused = args: !(builtins.tryEval (mkLogosCppModule (base // args)).drvPath).success;
      windowsPkgs = pkgs.pkgsCross.ucrt64;
    in
    assert lib.assertMsg (refused { windowsPkgs = pkgs; }) "mkLogosCppModule took this host's packages for Windows";
    assert lib.assertMsg (refused { windowsPkgs = pkgs.pkgsCross.mingwW64; }) "mkLogosCppModule took a package set with msvcrt";
    assert lib.assertMsg (refused { inherit windowsPkgs; target = "aarch64-linux-android"; }) "mkLogosCppModule took a phone's target for Windows";
    assert lib.assertMsg (refused { inherit windowsPkgs; placement = "process"; sharedRuntime = true; }) "mkLogosCppModule took a shared C++ runtime for Windows";
    pkgs.runCommand "windows-refusals" { } ''
      echo "ok   mkLogosCppModule refuses four faults of a Windows build" | tee $out
    '';
}
