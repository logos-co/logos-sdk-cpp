# C5 Consumer runtime, typed client codegen, and `watch_module` conformance suite
# (stepSDK-plan.md §3.5, §4.2-§4.3, §6.2, §7.1 C5).
#
# Describes `watch_module.cddl`, renders `watch_module` provider bindings AND `meter_module_client.hpp`
# via `logos-cpp-gen`, builds `libwatch_module.{so,dylib}` with full runtime hygiene checks
# (exact `.map`/`.exp` exports, zero `STB_GNU_UNIQUE`, zero shared C++ runtime `NEEDED`, zero
# `STATIC_TLS`), and runs `lcn-conform consumer --delivery-bound --lease` (all 5 `standin` end-report
# orders + G339 1024-event delivery bound + the route lease, logos-sdk-common docs/ROUTE-LEASE.md) plus
# cross-compiler consumer->provider conformance! A second `watch_module`, rendered `--confined --async-api`
# (`tests/modules/watch_confined_impl.cpp`), runs `lcn-conform consumer --lease-confined`: the lease on a
# confined module thread (ROUTE-LEASE R8).
{
  pkgs,
  common,
  lcnCommon,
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

  watchDescribed = pkgs.runCommand "c5-watch-described" { nativeBuildInputs = [ lcnCommon ]; } ''
    mkdir -p $out/include
    lcn-common describe --out:$out ${common}/logos_sdk_common/testing/fixtures/watch_module.cddl
    cp $out/*.h $out/include/
    test -s $out/watch_module.lcnbd
    test -s $out/include/watch_module_types.h
  '';

  watchRendered = pkgs.runCommand "c5-watch-rendered" { nativeBuildInputs = [ c2.cppGen ]; } ''
    mkdir -p $out
    logos-cpp-gen render ${watchDescribed}/watch_module.lcnbd --out:$out
    logos-cpp-gen client ${c2.descriptions}/meter_module.lcnbd --out:$out
    test -s $out/watch_module.hpp
    test -s $out/watch_module_module.cpp
    test -s $out/watch_module.map
    test -s $out/watch_module.exp
    test -s $out/meter_module_client.hpp
  '';

  # [ROUTE-LEASE R8] The same contract on a confined module thread.
  watchRenderedConfined = pkgs.runCommand "c5-watch-rendered-confined" { nativeBuildInputs = [ c2.cppGen ]; } ''
    mkdir -p $out
    logos-cpp-gen render ${watchDescribed}/watch_module.lcnbd --out:$out --confined --async-api
    logos-cpp-gen client ${c2.descriptions}/meter_module.lcnbd --out:$out
    test -s $out/watch_module_module.cpp
    test -s $out/meter_module_client.hpp
  '';

  buildWatch =
    {
      name,
      stdenv,
      compiler,
      std ? "c++20",
      exceptions ? true,
      confined ? false,
    }:
    let
      rendered = if confined then watchRenderedConfined else watchRendered;
      impl = if confined then "watch_confined_impl.cpp" else "watch_impl.cpp";
    in
    stdenv.mkDerivation {
      name = "c5-watch-${lib.optionalString confined "confined-"}${name}";
      inherit src;
      dontConfigure = true;
      buildPhase = ''
        mkdir -p build/lib
        cxxflags="-std=${std} -O2 -Wall -Wextra -Wpedantic -Werror -pthread"
        ${lib.optionalString (!exceptions) ''cxxflags="$cxxflags -fno-exceptions"''}
        inc="-Iinclude -I${headers}/include -I${c2.described}/include -I${c2.rendered} -I${watchDescribed}/include -I${rendered}"
        libcommon="-fPIC -fvisibility=hidden -fvisibility-inlines-hidden"
        ${lib.optionalString (!isDarwin && compiler == "gcc") ''libcommon="$libcommon -fno-gnu-unique"''}
        ${if isDarwin then ''
          linkflags="-dynamiclib -Wl,-exported_symbols_list,${rendered}/watch_module.exp"
        '' else ''
          linkflags="-shared -static-libstdc++ -static-libgcc -Wl,--exclude-libs,ALL -Wl,--version-script=${rendered}/watch_module.map -Wl,-z,defs"
        ''}

        echo "building watch_module (${name})..."
        c++ $cxxflags $inc $libcommon $linkflags \
          -o build/lib/libwatch_module.${ext} \
          ${rendered}/watch_module_module.cpp tests/modules/${impl}

        # Verify exact exports and runtime hygiene (§4.4, G617).
        sed -n 's/^    \([A-Za-z_][A-Za-z0-9_]*\);$/\1/p' ${rendered}/watch_module.map | sort > build/want_watch.txt
        ${if isDarwin then ''
          nm -gU build/lib/libwatch_module.${ext} | awk '{print $3}' | sed 's/^_//' | sort > build/got_watch.txt
        '' else ''
          nm -D --defined-only build/lib/libwatch_module.${ext} | awk '{print $3}' | sort > build/got_watch.txt
          u=$(readelf -sW build/lib/libwatch_module.${ext} | grep -c ' UNIQUE ' || true)
          if [ "$u" != 0 ]; then
            echo "FAIL: libwatch_module.${ext} has $u STB_GNU_UNIQUE symbols" >&2
            exit 1
          fi
          needed=$(readelf -dW build/lib/libwatch_module.${ext} | grep NEEDED | sed 's/.*\[\(.*\)\]/\1/' | tr '\n' ' ')
          case "$needed" in
            *libstdc++*|*libgcc_s*|*libc++*)
              echo "FAIL: libwatch_module.${ext} needs shared C++ runtime: $needed" >&2
              exit 1
              ;;
          esac
          if readelf -dW build/lib/libwatch_module.${ext} | grep FLAGS | grep -q STATIC_TLS; then
            echo "FAIL: libwatch_module.${ext} has STATIC_TLS" >&2
            exit 1
          fi
        ''}
        if ! diff -u build/want_watch.txt build/got_watch.txt; then
          echo "FAIL: libwatch_module.${ext} exports differ from watch_module.map" >&2
          exit 1
        fi
      '';
      installPhase = ''
        mkdir -p $out/lib
        cp build/lib/* $out/lib/
      '';
    };

  conformSuite =
    {
      name,
      watchMod,
      watchConfinedMod,
      meterMod,
    }:
    pkgs.runCommand "c5-conform-${name}"
      {
        nativeBuildInputs = [ lcnConform ] ++ lib.optionals (!isDarwin) [ pkgs.binutils ];
      }
      ''
        set -euo pipefail
        mkdir -p $out
        report=$out/report.txt
        {
          echo "=== C5 consumer conformance suite (${name}) ==="
          echo "--- lcn-conform consumer: watch_module -> meter_module (all 5 orders + G339 1024 bound + lease) ---"
          lcn-conform consumer ${watchMod}/lib/libwatch_module.${ext} \
            --module:watch_module \
            --provider:${meterMod}/lib/libmeter_module.${ext} \
            --provider-module:meter_module \
            --delivery-bound --lease | tee out_consumer.txt

          grep -q '^\[PASS\] consumer' out_consumer.txt || {
            echo "FAIL: watch_module did not PASS consumer" >&2
            exit 1
          }
          grep -q '^\[PASS\] delivery_bound' out_consumer.txt || {
            echo "FAIL: watch_module did not PASS delivery_bound" >&2
            exit 1
          }

          # [ROUTE-LEASE R10] 16 cases under each of the 5 orders, and `retry` under `endWithin`.
          leases=$(grep -c '^\[PASS\] lease\[' out_consumer.txt || true)
          test "$leases" -eq 81 || {
            echo "FAIL: watch_module passed $leases lease rows, not 81" >&2
            exit 1
          }

          echo "--- lcn-conform consumer --lease-confined: watch_module (confined + async-api) -> meter_module ---"
          lcn-conform consumer ${watchConfinedMod}/lib/libwatch_module.${ext} \
            --module:watch_module \
            --provider:${meterMod}/lib/libmeter_module.${ext} \
            --provider-module:meter_module \
            --lease-confined | tee out_confined.txt
          # [ROUTE-LEASE R8] 7 cases under each of the 5 orders.
          confined=$(grep -c '^\[PASS\] lease\[confined' out_confined.txt || true)
          test "$confined" -eq 35 || {
            echo "FAIL: the confined watch_module passed $confined lease rows, not 35" >&2
            exit 1
          }

          echo "--- lcn-conform consumer --lease-remote: watch_module over connect_remote -> meter_module ---"
          lcn-conform consumer ${watchMod}/lib/libwatch_module.${ext} \
            --module:watch_module \
            --provider:${meterMod}/lib/libmeter_module.${ext} \
            --provider-module:meter_module \
            --lease-remote | tee out_remote.txt
          # [ROUTE-LEASE R11] 4 cases under each of the 5 orders.
          remote=$(grep -c '^\[PASS\] lease\[admission' out_remote.txt || true)
          test "$remote" -eq 20 || {
            echo "FAIL: watch_module passed $remote lease rows over a remote binding, not 20" >&2
            exit 1
          }

          echo "PASSED C5 consumer conformance suite (${name})"
        } 2>&1 | tee "$report"
      '';

  watchGcc15 = buildWatch { name = "gcc15"; stdenv = pkgs.gcc15Stdenv; compiler = "gcc"; };
  watchGcc15NoExc = buildWatch { name = "gcc15-noexc"; stdenv = pkgs.gcc15Stdenv; compiler = "gcc"; exceptions = false; };
  watchClang21 = buildWatch { name = "clang21"; stdenv = pkgs.llvmPackages_21.stdenv; compiler = "clang"; };
  watchClang21NoExc = buildWatch { name = "clang21-noexc"; stdenv = pkgs.llvmPackages_21.stdenv; compiler = "clang"; exceptions = false; };
  watchConfinedGcc15 = buildWatch { name = "gcc15"; stdenv = pkgs.gcc15Stdenv; compiler = "gcc"; confined = true; };
  watchConfinedGcc15NoExc = buildWatch { name = "gcc15-noexc"; stdenv = pkgs.gcc15Stdenv; compiler = "gcc"; exceptions = false; confined = true; };
  watchConfinedClang21 = buildWatch { name = "clang21"; stdenv = pkgs.llvmPackages_21.stdenv; compiler = "clang"; confined = true; };
  watchConfinedClang21NoExc = buildWatch { name = "clang21-noexc"; stdenv = pkgs.llvmPackages_21.stdenv; compiler = "clang"; exceptions = false; confined = true; };

  linuxChecks = {
    c5-conform-gcc15 = conformSuite {
      name = "gcc15";
      watchMod = watchGcc15;
      watchConfinedMod = watchConfinedGcc15;
      meterMod = c3.packages.c3-modules-gcc15;
    };
    c5-conform-gcc15-noexc = conformSuite {
      name = "gcc15-noexc";
      watchMod = watchGcc15NoExc;
      watchConfinedMod = watchConfinedGcc15NoExc;
      meterMod = c3.packages.c3-modules-gcc15-noexc;
    };
    c5-conform-clang21 = conformSuite {
      name = "clang21";
      watchMod = watchClang21;
      watchConfinedMod = watchConfinedClang21;
      meterMod = c3.packages.c3-modules-clang21;
    };
    c5-conform-cross = conformSuite {
      name = "gcc15-watch-clang21-meter";
      watchMod = watchGcc15;
      watchConfinedMod = watchConfinedGcc15;
      meterMod = c3.packages.c3-modules-clang21;
    };
  };

  darwinChecks = {
    c5-conform-clang21 = conformSuite {
      name = "clang21";
      watchMod = watchClang21;
      watchConfinedMod = watchConfinedClang21;
      meterMod = c3.packages.c3-modules-clang21;
    };
    c5-conform-clang21-noexc = conformSuite {
      name = "clang21-noexc";
      watchMod = watchClang21NoExc;
      watchConfinedMod = watchConfinedClang21NoExc;
      meterMod = c3.packages.c3-modules-clang21-noexc;
    };
  };
in
{
  inherit watchDescribed watchRendered watchRenderedConfined;
  checks = if isDarwin then darwinChecks else linuxChecks;
  packages =
    {
      c5-watch-described = watchDescribed;
      c5-watch-rendered = watchRendered;
      c5-watch-rendered-confined = watchRenderedConfined;
    }
    // (if isDarwin then {
      c5-watch-clang21 = watchClang21;
      c5-watch-clang21-noexc = watchClang21NoExc;
      c5-watch-confined-clang21 = watchConfinedClang21;
    } else {
      c5-watch-gcc15 = watchGcc15;
      c5-watch-gcc15-noexc = watchGcc15NoExc;
      c5-watch-clang21 = watchClang21;
      c5-watch-confined-gcc15 = watchConfinedGcc15;
    })
    // (if isDarwin then darwinChecks else linuxChecks);
}
