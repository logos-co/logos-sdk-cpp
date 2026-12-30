# `lib.mkLogosCppHostBridge`: a host app's bridge, from binding descriptions to C++ sources (DECISIONS G1420, G1421;
# docs/MODULE-KIT.md "A host app's bridge"), and its checks.
#
# The sources are compiled into the app's own program, or on a phone into the app's one library, so nothing is compiled
# here. The app's rules come from the same `.bridge` file: `lcn-app-config bridge` of logos-core-nim reads it.
{
  pkgs,
  lcnCommon,
  cppGen,
}:
let
  inherit (pkgs) lib;
  isDarwin = pkgs.stdenv.hostPlatform.isDarwin;
  reaches = [
    "local"
    "facade"
    "open-admission"
  ];

  mkLogosCppHostBridge =
    {
      # The bridge's module, such as `app_bridge`. Its class is `logos::host::AppBridge`.
      moduleName,
      # The contracts that the app uses, by the name that the app gives each:
      # `counter = { description = ./counter_module.lcnbd; };`. Also `reach` (`local`, `facade`), and `methods` and
      # `events`, lists of names. Without a list the binding takes all of the contract; an empty one takes none.
      bindings,
      # The Runtime Control methods that the app itself calls.
      runtimeControl ? [ ],
      # Whether the app links with a list of exported symbols in Apple's form, or in GNU's.
      forApple ? isDarwin,
    }:
    let
      # Each value goes into the build's shell quoted. A comma would end a value of `--bind`, so none holds one.
      plain = what: s: lib.throwIfNot (builtins.match "[A-Za-z0-9_.-]+" s != null)
        "mkLogosCppHostBridge: ${what} ${builtins.toJSON s} is not a name" s;
      list = what: key: xs: ",${key}=" + lib.concatMapStringsSep "," (plain what) xs;
      bind = alias: b:
        let
          unknown = lib.subtractLists [ "description" "reach" "methods" "events" ] (builtins.attrNames b);
          reach = b.reach or "local";
        in
        lib.throwIf (unknown != [ ]) "mkLogosCppHostBridge: the binding ${alias} has no ${lib.concatStringsSep ", " unknown}" (
          lib.throwIfNot (builtins.elem reach reaches)
            "mkLogosCppHostBridge: the reach of ${alias} is one of ${lib.concatStringsSep ", " reaches}, not ${builtins.toJSON reach}"
            {
              alias = plain "the alias" alias;
              file = "in/${alias}.lcnbd";
              description = "${b.description}";
              arg =
                "--bind:${alias}=in/${alias}.lcnbd,reach=${reach}"
                + lib.optionalString (b ? methods) (list "a method of ${alias}" "methods" b.methods)
                + lib.optionalString (b ? events) (list "an event of ${alias}" "events" b.events);
            }
        );
      bound = lib.mapAttrsToList bind bindings;
      module = plain "the module's name" moduleName;
      controls = lib.optionalString (runtimeControl != [ ])
        "--runtime-control:${lib.concatMapStringsSep "," (plain "the Runtime Control method") runtimeControl}";
    in
    # Headers in `include`, sources to compile in `src`, and `<module>.bridge` for the rules.
    pkgs.runCommand "${module}-host-bridge"
      {
        nativeBuildInputs = [
          lcnCommon
          cppGen
        ];
        passthru = { inherit moduleName; };
      }
      ''
        mkdir -p $out/include $out/src in own gen
        ${lib.concatMapStrings (b: "cp ${lib.escapeShellArg b.description} ${lib.escapeShellArg b.file}\n") bound}
        lcn-common bridge --module:${module} --out:$out \
          ${lib.concatMapStringsSep " \\\n  " (b: lib.escapeShellArg b.arg) bound} ${lib.escapeShellArg controls}

        # Two contracts may share a document. Each file of it is then the same.
        put() {
          for f in "$@"; do
            to=$out/include/$(basename "$f")
            if [ -e "$to" ]; then
              cmp "$f" "$to" || { echo "$(basename "$f"): two descriptions write it differently" >&2; exit 1; }
            else
              cp "$f" "$to"
            fi
          done
        }
        # Each contract's client, its types, and the C header of those, described again from the sources it carries.
        for d in in/*.lcnbd; do
          rm -rf s o r
          mkdir s o r
          logos-cpp-gen sources $d --out:s
          mapfile -t args < s/describe.args
          (cd s && lcn-common describe --out:../o "''${args[@]}")
          logos-cpp-gen render $d --out:r
          logos-cpp-gen client $d --out:r
          put o/*.h r/*.hpp
        done

        # The bridge's own module: a lifecycle and nothing else.
        lcn-common describe --module:${module} --out:own
        logos-cpp-gen render own/${module}.lcnbd --out:own
        lcn-common static-table --module:${module} --out:own own/${module}.${if forApple then "exp" else "map"}
        lcn-common logos-types --out:own
        lcn-common logos-runtime --out:own
        put own/*.h own/*.hpp
        cp own/${module}_module.cpp own/${module}_static.c own/${module}.lcnbd $out/src/
        mv $out/src/${module}.lcnbd $out/

        logos-cpp-gen bridge $out/${module}.bridge --out:gen \
          ${lib.concatMapStringsSep " " (b: lib.escapeShellArg "--bind:${b.alias}=${b.file}") bound}
        mv gen/${module}_host.hpp $out/include/
        mv gen/${module}_host.cpp $out/src/
      '';
in
{
  inherit mkLogosCppHostBridge;
}
