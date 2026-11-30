# Nix packaging helper `lib.mkLogosCppModule` (stepSDK-plan §4.4, §7.1 C6).
#
# Builds a CMake-based Logos C++ module shared library against `logos-sdk-cpp`, enforces §4.4
# packaging hygiene (static C++ runtime default Q9(a), P2 shared-runtime requires process placement,
# export lists, -fno-gnu-unique on GCC only), and verifies the built artifact with
# `logos-module-check` (and optional `passthru.conformCheck` via `lcn-conform`).
{
  pkgs,
  logosSdkCpp,
  lcnConform,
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
}:
assert pkgs.lib.assertMsg (placement == "direct" || placement == "process")
  "mkLogosCppModule: placement must be \"direct\" or \"process\", got ${placement}";
assert pkgs.lib.assertMsg (!sharedRuntime || placement == "process")
  "mkLogosCppModule: sharedRuntime = true requires placement = \"process\" (stepSDK-plan §4.4 P2)";
let
  inherit (pkgs) lib;
  dylib = pkgs.stdenv.hostPlatform.extensions.sharedLibrary;
  isLinux = pkgs.stdenv.hostPlatform.isLinux;
  asyncFlag = lib.optionalString (asyncApiSymbol != null) "--async-api-symbol ${asyncApiSymbol}";
  sharedFlag = lib.optionalString sharedRuntime "--shared-runtime";
  floorFlag = lib.optionalString (glibcFloor != null) "--glibc-floor ${glibcFloor}";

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
        --exports ${exportsFile} \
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
            --module:${moduleName} \
            --desc:${descFile} \
            | tee report.txt
          mkdir -p $out
          cp report.txt $out/
        ''
      );
    };
  };
in
modulePkg
