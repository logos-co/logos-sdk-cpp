#!/bin/sh
# tests/run-leg.sh: one compiler leg of C1's and C2's checks (nix/checks.nix runs it in a derivation;
# it runs as well in the dev shell). Every step prints an "ok" or "FAIL" line; the leg fails on any FAIL.
#
# Environment:
#   CC, CXX          the leg's compilers
#   STD              the C++ standard (c++20, c++23)
#   EXCEPTIONS       1, or 0 for -fno-exceptions
#   COMPILER         gcc or clang (gcc adds -fno-gnu-unique to the probe libraries, G617)
#   HEADERS          the directory holding core's logos_types.h
#   ORACLE_TSV       core's oracle vectors as expect<TAB>hex<TAB>note lines
#   ORACLE_COUNT     how many vectors core's JSON holds
#   CORPUS           the differential corpus, one hex input per line
#   NIM_VERDICTS     the Nim kit's verdicts on CORPUS
#   LAYOUT_REF       the reference layout (the default C compiler's), or empty
#   C2_HEADERS       C2: the C headers `lcn-gen describe` writes beside the descriptions
#   C2_READER_HEADERS  C2: the C header of the format's own description (the renderer's reader)
#   C2_EXTRA         C2: the renders of the SDK-only test descriptions
#   C2_STUBS         C2: the test stubs of every binding's hooks
#   C2_CORPUS        C2: the schema differential's corpus; unset, the leg runs C1's checks only
#   C2_VERDICTS      C2: the Nim kit's schema verdicts on C2_CORPUS
#   BRIDGE           a host app's bridge, as nix/checks.nix `testBridge` writes it; unset, the leg leaves it out
#   BRIDGE_NAMES     the same for `testBridgeNames`
set -u
here=$(cd "$(dirname "$0")" && pwd)
root=$(dirname "$here")
os=$(uname -s)
fail=0
say() { echo "$@"; }
bad() { echo "FAIL $*"; fail=1; }

. "$here/unit-flags.sh" # warnflags, unitflags
cxxflags="-std=$STD -O2 $warnflags -I$root/include -I$HEADERS -I$root/tests"
cflags="-std=c11 -O2 -Wall -Wextra -Wpedantic -Werror -I$HEADERS"
if [ "$EXCEPTIONS" = 0 ]; then cxxflags="$cxxflags -fno-exceptions"; fi

say "== leg: $($CXX --version | head -1), -std=$STD, exceptions $EXCEPTIONS, $os"

# 1. The unit suites. Each test's name is shown as it begins, and a run that has not ended after
#    UNIT_LIMIT seconds (900 by default) is ended: the last name shown is the test that did not end.
limit=${UNIT_LIMIT:-900}
bound=
if command -v timeout > /dev/null 2>&1; then bound="timeout -k 10 $limit"; fi
unitflags="$cxxflags $unitflags"
if [ -n "${C2_HEADERS:-}" ]; then unitflags="$unitflags -I$C2_HEADERS"; fi
if $CXX $unitflags -o unit "$root"/tests/unit_main.cpp "$root"/tests/test_*.cpp; then
  { CHECK_PROGRESS=1 $bound ./unit 2>&1 > unit.txt; echo $? > unit.rc; } | tee unit.err | while IFS= read -r line; do
    case $line in "     test "*) echo "$line" ;; esac
  done
  rc=$(cat unit.rc)
  if [ "$rc" = 0 ]; then
    say "ok   $(tail -1 unit.txt)"
  elif [ -n "$bound" ] && { [ "$rc" = 124 ] || [ "$rc" = 137 ]; }; then
    cat unit.txt; bad "unit suites: no end after $limit s, in $(grep '^     test ' unit.err | tail -1 | sed 's/^     test //')"
  else
    cat unit.txt; bad "unit suites (exit $rc)"
  fi
  grep '^     race:' unit.txt || true
else
  bad "unit suites do not compile"
fi

# 2. The oracle's vectors.
if $CXX $cxxflags -o oracle "$root"/tests/oracle.cpp; then
  if ./oracle "$ORACLE_TSV" "$ORACLE_COUNT" > oracle.txt; then say "ok   $(tail -1 oracle.txt)"; sed 's/^/     /' oracle.txt | grep -v 'oracle:'; else cat oracle.txt; bad "oracle vectors"; fi
else
  bad "oracle does not compile"
fi

