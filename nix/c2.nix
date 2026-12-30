# C2's inputs and checks (stepSDK-plan.md §7.1 C2): the renderer, every packaged description
# described again by core's `lcn-gen describe` from the sources it carries, the goldens rendered
# again and compared with the committed ones, and the schema differential's corpus and the Nim kit's
# verdicts on it. The compiler legs (nix/checks.nix, tests/run-leg.sh) compile the goldens and run
# the differential's C++ side.
{
  pkgs,
  common,
  lcnCommon,
  src,
  headers,
}:
let
  inherit (pkgs) lib;

  # [IMPL] The descriptions logos-sdk-common packages: their renders are the committed goldens. The
  # format's own description renders the renderer's description reader (G602).
  packaged = [
    "logos_sdk_common/codegen/logos_common.lcnbd"
    "logos_sdk_common/codegen/lcn_NS_bridge.lcnbd"
    "logos_sdk_common/codegen/lcn_NS_description.lcnbd"
    "logos_sdk_common/contracts/generated/lcn_NS_storage_fetch.lcnbd"
    "logos_sdk_common/contracts/logos_runtime_control.lcnbd"
    "logos_sdk_common/testing/generated/beacon_module.lcnbd"
    "logos_sdk_common/testing/generated/conform_probe.lcnbd"
    "logos_sdk_common/testing/generated/conform_probe_module.lcnbd"
    "logos_sdk_common/testing/generated/coverage_module.lcnbd"
    "logos_sdk_common/testing/generated/fetch_fake_module.lcnbd"
    "logos_sdk_common/testing/generated/ledger_module.lcnbd"
    "logos_sdk_common/testing/generated/meter_module.lcnbd"
    "logos_sdk_common/testing/generated/sensor_module.lcnbd"
    "logos_sdk_common/testing/generated/shapes_module.lcnbd"
    "logos_sdk_common/testing/generated/tuner_module.lcnbd"
  ];
  # The test descriptions in logos-sdk-common (tests/generated): rendered and checked as extra
  # coverage, not goldens.
  sdkOnly = [
    "tests/generated/demo.lcnbd"
    "tests/generated/gauge_module.lcnbd"
    "tests/generated/idle_module.lcnbd"
    "tests/generated/metrics_only_module.lcnbd"
    "tests/generated/metrics_provider.lcnbd"
    "tests/generated/quiet_module.lcnbd"
    "tests/generated/recursive.lcnbd"
    "tests/generated/tally_module.lcnbd"
  ];
  # Where a packaged render is committed: the system contracts' headers ship with the SDK, the
  # format's own is the renderer's reader, and the rest are test goldens.
  shippedHeaders = [
    "logos_common.hpp"
    "lcn_NS_storage_fetch.hpp"
    "logos_runtime_control.hpp"
  ];
  copyAll = ps: lib.concatMapStrings (p: "cp ${common}/${p} $out/\n") ps;

  # Every description, flat; the two lists must name every .lcnbd logos-sdk-common commits, but for
  # its bad-name fixtures (`badNames`).
  descriptions = pkgs.runCommand "c2-descriptions" { } ''
    mkdir -p $out
    ${copyAll (packaged ++ sdkOnly)}
    (cd ${common} && find . -name '*.lcnbd' -not -path './build/*' -not -path '*/bad_names/*' | sed 's|.*/||' | sort) \
      > all.txt
    ls $out | sort > listed.txt
    if ! diff all.txt listed.txt; then
      echo "the lists of descriptions differ from what logos-sdk-common commits" >&2
      exit 1
    fi
  '';
  # [DECISIONS G1072] logos-sdk-common's bad-name fixtures: coverage_module's description with one
  # name `describe` could not have written, roots recomputed, and the manifest naming each file's
  # field (bad_names.tsv). The reader refuses each for that field (`refuse_names --fixtures`).
  badNames = pkgs.runCommand "c2-bad-names" { } ''
    mkdir -p $out
    cp ${common}/logos_sdk_common/testing/generated/bad_names/* $out/
  '';
  packagedDescriptions = pkgs.runCommand "c2-packaged-descriptions" { } ''
    mkdir -p $out
    ${copyAll packaged}
  '';
  sdkOnlyDescriptions = pkgs.runCommand "c2-sdk-only-descriptions" { } ''
    mkdir -p $out
    ${copyAll sdkOnly}
  '';

  # The C headers of the two formats that the renderer reads, descriptions and bridge files, which its
  # readers include: `lcn-common describe` on logos-sdk-common's CDDL, which must write the committed
  # descriptions unchanged.
  readerHeaders = pkgs.runCommand "c2-reader-headers" { nativeBuildInputs = [ lcnCommon ]; } ''
    mkdir -p $out/include o
    for f in description bridge; do
      cp ${common}/logos_sdk_common/codegen/$f.cddl .
      lcn-common describe --out:o $f.cddl
      cmp o/lcn_NS_$f.lcnbd ${common}/logos_sdk_common/codegen/lcn_NS_$f.lcnbd
      cp o/lcn_NS_''${f}_types.h $out/include/
    done
  '';

  cxxflags = "-std=c++20 -O2 -Wall -Wextra -Wpedantic -Werror";
  # [IMPL] The SDK's namespace is hidden (G617), so a program whose own types hold SDK values builds
  # hidden as a module library does; gcc warns otherwise (-Wattributes).
  toolflags = "${cxxflags} -fvisibility=hidden";

  # The pinned `logos.runtime_control` schema root, recomputed from logos-sdk-common's description
  # (never hand-typed).
  rcSchemaRootHex = pkgs.runCommand "c2-rc-schema-root" { } ''
    ${schemaResponseRef}/bin/c5-schema-response ${descriptions}/logos_runtime_control.lcnbd | awk '{print $1}' > $out
    test "$(wc -c < $out)" -eq 65
  '';

  # The renderer, the refusal of every other format version, and the reader's name rules (G1072).
  cppGen = pkgs.stdenv.mkDerivation {
    name = "logos-cpp-gen";
    inherit src;
    dontConfigure = true;
    # [IMPL] The renderer's pins (read.hpp `sdk_pins`): the context of the pinned logos-sdk-common's
    # common schema description and `logos.runtime_control` schema_root, compiled in as bytes.
    buildPhase = ''
      mkdir pins
      {
        echo "// The pinned logos-sdk-common's logos_common.lcnbd, logos_runtime_control.lcnbd and logos.runtime_control"
        echo "// root, written by nix/c2.nix."
        echo "namespace lcg {"
        for d in "kSdkCommonDescription logos_common" "kSdkRuntimeControlDescription logos_runtime_control"; do
          echo "inline constexpr unsigned char ''${d% *}[] = {"
          od -An -v -tx1 ${descriptions}/''${d#* }.lcnbd | sed 's/[0-9a-f][0-9a-f]/0x&,/g'
          echo "};"
        done
        echo "inline constexpr unsigned char kSdkRuntimeControlRoot[32] = {"
        sed 's/../0x&,/g' ${rcSchemaRootHex}
        echo "};"
        echo "}  // namespace lcg"
      } > pins/sdk_common_description.inc
      c++ ${toolflags} -Iinclude -I${headers}/include -I${readerHeaders}/include -Ipins -o logos-cpp-gen \
        tools/logos-cpp-gen/main.cpp
      c++ ${toolflags} -Iinclude -I${headers}/include -I${readerHeaders}/include -Ipins -Itools -o refuse_version \
        tests/c2/refuse_version.cpp
      c++ ${toolflags} -Iinclude -I${headers}/include -I${readerHeaders}/include -Ipins -Itools -o refuse_names \
        tests/c2/refuse_names.cpp
      c++ ${toolflags} -Iinclude -I${headers}/include -I${readerHeaders}/include -Ipins -Itools -o refuse_bridge \
        tests/c2/refuse_bridge.cpp
    '';
    doCheck = true;
    checkPhase = ''
      ./refuse_names --complete
      for d in ${descriptions}/*.lcnbd; do ./refuse_version $d; ./refuse_names $d; done
      ./refuse_names --cases ${descriptions}/*.lcnbd
      ./refuse_names --fixtures ${badNames}/bad_names.tsv
      ./refuse_bridge ${common}/logos_sdk_common/testing/generated/app_bridge.bridge ${descriptions}
    '';
    installPhase = ''
      install -Dm755 logos-cpp-gen $out/bin/logos-cpp-gen
    '';
    meta.mainProgram = "logos-cpp-gen";
  };

  # Each description described again from the sources it carries (the arguments `logos-cpp-gen
  # sources` gives): byte for byte the same, as `lcn-common describe --check` holds as well; and the
  # C headers describe writes beside it, which the goldens include.
  described = pkgs.runCommand "c2-described" { nativeBuildInputs = [ lcnCommon cppGen ]; } ''
    mkdir -p $out/include
    for d in ${descriptions}/*.lcnbd; do
      f=$(basename $d)
      rm -rf s o
      mkdir s o
      logos-cpp-gen sources $d --out:s
      mapfile -t args < s/describe.args
      (cd s && lcn-common describe --out:../o "''${args[@]}")
      if ! cmp o/$f $d; then
        echo "$f: describe writes another description for the sources it carries" >&2
        exit 1
      fi
      lcn-common describe --check:$d
      for h in o/*.h; do
        n=$(basename $h)
        if [ -e $out/include/$n ]; then
          cmp $h $out/include/$n || { echo "$n: two descriptions write it differently" >&2; exit 1; }
        else
          cp $h $out/include/$n
        fi
      done
      echo "$f: ''${args[*]}" >> $out/described.txt
    done
    cmp $out/include/logos_types.h ${headers}/include/logos_types.h
  '';

  # The renders: the packaged descriptions' (the goldens), the SDK-only ones' (extra coverage), and
  # the test stubs of every binding's hooks.
  renderAll = name: dir: pkgs.runCommand name { nativeBuildInputs = [ cppGen ]; } ''
    mkdir -p $out
    for d in ${dir}/*.lcnbd; do logos-cpp-gen render $d --out:$out; done
  '';
  rendered = renderAll "c2-rendered" packagedDescriptions;
  renderedExtra = renderAll "c2-rendered-extra" sdkOnlyDescriptions;
  stubs = pkgs.runCommand "c2-stubs" { nativeBuildInputs = [ cppGen ]; } ''
    mkdir -p $out
    for m in ${rendered}/*_module.cpp ${renderedExtra}/*_module.cpp; do
      n=$(basename $m _module.cpp)
      logos-cpp-gen stubs ${descriptions}/$n.lcnbd --out:$out
    done
  '';

  # The goldens are the committed files, each exactly as the renderer writes it now.
  goldens = pkgs.runCommand "c2-goldens" { } ''
    fail=0
    for f in ${rendered}/*; do
      n=$(basename $f)
      case "$n" in
        ${lib.concatStringsSep "|" shippedHeaders}) c=${src}/include/logos/sdk/gen/$n ;;
        lcn_NS_bridge.hpp|lcn_NS_description.hpp) c=${src}/tools/logos-cpp-gen/gen/$n ;;
        *) c=${src}/tests/goldens/$n ;;
      esac
      if [ ! -e $c ]; then
        echo "$n is not committed" >&2; fail=1
      elif ! cmp -s $f $c; then
        echo "$n differs from the committed golden:" >&2
        diff -u $c $f | head -60 >&2
        fail=1
      fi
    done
    for c in ${src}/include/logos/sdk/gen/* ${src}/tools/logos-cpp-gen/gen/* ${src}/tests/goldens/*; do
      [ -e ${rendered}/$(basename $c) ] || { echo "$(basename $c) is committed but not rendered" >&2; fail=1; }
    done
    [ $fail = 0 ] || exit 1
    mkdir -p $out
    ls ${rendered} > $out/goldens.txt
  '';

  # The schema differential's corpus, from the committed goldens' tables.
  schemaCorpus = pkgs.runCommandCC "c2-schema-corpus" { } ''
    c++ ${cxxflags} -I${src}/include -I${headers}/include -I${described}/include \
      -I${readerHeaders}/include -I${src}/tests -I${src}/tests/goldens -I${src}/tools/logos-cpp-gen/gen \
      -I${renderedExtra} -o schema_check ${src}/tests/c2/schema_check.cpp
    mkdir -p $out
    ./schema_check gen ${descriptions} $out/corpus.tsv $out/descriptions.txt
  '';

  # The reference validator's verdicts on it: compiled inside logos-sdk-common's lcn-common
  # derivation, as C1's decoder verdicts are.
  schemaVerdict = lcnCommon.overrideAttrs (old: {
    pname = "c2-schema-verdict";
    postUnpack = (old.postUnpack or "") + ''
      cp ${../tests/nim/c2_schema_verdict.nim} $sourceRoot/c2_schema_verdict.nim
    '';
    buildPhase = ''
      runHook preBuild
      nim c -d:release --outdir:build/bin c2_schema_verdict.nim
      runHook postBuild
    '';
    installPhase = ''
      install -Dm755 build/bin/c2_schema_verdict $out/bin/c2-schema-verdict
    '';
    meta = (old.meta or { }) // {
      mainProgram = "c2-schema-verdict";
    };
  });
  schemaVerdicts = pkgs.runCommand "c2-schema-verdicts" { } ''
    mkdir -p $out
    ${schemaVerdict}/bin/c2-schema-verdict ${schemaCorpus}/descriptions.txt ${schemaCorpus}/corpus.tsv \
      $out/verdicts.txt > $out/summary.txt
    cat $out/summary.txt
  '';

  # [SPEC INTERFACE §5.1] The schema response of each description's primary contract, as
  # logos-sdk-common's `schemaResponse` makes it: the reference for `logos-cpp-gen schema` and the
  # constants `<stem>_client.hpp` carries (tools/logos-cpp-gen/schema.hpp). Compiled inside
  # `lcn-common`'s derivation, as the schema verdicts are.
  schemaResponseRef = lcnCommon.overrideAttrs (old: {
    pname = "c5-schema-response";
    postUnpack = (old.postUnpack or "") + ''
      cp ${../tests/nim/c5_schema_response.nim} $sourceRoot/c5_schema_response.nim
    '';
    buildPhase = ''
      runHook preBuild
      nim c -d:release --outdir:build/bin c5_schema_response.nim
      runHook postBuild
    '';
    installPhase = ''
      install -Dm755 build/bin/c5_schema_response $out/bin/c5-schema-response
    '';
    meta = (old.meta or { }) // {
      mainProgram = "c5-schema-response";
    };
  });
  # Every description: the renderer's bytes equal common's, and a program built on the rendered
  # client header prints the same root and bytes.
  #
  # [IMPL] Apps read the root out of the header with the pattern below when they build (the package
  # apps' `extract_client_root`), so the first match in every header must stay the contract's root.
  clientRootPattern = pkgs.writeText "client-root-pattern.py" ''
    import re, sys
    text = open(sys.argv[1], encoding="utf-8").read()
    m = re.search(r"contract_root\s*=\s*\{([^}]+)\}", text)
    if not m:
        sys.exit(f"missing contract_root in {sys.argv[1]}")
    print(bytes(int(x.strip(), 16) for x in m.group(1).split(",") if x.strip()).hex())
  '';
  schemaResponses = pkgs.runCommandCC "c5-schema-responses" { nativeBuildInputs = [ cppGen pkgs.python3 ]; } ''
    mkdir -p $out
    fail=0
    for d in ${descriptions}/*.lcnbd; do
      f=$(basename $d .lcnbd)
      want=$(${schemaResponseRef}/bin/c5-schema-response $d)
      got=$(logos-cpp-gen schema $d)
      if [ "$want" = - ]; then
        [ "$got" = - ] || { echo "$f: the renderer has a schema response, common has none" >&2; fail=1; }
        echo "$f: no contract" >> $out/responses.txt
        continue
      fi
      if [ "$got" != "''${want#* }" ]; then
        echo "$f: logos-cpp-gen schema differs from common's schemaResponse" >&2; fail=1; continue
      fi
      rm -rf c
      mkdir c
      logos-cpp-gen client $d --out:c
      h=$(cd c && ls *_client.hpp)
      cls=$(sed -n 's/^class \([A-Za-z0-9_]*\) {$/\1/p' c/$h)
      printf '#include "%s"\n#include <cstdio>\nint main() {\n    for (auto x : logos::client::%s::contract_root) std::printf("%%02x", x);\n    std::printf(" ");\n    for (auto x : logos::client::%s::schema_response) std::printf("%%02x", x);\n    std::printf("\\n");\n}\n' "$h" "$cls" "$cls" > c/main.cpp
      c++ ${toolflags} -pthread -I${src}/include -I${headers}/include -I${described}/include \
        -I${readerHeaders}/include -I${rendered} -I${renderedExtra} -Ic -o c/main c/main.cpp
      if [ "$(./c/main)" != "$want" ]; then
        echo "$f: $h carries another root or schema response than common's" >&2; fail=1; continue
      fi
      if [ "$(python3 -I ${clientRootPattern} c/$h)" != "''${want%% *}" ]; then
        echo "$f: the pattern that apps read $h with finds another root" >&2; fail=1; continue
      fi
      echo "$f: $(( ''${#got} / 2 )) bytes" >> $out/responses.txt
    done
    cat $out/responses.txt
    [ $fail = 0 ] || exit 1
  '';

  # [SPEC RUNTIME l.3146-3150] The declaration root of each method and event a route to a description's
  # primary contract exposes, as logos-sdk-common's `declarationRoot` makes it over the documents accepted
  # again from the sources the description carries: the reference for the `method_root_*` and
  # `event_root_*` constants `<stem>_client.hpp` carries (`tests/nim/c5_declaration_roots.nim`, compiled
  # inside `lcn-common`'s derivation as the schema verdicts are).
  declarationRootRef = lcnCommon.overrideAttrs (old: {
    pname = "c5-declaration-roots";
    postUnpack = (old.postUnpack or "") + ''
      cp ${../tests/nim/c5_declaration_roots.nim} $sourceRoot/c5_declaration_roots.nim
    '';
    buildPhase = ''
      runHook preBuild
      nim c -d:release --outdir:build/bin c5_declaration_roots.nim
      runHook postBuild
    '';
    installPhase = ''
      install -Dm755 build/bin/c5_declaration_roots $out/bin/c5-declaration-roots
    '';
    meta = (old.meta or { }) // {
      mainProgram = "c5-declaration-roots";
    };
  });
  # Every description: a program built on the rendered client header prints each root constant under the
  # method or event its comment names, and the lines equal the reference's (none missing, none extra).
  accessRoots = pkgs.runCommandCC "c5-access-roots" { nativeBuildInputs = [ cppGen ]; } ''
    mkdir -p $out
    fail=0
    for d in ${descriptions}/*.lcnbd; do
      f=$(basename $d .lcnbd)
      ${declarationRootRef}/bin/c5-declaration-roots $d > lines.txt
      LC_ALL=C sort lines.txt > want.txt
      if [ "$(cat want.txt)" = - ]; then
        echo "$f: no contract" >> $out/roots.txt
        continue
      fi
      rm -rf c
      mkdir c
      logos-cpp-gen client $d --out:c
      h=$(cd c && ls *_client.hpp)
      cls=$(sed -n 's/^class \([A-Za-z0-9_]*\) {$/\1/p' c/$h)
      {
        printf '#include "%s"\n#include <cstdio>\n' "$h"
        # [[maybe_unused]]: a contract may expose no method and no event (demo, quiet_module, recursive).
        printf '[[maybe_unused]] static void put(const char* kind, const char* name,\n'
        printf '                                 const std::array<std::uint8_t, 32>& root) {\n'
        printf '    std::printf("%%s %%s ", kind, name);\n    for (auto x : root) std::printf("%%02x", x);\n'
        printf '    std::printf("\\n");\n}\nint main() {\n'
        awk -v cls="$cls" '
          /^    \/\/ (method|event) `[^`]+`$/ { kind = $2; name = $3; gsub(/`/, "", name); next }
          kind != "" {
            if (!match($0, /(method|event)_root_[A-Za-z0-9_]+ = /)) { print "a root comment without its constant" > "/dev/stderr"; exit 1 }
            printf "    put(\"%s\", \"%s\", logos::client::%s::%s);\n", kind, name, cls, substr($0, RSTART, RLENGTH - 3)
            kind = ""
          }
        ' c/$h
        printf '    return logos::client::%s::access({}).empty() ? 0 : 1;\n}\n' "$cls"
      } > c/main.cpp
      c++ ${toolflags} -pthread -I${src}/include -I${headers}/include -I${described}/include \
        -I${readerHeaders}/include -I${rendered} -I${renderedExtra} -Ic -o c/main c/main.cpp
      ./c/main > lines.txt
      LC_ALL=C sort lines.txt > got.txt
      if ! diff want.txt got.txt >&2; then
        echo "$f: $h carries other method or event roots than common's declarationRoot" >&2; fail=1; continue
      fi
      echo "$f: $(wc -l < want.txt) roots" >> $out/roots.txt
    done
    cat $out/roots.txt
    [ $fail = 0 ] || exit 1
  '';

  # [SPEC RUNTIME l.873-880] [DECISIONS G1416] A client is for one contract, the primary one of the
  # description it is rendered from; an interface has a client from its own description.
  # - The clients of modules and of their interfaces, in one program (tests/c2/one_contract.cpp), and a
  #   lease with each over the mock Runtime (one_contract_lease.cpp).
  # - The client of an interface described alone carries the root and the schema response that common's
  #   `schemaResponse` gives for a route to that interface of a module, and none of the module's
  #   supporting schemas. The committed descriptions have no interface with one of its own; pair_module
  #   and pair_gauge do. `gauge`, an interface with events only, is described from the source that
  #   gauge_module carries.
  # - A module's client names the interfaces it leaves out, a line each.
  # - What has no contract has no client: the renderer refuses and says what to describe instead.
  oneContract = pkgs.runCommandCC "c5-one-contract" { nativeBuildInputs = [ lcnCommon cppGen ]; } ''
    mkdir -p $out one own s only
    cp ${../tests/c2}/pair_* s/
    (
      cd s
      logos-cpp-gen sources ${descriptions}/gauge_module.lcnbd --out:.
      lcn-common describe --out:../own interface-0.cddl
      lcn-common describe --out:../own --supporting:pair_units.cddl pair_gauge.cddl
      root=$(${schemaResponseRef}/bin/c5-schema-response ../own/pair_gauge.lcnbd | cut -d' ' -f1)
      sed "s/@PAIR_GAUGE_ROOT@/$root/" pair_module.cddl.in > pair_module.cddl
      lcn-common describe --out:../own --interface:pair_gauge.cddl --supporting:pair_units.cddl \
        --supporting:pair_steps.cddl pair_module.cddl
    )

    for n in sensor_module metrics_provider fetch_fake_module lcn_NS_storage_fetch quiet_module; do
      logos-cpp-gen client ${descriptions}/$n.lcnbd --out:one
    done
    for n in gauge pair_gauge pair_module; do
      logos-cpp-gen render own/$n.lcnbd --out:one --client
    done
    flags="${toolflags} -pthread -I${src}/include -I${headers}/include -I${described}/include"
    flags="$flags -I${rendered} -I${renderedExtra} -Iown -Ione"
    c++ $flags -o one/main ${../tests/c2/one_contract.cpp}
    ./one/main > one/said.txt
    grep -qx ok one/said.txt
    . ${src}/tests/unit-flags.sh
    c++ $flags $unitflags -I${src}/tests -o one/lease ${../tests/c2/one_contract_lease.cpp}
    ./one/lease | tee -a one/said.txt

    fail=0
    for d in ${descriptions}/*.lcnbd own/*.lcnbd; do
      ${schemaResponseRef}/bin/c5-schema-response $d
    done > alone.txt
    for d in ${descriptions}/*.lcnbd own/*.lcnbd; do
      f=$(basename $d .lcnbd)
      ${schemaResponseRef}/bin/c5-schema-response --interfaces $d | while read -r ns root response; do
        if ! grep -qx "$root $response" alone.txt; then
          echo "$f: $ns, described alone, gives another root or schema response, or is not described" >&2; exit 1
        fi
        echo "$f: $ns, described alone, gives the same root and schema response" >> $out/interfaces.txt
      done || fail=1
      ${schemaResponseRef}/bin/c5-schema-response --interfaces $d | cut -d' ' -f1 | sort > want.txt
      mkdir lines
      if logos-cpp-gen client $d --out:lines 2> err.txt; then
        sed -n 's|^// Not here: the interface `\([^`]*\)`.*|\1|p' lines/*_client.hpp | sort > got.txt
        diff want.txt got.txt >&2 || { echo "$f: its client names other interfaces than it leaves out" >&2; fail=1; }
        echo "$f: a client, naming $(wc -l < got.txt) interfaces it leaves out" >> $out/clients.txt
      elif [ "$(${schemaResponseRef}/bin/c5-schema-response $d)" != - ]; then
        echo "$f: a contract without a client: $(cat err.txt)" >&2; fail=1
      fi
      rm -r lines
    done
    cat $out/interfaces.txt $out/clients.txt
    grep -qx "sensor_module: a client, naming 1 interfaces it leaves out" $out/clients.txt
    grep -q "^pair_module: pair_gauge," $out/interfaces.txt
    # `schemaResponses` holds the committed descriptions to alone.txt's lines; these are held here.
    for d in own/*.lcnbd; do
      [ "$(logos-cpp-gen schema $d)" = "$(${schemaResponseRef}/bin/c5-schema-response $d | cut -d' ' -f2)" ] ||
        { echo "$d: logos-cpp-gen schema differs from common's schemaResponse" >&2; fail=1; }
    done

    refused() { # DESCRIPTION WORDS
      for command in "client" "render --client"; do
        set -- "$1" "$2" $command
        status=0
        logos-cpp-gen $3 ${descriptions}/$1.lcnbd --out:only ''${4:-} 2> only.err || status=$?
        if [ $status != 1 ] || ! grep -qF "$2" only.err || [ -n "$(ls only)" ] ||
          { [ "$command" != client ] && ! grep -qF "leave --client out here" only.err; }; then
          echo "$1: logos-cpp-gen $command does not refuse it with: $2" >&2; cat only.err >&2; fail=1
        fi
      done
      cat only.err | tee -a $out/refused.txt
    }
    refused metrics_only_module "rendered from the interface's own description: metrics_provider"
    refused gauge_module "rendered from the interface's own description: gauge"
    refused idle_module "the module has no contract of its own, so it has no client"
    refused lcn_NS_bridge "lcn.bridge is a supporting schema and no contract, so it has no client"
    refused logos_common "the common schema is no contract, so it has no client"
    [ $fail = 0 ] || exit 1
    cp one/said.txt $out/
  '';

  # [IMPL] A contract whose methods have the names of the client's own members: its client compiles, and
  # each call and each member can be used (tests/c2/client_names.cpp).
  clientNames = pkgs.runCommandCC "c5-client-names" { nativeBuildInputs = [ lcnCommon cppGen ]; } ''
    mkdir -p d r $out
    lcn-common describe --out:d ${../tests/c2/client_names.cddl}
    logos-cpp-gen render d/client_names_module.lcnbd --out:r --client
    c++ ${toolflags} -pthread -I${src}/include -I${headers}/include -Id -Ir -o client_names \
      ${../tests/c2/client_names.cpp}
    ./client_names | tee $out/report.txt
  '';

  # [SPEC COMMITMENT §3.1] [G153] A description whose types `coverage.level` and `coverage.sign` name
  # each other, with every root it feeds computed again (`tests/nim/c2_alias_cycle.nim`, compiled
  # inside `lcn-common`'s derivation as the schema verdicts are): the renderer refuses it, naming the
  # cycle, rather than following the references for ever.
  aliasCycleGen = lcnCommon.overrideAttrs (old: {
    pname = "c2-alias-cycle-gen";
    postUnpack = (old.postUnpack or "") + ''
      cp ${../tests/nim/c2_alias_cycle.nim} $sourceRoot/c2_alias_cycle.nim
    '';
    buildPhase = ''
      runHook preBuild
      nim c -d:release --outdir:build/bin c2_alias_cycle.nim
      runHook postBuild
    '';
    installPhase = ''
      install -Dm755 build/bin/c2_alias_cycle $out/bin/c2-alias-cycle
    '';
    meta = (old.meta or { }) // {
      mainProgram = "c2-alias-cycle";
    };
  });
  aliasCycle = pkgs.runCommand "c2-alias-cycle" { nativeBuildInputs = [ cppGen ]; } ''
    ${aliasCycleGen}/bin/c2-alias-cycle ${descriptions}/coverage_module.lcnbd alias_cycle.lcnbd
    mkdir out
    status=0
    timeout 60 logos-cpp-gen render alias_cycle.lcnbd --out:out 2> err.txt || status=$?
    cat err.txt
    want='description.documents[0].declarations[1]: the types coverage.level, coverage.sign form a cycle'
    if [ $status != 1 ] || ! grep -qF "$want" err.txt; then
      echo "the alias cycle: exit status $status, not 1 with the cycle named" >&2
      exit 1
    fi
    [ -z "$(ls out)" ] || { echo "the alias cycle: files written" >&2; exit 1; }
    mkdir -p $out
    cp alias_cycle.lcnbd err.txt $out/
  '';

  # [SPEC INTERFACE §2.6] Round-trip `accepts_admission_reference: true` through `lcn-common describe`,
  # `logos-cpp-gen render`, `logos-cpp-gen sources`, and re-describe.
  acceptsAdmission = pkgs.runCommand "c2-accepts-admission" { nativeBuildInputs = [ lcnCommon cppGen ]; } ''
    set -euo pipefail
    mkdir -p src d1 r1 s2 d2
    logos-cpp-gen sources ${descriptions}/meter_module.lcnbd --out:src
    mapfile -t args < src/describe.args
    (cd src && lcn-common describe --out:../d1 --accepts-admission-reference "''${args[@]}")
    lcn-common describe --check:d1/meter_module.lcnbd
    logos-cpp-gen render d1/meter_module.lcnbd --out:r1
    grep -q 'inline constexpr bool accepts_admission_reference = true;' r1/meter_module.hpp
    grep -q '::logos::sdk::gen::desc_meter_module::accepts_admission_reference' r1/meter_module_module.cpp
    logos-cpp-gen sources d1/meter_module.lcnbd --out:s2
    grep -qx -- '--accepts-admission-reference' s2/describe.args
    mapfile -t args2 < s2/describe.args
    (cd s2 && lcn-common describe --out:../d2 "''${args2[@]}")
    cmp d1/meter_module.lcnbd d2/meter_module.lcnbd
    mkdir -p $out
    echo "ok   accepts_admission_reference round-trips through describe, render, and sources" | tee $out/report.txt
  '';
in
{
  inherit
    acceptsAdmission
    aliasCycle
    aliasCycleGen
    badNames
    declarationRootRef
    accessRoots
    clientNames
    oneContract
    schemaResponseRef
    schemaResponses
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
    ;
  # What a leg needs (tests/run-leg.sh's C2_* variables).
  legEnv = ''
    export C2_HEADERS=${described}/include C2_READER_HEADERS=${readerHeaders}/include
    export C2_EXTRA=${renderedExtra} C2_STUBS=${stubs} C2_GOLDENS=${goldens}
    export C2_CORPUS=${schemaCorpus}/corpus.tsv C2_VERDICTS=${schemaVerdicts}/verdicts.txt
  '';
}
