# C4 confined mode, async provider API (`_MODULE_async_api`), C++20 coroutines, blocking lanes,
# and full 12-row `lcn-conform` verification (stepSDK-plan.md §3.3-§3.5, §4.2-§4.3, §6.2, §7.1 C4).
{
  pkgs,
  lcnConform,
  src,
  headers,
  c2,
  c3,
}:
let
  inherit (pkgs) lib;
  isDarwin = pkgs.stdenv.hostPlatform.isDarwin;
  ext = if isDarwin then "dylib" else "so";

  # Render confined + async-api bindings for `conform_probe_module` and `sensor_module`.
  renderedConfined = pkgs.runCommand "c4-rendered-confined" { nativeBuildInputs = [ c2.cppGen ]; } ''
    mkdir -p $out
    logos-cpp-gen render ${c2.descriptions}/conform_probe_module.lcnbd --out:$out --confined --async-api
    logos-cpp-gen render ${c2.descriptions}/sensor_module.lcnbd --out:$out --confined --async-api
  '';

  moduleSpecs = [
    { name = "conform_probe_module"; impl = "conform_probe_confined_impl.cpp"; probe = true; typed = false; }
    { name = "sensor_module"; impl = "sensor_confined_impl.cpp"; probe = false; typed = true; }
  ];

  buildModules =
    {
      name,
      stdenv,
      compiler,
      std ? "c++20",
      exceptions ? true,
    }:
    stdenv.mkDerivation {
      name = "c4-modules-${name}";
      inherit src;
      dontConfigure = true;
      buildPhase = ''
        mkdir -p build/lib
        cxxflags="-std=${std} -O2 -Wall -Wextra -Wpedantic -Werror -pthread"
        ${lib.optionalString (!exceptions) ''cxxflags="$cxxflags -fno-exceptions"''}
        inc="-Iinclude -I${headers}/include -I${c2.described}/include -I${renderedConfined}"
        libcommon="-fPIC -fvisibility=hidden -fvisibility-inlines-hidden"
        ${lib.optionalString (!isDarwin && compiler == "gcc") ''libcommon="$libcommon -fno-gnu-unique"''}

        ${lib.concatMapStrings (m: ''
          echo "building confined+async ${m.name} (${name})..."
          ${if isDarwin then ''
            linkflags="-dynamiclib -Wl,-exported_symbols_list,${renderedConfined}/${m.name}.exp"
          '' else ''
            linkflags="-shared -static-libstdc++ -static-libgcc -Wl,--exclude-libs,ALL -Wl,--version-script=${renderedConfined}/${m.name}.map -Wl,-z,defs"
          ''}
          c++ $cxxflags $inc $libcommon $linkflags \
            -o build/lib/lib${m.name}.${ext} \
            ${renderedConfined}/${m.name}_module.cpp tests/modules/${m.impl}

          # Verify exact exports (including _MODULE_async_api) and runtime hygiene (§4.4, G617).
          sed -n 's/^    \([A-Za-z_][A-Za-z0-9_]*\);$/\1/p' ${renderedConfined}/${m.name}.map | sort > build/want_${m.name}.txt
          grep -q '^logos_${m.name}_MODULE_async_api$' build/want_${m.name}.txt || {
            echo "FAIL: ${m.name}.map missing _MODULE_async_api" >&2
            exit 1
          }
          ${if isDarwin then ''
            nm -gU build/lib/lib${m.name}.${ext} | awk '{print $3}' | sed 's/^_//' | sort > build/got_${m.name}.txt
          '' else ''
            nm -D --defined-only build/lib/lib${m.name}.${ext} | awk '{print $3}' | sort > build/got_${m.name}.txt
            u=$(readelf -sW build/lib/lib${m.name}.${ext} | grep -c ' UNIQUE ' || true)
            if [ "$u" != 0 ]; then
              echo "FAIL: lib${m.name}.${ext} has $u STB_GNU_UNIQUE symbols" >&2
              exit 1
            fi
            needed=$(readelf -dW build/lib/lib${m.name}.${ext} | grep NEEDED | sed 's/.*\[\(.*\)\]/\1/' | tr '\n' ' ')
            case "$needed" in
              *libstdc++*|*libgcc_s*|*libc++*)
                echo "FAIL: lib${m.name}.${ext} needs shared C++ runtime: $needed" >&2
                exit 1
                ;;
            esac
            if readelf -dW build/lib/lib${m.name}.${ext} | grep FLAGS | grep -q STATIC_TLS; then
              echo "FAIL: lib${m.name}.${ext} has STATIC_TLS" >&2
              exit 1
            fi
          ''}
          if ! diff -u build/want_${m.name}.txt build/got_${m.name}.txt; then
            echo "FAIL: lib${m.name}.${ext} exports differ from ${m.name}.map" >&2
            exit 1
          fi
        '') moduleSpecs}
      '';
      installPhase = ''
        mkdir -p $out/lib
        cp build/lib/* $out/lib/
      '';
    };

  conformSuite =
    {
      name,
      mods,
      expectPanic ? true,
    }:
    pkgs.runCommand "c4-conform-${name}"
      {
        nativeBuildInputs = [ lcnConform ] ++ lib.optionals (!isDarwin) [ pkgs.binutils ];
      }
      ''
        set -euo pipefail
        mkdir -p $out
        report=$out/report.txt
        {
          echo "=== C4 confined + async-api conformance suite (${name}) ==="

          echo "--- lcn-conform check: conform_probe_module (confined + async_api) ---"
          lcn-conform check ${mods}/lib/libconform_probe_module.${ext} \
            --module:conform_probe_module \
            --desc:${c2.descriptions}/conform_probe_module.lcnbd | tee out_probe.txt
          for row in exports call_surface init dispatch diagnostics async_provider publish destroy_order outstanding_invocations lanes; do
            grep -q "^\[PASS\] $row" out_probe.txt || {
              echo "FAIL: conform_probe_module did not PASS $row" >&2
              exit 1
            }
          done
          ${lib.optionalString expectPanic ''
            grep -q '^\[PASS\] panics' out_probe.txt || {
              echo "FAIL: conform_probe_module did not PASS panics" >&2
              exit 1
            }
          ''}

          echo "--- lcn-conform check: sensor_module (confined + async_api + typed) ---"
          lcn-conform check ${mods}/lib/libsensor_module.${ext} \
            --module:sensor_module \
            --desc:${c2.descriptions}/sensor_module.lcnbd | tee out_sensor.txt
          for row in exports call_surface init dispatch diagnostics typed async_provider; do
            grep -q "^\[PASS\] $row" out_sensor.txt || {
              echo "FAIL: sensor_module (confined+async) did not PASS $row" >&2
              exit 1
            }
          done

          echo "--- lcn-conform coload (confined+async: conform_probe_module + sensor_module) ---"
          lcn-conform coload \
            ${mods}/lib/libconform_probe_module.${ext} \
            ${mods}/lib/libsensor_module.${ext} \
            --module-a:conform_probe_module \
            --module-b:sensor_module

          echo "PASSED C4 confined + async-api conformance suite (${name})"
        } 2>&1 | tee "$report"
      '';

  modsGcc15 = buildModules { name = "gcc15"; stdenv = pkgs.gcc15Stdenv; compiler = "gcc"; };
  modsGcc15NoExc = buildModules { name = "gcc15-noexc"; stdenv = pkgs.gcc15Stdenv; compiler = "gcc"; exceptions = false; };
  modsClang21 = buildModules { name = "clang21"; stdenv = pkgs.llvmPackages_21.stdenv; compiler = "clang"; };
  modsClang21NoExc = buildModules { name = "clang21-noexc"; stdenv = pkgs.llvmPackages_21.stdenv; compiler = "clang"; exceptions = false; };

  crossCoload = pkgs.runCommand "c4-conform-coload" { nativeBuildInputs = [ lcnConform ]; } ''
    set -euo pipefail
    mkdir -p $out
    {
      echo "=== C4 cross-compiler & mixed-mode coload (GCC 15 + Clang 21) ==="
      echo "--- GCC confined+async conform_probe_module + Clang confined+async sensor_module ---"
      lcn-conform coload \
        ${modsGcc15}/lib/libconform_probe_module.${ext} \
        ${modsClang21}/lib/libsensor_module.${ext} \
        --module-a:conform_probe_module \
        --module-b:sensor_module
      echo "--- Clang confined+async conform_probe_module + GCC shared meter_module ---"
      lcn-conform coload \
        ${modsClang21}/lib/libconform_probe_module.${ext} \
        ${c3.packages.c3-modules-gcc15}/lib/libmeter_module.${ext} \
        --module-a:conform_probe_module \
        --module-b:meter_module
      echo "PASSED C4 cross-compiler & mixed-mode coload"
    } 2>&1 | tee $out/report.txt
  '';

  linuxChecks = {
    c4-conform-gcc15 = conformSuite { name = "gcc15"; mods = modsGcc15; expectPanic = true; };
    c4-conform-gcc15-noexc = conformSuite { name = "gcc15-noexc"; mods = modsGcc15NoExc; expectPanic = false; };
    c4-conform-clang21 = conformSuite { name = "clang21"; mods = modsClang21; expectPanic = true; };
    c4-conform-coload = crossCoload;
  };
  darwinChecks = {
    c4-conform-clang21 = conformSuite { name = "clang21"; mods = modsClang21; expectPanic = true; };
    c4-conform-clang21-noexc = conformSuite { name = "clang21-noexc"; mods = modsClang21NoExc; expectPanic = false; };
  };
in
{
  inherit renderedConfined;
  checks = if isDarwin then darwinChecks else linuxChecks;
  packages =
    {
      c4-rendered-confined = renderedConfined;
    }
    // (if isDarwin then {
      c4-modules-clang21 = modsClang21;
      c4-modules-clang21-noexc = modsClang21NoExc;
    } else {
      c4-modules-gcc15 = modsGcc15;
      c4-modules-gcc15-noexc = modsGcc15NoExc;
      c4-modules-clang21 = modsClang21;
    })
    // (if isDarwin then darwinChecks else linuxChecks);
}