# 3. The differential run against the Nim kit's decoder.
if $CXX $cxxflags -o diff_verdict "$root"/tests/diff_verdict.cpp; then
  if ./diff_verdict "$CORPUS" verdicts.txt; then
    if cmp -s verdicts.txt "$NIM_VERDICTS"; then
      say "ok   differential: $(wc -l < "$CORPUS" | tr -d ' ') inputs x 3 option sets, verdicts and offsets equal to the Nim kit's"
      awk '{for (i = 1; i <= 3; i++) { v = $i; sub(/@.*/, "", v); n[i " " v]++ }} END {for (k in n) print k, n[k]}' verdicts.txt | sort | sed 's/^/     /'
    else
      bad "differential: verdicts differ from the Nim kit's"
      paste -d '|' "$CORPUS" verdicts.txt "$NIM_VERDICTS" | awk -F'|' '$2 != $3 {print "     " substr($1, 1, 80) ": c++ " $2 " / nim " $3; if (++n == 20) exit}'
    fi
  else
    bad "differential: a decoded input did not re-encode"
  fi
else
  bad "diff_verdict does not compile"
fi

# 4. The layout: the C compiler and the C++ compiler agree, and agree with the reference.
if $CC $cflags -I"$root"/tests/layout -o probe_c "$root"/tests/layout/probe_c.c &&
   $CXX $cxxflags -I"$root"/tests/layout -o probe_cpp "$root"/tests/layout/probe_cpp.cpp; then
  ./probe_c > layout_c.txt
  ./probe_cpp > layout_cpp.txt
  if diff layout_c.txt layout_cpp.txt > layout.diff; then
    say "ok   layout: C and C++ agree on $(grep -c '^record' layout_c.txt) records, $(grep -c '^field' layout_c.txt) fields, $(grep -c '^scalar' layout_c.txt) scalars"
  else
    cat layout.diff; bad "layout: C and C++ differ"
  fi
  if [ -n "${LAYOUT_REF:-}" ]; then
    if diff "$LAYOUT_REF" layout_c.txt > layout_ref.diff; then say "ok   layout equal to the reference compiler's"; else cat layout_ref.diff; bad "layout differs from the reference"; fi
  fi
  if [ "$COMPILER" = clang ]; then
    if out=$(sh "$root"/tests/layout/complete.sh "$CC" "$HEADERS" layout_c.txt); then say "$out"; else echo "$out"; fail=1; fi
  fi
else
  bad "layout probes do not compile"
fi

# 5. The probe library, built as a module library is (stepSDK-plan.md §4.4; G617), loaded twice by a
#    C host.
exports="$root"/tests/probe/exports.txt
libflags="$cxxflags -fPIC -fvisibility=hidden -fvisibility-inlines-hidden -I$root/tests/probe"
if [ "$os" = Darwin ]; then
  sed 's/^/_/' "$exports" > exports.exp
  libflags="$libflags -dynamiclib -Wl,-exported_symbols_list,exports.exp"
  ext=dylib
else
  { echo "{ global:"; sed 's/$/;/' "$exports"; echo "local: *; };"; } > exports.map
  libflags="$libflags -shared -static-libstdc++ -static-libgcc -Wl,--exclude-libs,ALL -Wl,--version-script=exports.map -Wl,-z,defs"
  if [ "$COMPILER" = gcc ]; then libflags="$libflags -fno-gnu-unique"; fi
  ext=so
fi
built=1
for n in a b c; do
  $CXX $libflags -o libc1probe_$n.$ext "$root"/tests/probe/probe.cpp || { bad "probe library $n does not build"; built=0; }
