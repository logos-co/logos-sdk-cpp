# Phones (mobile plan M1.7): the template module built for Android with logos-sdk-common's NDK,
# `android-ndk` (DECISIONS G915; I46: API 33, both ABIs), and for iOS by `build-ios-template` with the
# host's Xcode (I47: iOS 15.0, a device and the simulator). Each library is built through the SDK's own CMake
# package (cmake/LogosSdkConfig.cmake), with exceptions on and off, and passes logos-sdk-common's audit of
# a library for a phone, `mobile-audit` (DECISIONS G910).
{
  pkgs,
  logosSdkCpp,
  # The template's sources and its generated bindings (c6.nix's `templateGenerated`).
  template,
  templateGenerated,
  # logos-sdk-common's `android-ndk` (x86_64 Linux); read only where an Android library is evaluated.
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
  ndk = "${androidNdk}/libexec/android-sdk/ndk-bundle";
  ndkLlvm = "${ndk}/toolchains/llvm/prebuilt/linux-x86_64";
  abis = {
    x86_64 = {
      androidAbi = "x86_64";
      triple = "x86_64-linux-android";
    };
    arm64 = {
      androidAbi = "arm64-v8a";
      triple = "aarch64-linux-android";
    };
  };

  androidTemplate =
    {
      abi,
      exceptions ? true,
      # The NDK's C++ runtime choice; the SDK's branch links the static one whatever it says.
      stl ? null,
    }:
    let
      a = abis.${abi};
      # The NDK's shared C++ runtime asked for: `-ndk-shared-stl`.
      name = "template-android-${abi}${lib.optionalString (!exceptions) "-noexc"}${
        lib.optionalString (stl == "c++_shared") "-ndk-shared-stl"
      }";
    in
    pkgs.stdenvNoCC.mkDerivation {
      inherit name;
      src = template;
      nativeBuildInputs = [ pkgs.cmake ];
      # The NDK's toolchain file decides the compilers and flags; nixpkgs' hook would add the host's.
      dontUseCmakeConfigure = true;
      buildPhase = ''
        runHook preBuild
        cmake -S . -B build \
          -DCMAKE_TOOLCHAIN_FILE=${ndk}/build/cmake/android.toolchain.cmake \
          -DANDROID_ABI=${a.androidAbi} -DANDROID_PLATFORM=android-${minApi} \
          ${lib.optionalString (stl != null) "-DANDROID_STL=${stl}"} \
          -DCMAKE_BUILD_TYPE=Release \
          -DLogosSdk_DIR=${logosSdkCpp}/lib/cmake/LogosSdk \
          -DLOGOS_GENERATED_DIR=${templateGenerated} \
          -DLOGOS_NO_EXCEPTIONS=${if exceptions then "OFF" else "ON"}
        cmake --build build --verbose 2>&1 | tee build.log
        runHook postBuild
      '';
      installPhase = ''
        runHook preInstall
        ${lib.getExe mobileAudit} --platform android-${abi} \
          --platform-libs ${ndkLlvm}/sysroot/usr/lib/${a.triple}/${minApi} \
          ${lib.escapeShellArgs refuse} \
          --exports ${templateGenerated}/greeter_module.map \
          build/libgreeter_module.so | tee audit.txt
        install -Dm644 -t $out/lib build/libgreeter_module.so
        cp build.log audit.txt $out/
        runHook postInstall
      '';
      # The host's strip and patchelf have no business with Android libraries.
      dontFixup = true;
    };

  # The Android outputs, decided by the host alone: a logos-sdk-common without `android-ndk` fails these
  # and no other output (a flake that uses this one's desktop outputs on x86_64 Linux keeps working).
  androidPackages = lib.optionalAttrs (pkgs.stdenv.hostPlatform.system == "x86_64-linux") (
    lib.listToAttrs (
      map (p: lib.nameValuePair p.name p) (
        lib.concatMap (abi: [
          (androidTemplate { inherit abi; })
          (androidTemplate {
            inherit abi;
            exceptions = false;
          })
        ]) (lib.attrNames abis)
        ++ [
          (androidTemplate {
            abi = "x86_64";
            stl = "c++_shared";
          })
        ]
      )
    )
  );

  buildIosTemplate = pkgs.writeShellApplication {
    name = "build-ios-template";
    meta.description = "Build the template module for iOS devices and the simulator with Xcode, and audit each library";
    runtimeInputs = [
      pkgs.cmake
      pkgs.gnumake
      pkgs.coreutils
      mobileAudit
    ];
    text = ''
      template=${template}
      generated=${templateGenerated}
      sdkcpp=${logosSdkCpp}
      refuse=(${lib.escapeShellArgs refuse})
      ${builtins.readFile ./build-ios-template.sh}
    '';
  };
in
{
  packages = androidPackages;
  checks = androidPackages;
  apps = lib.optionalAttrs (pkgs.stdenv.hostPlatform.system == "aarch64-darwin") {
    build-ios-template = {
      type = "app";
      program = lib.getExe buildIosTemplate;
      inherit (buildIosTemplate) meta;
    };
  };
}
