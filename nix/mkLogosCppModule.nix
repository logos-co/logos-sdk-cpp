# Nix packaging helper `lib.mkLogosCppModule` (stepSDK-plan §4.4, §7.1 C6).
#
# Builds a CMake-based Logos C++ module shared library against `logos-sdk-cpp`, enforces §4.4
# packaging hygiene (static C++ runtime default Q9(a), P2 shared-runtime requires process placement,
# export lists, -fno-gnu-unique on GCC only), and verifies the built artifact with
# `logos-module-check` (and optional `passthru.conformCheck` via `lcn-conform`).
#
# With a `target` (mobile plan M2.4) it builds the module for a phone instead (nix/mobile-module.nix):
# an Android target gives a derivation, on x86_64 Linux; an iOS target gives an app that builds the
# module with the host's Xcode as a framework when it runs, on an arm64 Mac.
{
  pkgs,
  logosSdkCpp,
  lcnConform,
  # nix/mobile-module.nix, for this host.
  mobile,
  glibcFloor ? null,
}:
{
  pname,
  version ? "0.1.0",
  src,
  moduleName,
  libName ? moduleName,
  exportsFile,
  descFile ? null,
  asyncApiSymbol ? null,
  placement ? "direct",
  sharedRuntime ? false,
  stdenv ? (if pkgs.stdenv.hostPlatform.isDarwin then pkgs.llvmPackages_21.stdenv else pkgs.gcc15Stdenv),
  cmakeFlags ? [ ],
  extraNativeBuildInputs ? [ ],
  preConfigure ? "",
  runConform ? (descFile != null),
  # A phone's target (`mobile.targets`: the Rust SDK's triples), or null for this host.
  target ? null,
}:
assert pkgs.lib.assertMsg (placement == "direct" || placement == "process")
  "mkLogosCppModule: placement must be \"direct\" or \"process\", got ${placement}";
assert pkgs.lib.assertMsg (!sharedRuntime || placement == "process")
  "mkLogosCppModule: sharedRuntime = true requires placement = \"process\" (stepSDK-plan §4.4 P2)";
# [IMPL] (A429-SC-09) The library's name is written into the build's shell, within quotes and without, here and for a
# phone: so it is a file name's, and no value of the module's flake becomes shell. Every other value is quoted.
assert pkgs.lib.assertMsg (builtins.match "[A-Za-z0-9_][A-Za-z0-9_.+-]*" libName != null)
  "mkLogosCppModule: libName holds only [A-Za-z0-9_.+-] and does not begin with one of .+-";
let
  inherit (pkgs) lib;
  dylib = pkgs.stdenv.hostPlatform.extensions.sharedLibrary;
  isLinux = pkgs.stdenv.hostPlatform.isLinux;
  asyncFlag = lib.optionalString (asyncApiSymbol != null) "--async-api-symbol ${lib.escapeShellArg asyncApiSymbol}";
  sharedFlag = lib.optionalString sharedRuntime "--shared-runtime";
  floorFlag = lib.optionalString (glibcFloor != null) "--glibc-floor ${lib.escapeShellArg glibcFloor}";

  modulePkg = stdenv.mkDerivation {
    inherit pname version src preConfigure;
    nativeBuildInputs = [
      pkgs.cmake
      logosSdkCpp
      pkgs.python3
    ] ++ (if isLinux then [ pkgs.binutils ] else [ pkgs.darwin.cctools ]) ++ extraNativeBuildInputs;

    cmakeFlags = [
      "-DCMAKE_BUILD_TYPE=Release"
      "-DCMAKE_PREFIX_PATH=${logosSdkCpp}"
      "-DLOGOS_PLACEMENT=${placement}"
      "-DLOGOS_SHARED_RUNTIME=${if sharedRuntime then "ON" else "OFF"}"
    ] ++ cmakeFlags;

    doCheck = true;
    checkPhase = ''
      runHook preCheck
      libfile=""
      for cand in "lib${libName}${dylib}" "lib/lib${libName}${dylib}"; do
        if [ -e "$cand" ]; then
          libfile="$cand"
          break
        fi
      done
      test -n "$libfile" || { echo "FAIL: missing built library lib${libName}${dylib}" >&2; ls -la; exit 1; }
      ${logosSdkCpp}/bin/logos-module-check "$libfile" \
        --exports ${lib.escapeShellArg "${exportsFile}"} \
        --lang cpp \
        --placement ${placement} \
        ${asyncFlag} ${sharedFlag} ${floorFlag}
      runHook postCheck
    '';

    installPhase = ''
      runHook preInstall
      mkdir -p $out/lib
      if [ -e "lib${libName}${dylib}" ]; then
        cp "lib${libName}${dylib}" "$out/lib/"
      elif [ -e "lib/lib${libName}${dylib}" ]; then
        cp "lib/lib${libName}${dylib}" "$out/lib/"
      else
        echo "FAIL: cannot find lib${libName}${dylib} to install" >&2
        exit 1
      fi
      runHook postInstall
    '';

    passthru = {
      inherit moduleName libName placement sharedRuntime;
      conformCheck = lib.optionalAttrs runConform (
        pkgs.runCommand "${pname}-conform" { } ''
          ${lcnConform}/bin/lcn-conform check \
            "${modulePkg}/lib/lib${libName}${dylib}" \
            ${lib.escapeShellArg "--module:${moduleName}"} \
            ${lib.escapeShellArg "--desc:${descFile}"} \
            | tee report.txt
          mkdir -p $out
          cp report.txt $out/
        ''
      );
    };
  };
in
if target == null then
  modulePkg
else
  # What `logos-module-check` and `lcn-conform` read is a desktop library: a phone's gets `mobile-audit`,
  # and nothing runs it on the host. The host's `stdenv` is not used: the NDK's or Xcode's clang is.
  assert lib.assertMsg (placement == "direct" && !sharedRuntime)
    "mkLogosCppModule: a phone has one process, the app's, and no Module Host, so placement is direct (G106, G900)";
  mobile.module {
    inherit
      pname
      version
      src
      libName
      exportsFile
      target
      asyncApiSymbol
      cmakeFlags
      preConfigure
      extraNativeBuildInputs
      ;
  }
