# Phones (mobile plan M2.4): what `mkLogosCppModule` builds when it is given a `target`. An Android
# target gives a derivation, on x86_64 Linux, built with logos-sdk-common's NDK, `android-ndk`
# (DECISIONS G915; I46: API 33). An iOS target gives an app that builds the module with the host's
# Xcode when it runs (I47: iOS 15.0; D31, Xcode is not pinned), as a framework (G106 (a)). Each library
# is built through the SDK's own CMake package (cmake/LogosSdkConfig.cmake) and passes logos-sdk-common's
# audit of a library for a phone, `mobile-audit` (DECISIONS G910), in place of `logos-module-check`,
# which audits a desktop library. The target names are the Rust SDK's (its nix/mobile.nix), so a host
# app names a module's target the same way in both SDKs.
{
  pkgs,
  # The SDK's package (c6.nix): its CMake package is what the module's CMake project finds.
  logosSdkCpp,
  # logos-sdk-common's `android-ndk`, the NDK alone; null where it has none (every host but x86_64
  # Linux). Read only where an Android library is evaluated.
  androidNdk,
  mobileAudit,
}:
let
  inherit (pkgs) lib;

  # [DECISIONS G900] What a library on a phone must not call, G900's list for core's library, whole: a
  # phone runs no other program and loads no library at run time. The SDK's terminate guard does not pin
  # its library there (include/logos/sdk/guard.hpp, `LOGOS_SDK_PINS_LIBRARY`), so it calls no `dlopen`.
  refuse = map (s: "--refuse=${s}") [
    "dlopen"
    "android_dlopen_ext"
    "dlsym"
    "dlvsym"
    "posix_spawn*"
    "fork"
    "vfork"
    "exec*"
    "fexecve"
    "system"
    "popen"
  ];

  # Android: API 33 (I46), as logos-sdk-common's suites and core's library.
  minApi = "33";
  # androidenv's layout: the NDK package keeps the SDK's directory tree.
  ndk = "${androidNdk}/libexec/android-sdk/ndk-bundle";
  ndkLlvm = "${ndk}/toolchains/llvm/prebuilt/linux-x86_64";
  android = {
    x86_64-linux-android = {
      abi = "x86_64";
      androidAbi = "x86_64";
    };
    aarch64-linux-android = {
      abi = "arm64";
      androidAbi = "arm64-v8a";
    };
  };

  # iOS 15.0 (I47): arm64 devices and the arm64 simulator, as core's framework (G910) is built. Not
  # `x86_64-apple-ios`: no Runtime is built for the x86_64 simulator, so nothing could link the module.
  minIos = "15.0";
  ios = {
    aarch64-apple-ios = {
      sdk = "iphoneos";
      platform = "ios";
      clangTarget = "arm64-apple-ios${minIos}";
      bundlePlatform = "iPhoneOS";
    };
    aarch64-apple-ios-sim = {
      sdk = "iphonesimulator";
      platform = "ios-simulator";
      clangTarget = "arm64-apple-ios${minIos}-simulator";
      bundlePlatform = "iPhoneSimulator";
    };
  };

  # The targets this host builds a module for, decided by the host alone: the NDK is read only where an
  # Android library is evaluated, so a logos-sdk-common without `android-ndk` fails those and no other
  # output (a flake that uses this one's desktop outputs on x86_64 Linux keeps working).
  targets =
    lib.optionals (pkgs.stdenv.hostPlatform.system == "x86_64-linux") (lib.attrNames android)
    ++ lib.optionals (pkgs.stdenv.hostPlatform.system == "aarch64-darwin") (lib.attrNames ios);

  # An async module's `_MODULE_async_api` symbol, which the audit then requires the library to export.
  allowExport = symbol: lib.optional (symbol != null) "--allow-export=${symbol}";

  # [IMPL] A module's own native dependencies (a C library it links statically) are built in its
  # `preConfigure`, for the same target, with what these name. They are not CMake's variables, and not
  # CC or CFLAGS, which CMake and a configure script would read on their own. The script adds its CMake
  # arguments to the bash array `cmakeFlagsArray`, nixpkgs' name for it. iOS's are known only when the
  # app runs (Xcode's tools and SDK), so both platforms take them from the environment.
  depsDoc = ''
    # For preConfigure: LOGOS_TARGET (the target), LOGOS_AUTOCONF_HOST (a configure script's --host),
    # LOGOS_CC, LOGOS_CXX, LOGOS_AR, LOGOS_RANLIB, LOGOS_TARGET_CFLAGS (the target, its lowest OS
    # version and SDK, and -fPIC), and LOGOS_DEPS_PREFIX (an empty directory for what it builds).
  '';

  androidModule =
    {
      pname,
      version,
      src,
      libName,
      exportsFile,
      target,
      asyncApiSymbol,
      cmakeFlags,
      preConfigure,
      extraNativeBuildInputs,
    }:
    let
      a = android.${target};
      libFile = "lib${libName}.so";
    in
    assert lib.assertMsg (lib.hasSuffix ".map" (toString exportsFile))
      "mkLogosCppModule: an Android library is linked with the module's version script, a .map file; got ${toString exportsFile}";
    pkgs.stdenvNoCC.mkDerivation {
      pname = "${pname}-${target}";
      inherit version src;
      nativeBuildInputs = [ pkgs.cmake ] ++ extraNativeBuildInputs;
      # The NDK's toolchain file decides the compilers and flags; nixpkgs' hook would add the host's.
      dontUseCmakeConfigure = true;
      dontConfigure = true;
      buildPhase = ''
        runHook preBuild
        set -o pipefail
        ${depsDoc}
        export LOGOS_TARGET=${target} LOGOS_AUTOCONF_HOST=${target}
        export LOGOS_CC=${ndkLlvm}/bin/clang LOGOS_CXX=${ndkLlvm}/bin/clang++
        export LOGOS_AR=${ndkLlvm}/bin/llvm-ar LOGOS_RANLIB=${ndkLlvm}/bin/llvm-ranlib
        export LOGOS_TARGET_CFLAGS="--target=${target}${minApi} -fPIC"
        export LOGOS_DEPS_PREFIX=$PWD/logos-deps
        mkdir -p "$LOGOS_DEPS_PREFIX"
        cmakeFlagsArray=()
        ${preConfigure}
        cmake -S . -B build \
          -DCMAKE_TOOLCHAIN_FILE=${ndk}/build/cmake/android.toolchain.cmake \
          -DANDROID_ABI=${a.androidAbi} -DANDROID_PLATFORM=android-${minApi} \
          -DCMAKE_BUILD_TYPE=Release \
          -DLogosSdk_DIR=${logosSdkCpp}/lib/cmake/LogosSdk \
          -DLOGOS_PLACEMENT=direct -DLOGOS_SHARED_RUNTIME=OFF \
          ${lib.escapeShellArgs cmakeFlags} "''${cmakeFlagsArray[@]}"
        cmake --build build --verbose 2>&1 | tee build.log
        runHook postBuild
      '';
      doCheck = true;
      checkPhase = ''
        runHook preCheck
        set -o pipefail
        libfile=$(find build -name ${libFile} -type f | head -1)
        test -n "$libfile" || { echo "FAIL: missing built library ${libFile}" >&2; exit 1; }
        ${lib.getExe mobileAudit} --platform android-${a.abi} \
          --platform-libs ${ndkLlvm}/sysroot/usr/lib/${target}/${minApi} \
          ${lib.escapeShellArgs (refuse ++ allowExport asyncApiSymbol)} \
          --exports ${lib.escapeShellArg "${exportsFile}"} "$libfile" | tee audit.txt
        runHook postCheck
      '';
      installPhase = ''
        runHook preInstall
        install -Dm755 -t $out/lib "$libfile"
        cp build.log audit.txt $out/
        runHook postInstall
      '';
      # The host's strip and patchelf have no business with Android libraries.
      dontFixup = true;
      passthru = {
        inherit target libName;
        conformCheck = { };
      };
    };

  # The app's body is nix/build-ios-module.sh; the app writes DIR/<libName>.framework.
  iosModule =
    {
      pname,
      version,
      src,
      libName,
      exportsFile,
      target,
      asyncApiSymbol,
      cmakeFlags,
      preConfigure,
      extraNativeBuildInputs,
    }:
    let
      t = ios.${target};
    in
    assert lib.assertMsg (lib.hasSuffix ".exp" (toString exportsFile) || lib.hasSuffix ".exports" (toString exportsFile))
      "mkLogosCppModule: an iOS library is linked with the module's ld64 list, a .exp or .exports file; got ${toString exportsFile}";
    pkgs.writeShellApplication {
      name = "build-ios-${pname}-${target}";
      meta.description = "Build ${libName} for ${target} with Xcode as a framework, and audit it";
      # What a configure script of a dependency needs, besides Xcode's compilers.
      runtimeInputs = [
        pkgs.cmake
        pkgs.gnumake
        pkgs.coreutils
        pkgs.findutils
        pkgs.diffutils
        pkgs.gnused
        pkgs.gnugrep
        pkgs.gawk
        pkgs.gnutar
        pkgs.gzip
        mobileAudit
      ] ++ extraNativeBuildInputs;
      # [IMPL] Every value is quoted (A429-SC-09): `src` may be a string, not only a path.
      text = ''
        src=${lib.escapeShellArg "${src}"}
        target=${lib.escapeShellArg target}
        sdk=${lib.escapeShellArg t.sdk}
        platform=${lib.escapeShellArg t.platform}
        clangTarget=${lib.escapeShellArg t.clangTarget}
        bundlePlatform=${lib.escapeShellArg t.bundlePlatform}
        minIos=${lib.escapeShellArg minIos}
        libName=${lib.escapeShellArg libName}
        version=${lib.escapeShellArg version}
        exportsFile=${lib.escapeShellArg "${exportsFile}"}
        sdkcpp=${lib.escapeShellArg "${logosSdkCpp}"}
        auditArgs=(${lib.escapeShellArgs (refuse ++ allowExport asyncApiSymbol)})
        cmakeArgs=(${lib.escapeShellArgs cmakeFlags})
        ${depsDoc}
        logosPreConfigure() {
          :
          ${preConfigure}
        }
        ${builtins.readFile ./build-ios-module.sh}
      '';
      passthru = {
        inherit target libName;
        conformCheck = { };
      };
    };
in
{
  inherit
    targets
    refuse
    minApi
    minIos
    ;
  androidTargets = lib.attrNames android;
  iosTargets = lib.attrNames ios;
  module =
    args:
    if android ? ${args.target} then
      if androidNdk == null then
        throw "mkLogosCppModule: target ${args.target} needs logos-sdk-common's android-ndk, which x86_64 Linux alone has"
      else
        androidModule args
    else if ios ? ${args.target} then
      if pkgs.stdenv.hostPlatform.system != "aarch64-darwin" then
        throw "mkLogosCppModule: target ${args.target} is built by an app on an arm64 Mac with Xcode"
      else
        iosModule args
    else
      throw "mkLogosCppModule: no target ${args.target}; the targets are ${
        lib.concatStringsSep ", " (lib.attrNames android ++ lib.attrNames ios)
      }";
}