done
if [ $built = 1 ]; then
  sort "$exports" > want.txt
  for n in a b; do
    lib=libc1probe_$n.$ext
    if [ "$os" = Darwin ]; then
      nm -gU $lib | awk '{print $3}' | sed 's/^_//' | sort > got.txt
    else
      nm -D --defined-only $lib | awk '{print $3}' | sort > got.txt
    fi
    if diff want.txt got.txt > exports.diff; then say "ok   $lib exports exactly the list ($(wc -l < got.txt | tr -d ' ') symbols)"; else cat exports.diff; bad "$lib exports differ from the list"; fi
    if [ "$os" != Darwin ]; then
      u=$(readelf -sW $lib | grep -c ' UNIQUE ' || true)
      [ "$u" = 0 ] && say "ok   $lib: no STB_GNU_UNIQUE symbol" || bad "$lib has $u UNIQUE symbols"
      needed=$(readelf -dW $lib | grep NEEDED | sed 's/.*\[\(.*\)\]/\1/' | tr '\n' ' ')
      case "$needed" in
        *libstdc++*|*libgcc_s*|*libc++*) bad "$lib needs a shared C++ runtime: $needed" ;;
        *) say "ok   $lib needs only: $needed" ;;
      esac
      if readelf -dW $lib | grep FLAGS | grep -q STATIC_TLS; then bad "$lib has STATIC_TLS"; else say "ok   $lib: no STATIC_TLS"; fi
    else
      say "     $lib links: $(otool -L $lib 2>/dev/null | tail -n +2 | awk '{print $1}' | tr '\n' ' ')"
    fi
  done
  if $CC $cflags -I"$root"/tests/probe -o host "$root"/tests/probe/host.c -ldl -pthread 2> host.cc.err ||
     $CC $cflags -I"$root"/tests/probe -o host "$root"/tests/probe/host.c -pthread; then
    if ./host ./libc1probe_a.$ext ./libc1probe_b.$ext ./libc1probe_c.$ext > host.txt 2> host.err; then say "ok   $(tail -1 host.txt)"; grep '^     ' host.txt || true; else cat host.txt; bad "probe host"; fi
    # Again with the process's C++ runtime, whose terminate handlers then form one chain.
    if [ "$os" != Darwin ]; then
      sharedflags=$(echo "$libflags" | sed 's/-static-libstdc++ -static-libgcc//')
      if $CXX $sharedflags -o libc1shared_a.so "$root"/tests/probe/probe.cpp &&
         readelf -dW libc1shared_a.so | grep NEEDED | grep -q 'libstdc++\|libc++' &&
         cp libc1shared_a.so libc1shared_b.so && cp libc1shared_a.so libc1shared_c.so; then
        if ./host ./libc1shared_a.so ./libc1shared_b.so ./libc1shared_c.so > host.txt 2> host.err; then say "ok   shared C++ runtime: $(tail -1 host.txt)"; else cat host.txt; bad "probe host, shared C++ runtime"; fi
      else
        bad "probe libraries with a shared C++ runtime do not build"
      fi
    fi
  else
    cat host.cc.err; bad "host does not compile"
  fi
fi

# 6. C2, when the leg has its inputs: every render compiles alone, and all of them in two units of
#    one program; the generated validators and coders against the Nim kit's verdicts; a marked
#    method's typed entry, which erases its locals; and a module
#    library over each binding's `<stem>_module.cpp`, its hooks linked to the test stubs, exports
#    exactly its list.
if [ -n "${C2_CORPUS:-}" ]; then
  gen="$root/include/logos/sdk/gen"
  reader="$root/tools/logos-cpp-gen/gen"
  c2flags="$cxxflags -I$C2_HEADERS -I$C2_READER_HEADERS -I$root/tests/goldens -I$reader -I$C2_EXTRA -I$root/tests/c2"
  n=0
  for h in "$gen"/*.hpp "$reader"/*.hpp "$root"/tests/goldens/*.hpp "$C2_EXTRA"/*.hpp; do
    b=$(basename "$h")
    case "$h" in "$gen"/*) echo "#include <logos/sdk/gen/$b>" > alone.cpp ;; *) echo "#include \"$b\"" > alone.cpp ;; esac
    # -c, not -fsyntax-only: clang refuses the linker flags the Nix wrapper adds to a compile that links nothing
    if $CXX $c2flags -c -o alone.o alone.cpp 2> alone.err; then n=$((n + 1)); else head -20 alone.err; bad "$b does not compile alone"; fi
  done
  say "     $n renders compile alone"
  if $CXX $c2flags -o link "$root"/tests/c2/link_a.cpp "$root"/tests/c2/link_b.cpp; then
    if ./link; then say "ok   every render in two units of one program"; else bad "renders in two units: the tables differ"; fi
  else
    bad "renders in two units do not link"
  fi
  if $CXX $c2flags -o schema_check "$root"/tests/c2/schema_check.cpp; then
    if ./schema_check check "$C2_CORPUS" "$C2_VERDICTS" > schema.txt 2> schema.err; then
      say "ok   $(tail -1 schema.txt)"
    else
      sed 's/^/     /' schema.err | head -40; tail -1 schema.txt; bad "schema differential"
    fi
  else
    bad "schema_check does not compile"
  fi
  if $CXX $c2flags -fvisibility=hidden -pthread -o marked_call "$root"/tests/c2/marked_call.cpp \
       "$root"/tests/c2/marked_input.cpp "$root"/tests/test_secret_scan.cpp "$root"/tests/goldens/ledger_module_module.cpp; then
    if ./marked_call > marked.txt; then say "ok   $(tail -1 marked.txt)"; else cat marked.txt; bad "marked typed call"; fi
  else
    bad "marked_call does not compile"
  fi
  m=0
  for mod in "$root"/tests/goldens/*_module.cpp "$C2_EXTRA"/*_module.cpp; do
    [ -e "$mod" ] || continue
    stem=$(basename "$mod" _module.cpp)
    dir=$(dirname "$mod")
    sed -n 's/^    \([A-Za-z_][A-Za-z0-9_]*\);$/\1/p' "$dir/$stem.map" | sort > want_$stem.txt
    grep -v '^#' "$dir/$stem.exp" | sed 's/^_//' | sort > exp_$stem.txt
    diff want_$stem.txt exp_$stem.txt > /dev/null || bad "$stem: its .map and .exp name different symbols"
    if [ "$os" = Darwin ]; then
      mflags="-dynamiclib -Wl,-exported_symbols_list,$dir/$stem.exp"
    else
      mflags="-shared -static-libstdc++ -static-libgcc -Wl,--exclude-libs,ALL -Wl,--version-script=$dir/$stem.map -Wl,-z,defs"
      if [ "$COMPILER" = gcc ]; then mflags="$mflags -fno-gnu-unique"; fi
    fi
    lib=lib_$stem.$ext
    if $CXX $c2flags -I"$gen" -I"$dir" -fPIC -fvisibility=hidden -fvisibility-inlines-hidden $mflags -o $lib \
         "$mod" "$C2_STUBS/${stem}_stubs.cpp" 2> lib_$stem.err; then
      if [ "$os" = Darwin ]; then
        nm -gU $lib | awk '{print $3}' | sed 's/^_//' | sort > got_$stem.txt
      else
        nm -D --defined-only $lib | awk '{print $3}' | sort > got_$stem.txt
        u=$(readelf -sW $lib | grep -c ' UNIQUE ' || true)
        [ "$u" = 0 ] || bad "$lib has $u UNIQUE symbols"
        needed=$(readelf -dW $lib | grep NEEDED | sed 's/.*\[\(.*\)\]/\1/' | tr '\n' ' ')
        case "$needed" in *libstdc++*|*libgcc_s*|*libc++*) bad "$lib needs a shared C++ runtime: $needed" ;; esac
      fi
      if diff want_$stem.txt got_$stem.txt > exports_$stem.diff; then m=$((m + 1)); else cat exports_$stem.diff; bad "$lib exports differ from its list"; fi
    else
      head -30 lib_$stem.err; bad "the module library over ${stem}_module.cpp does not build"
    fi
  done
  say "     $m module libraries export exactly their lists, hooks stubbed"
fi

# 7. A host app's bridge as `lib.mkLogosCppHostBridge` writes it: started through the table that an app registers, over
#    the unit suites' mock; and one whose names are C++ keywords or the class's own.
if [ -n "${BRIDGE:-}" ]; then
  if $CC $cflags -I"$BRIDGE/include" -c -o bridge_static.o "$BRIDGE/src/app_bridge_static.c" &&
     $CXX $unitflags -I"$BRIDGE/include" -o host_bridge "$root"/tests/unit_main.cpp \
       "$root"/tests/host_bridge/test_app_bridge.cpp "$BRIDGE"/src/*.cpp bridge_static.o; then
    if CHECK_PROGRESS=1 $bound ./host_bridge > host_bridge.txt 2> host_bridge.err; then
      say "ok   a rendered host bridge: $(tail -1 host_bridge.txt)"
    else
      cat host_bridge.txt; tail -1 host_bridge.err; bad "the rendered host bridge"
    fi
  else
    bad "the rendered host bridge does not compile"
  fi
  if $CC $cflags -I"$BRIDGE_NAMES/include" -c -o names_static.o "$BRIDGE_NAMES/src/names_static.c" &&
     $CXX $unitflags -I"$BRIDGE_NAMES/include" -o bridge_names "$root"/tests/host_bridge/names.cpp \
       "$BRIDGE_NAMES"/src/*.cpp names_static.o && ./bridge_names; then
    say "ok   a rendered host bridge with names of C++ and of its own class"
  else
    bad "the rendered host bridge with names of C++ and of its own class"
  fi
fi

if [ $fail = 0 ]; then say "PASSED leg"; else say "FAILED leg"; fi
exit $fail
