# Phones (mobile plan M1.7, M2.4): the template module built for Android with logos-sdk-common's NDK,
# `android-ndk` (DECISIONS G915; I46: API 33, both ABIs), and for iOS with the host's Xcode (I47: iOS 15.0,
# a device and the simulator). Each library is built through the SDK's own CMake package
# (cmake/LogosSdkConfig.cmake), with exceptions on and off, and passes logos-sdk-common's audit of a
# library for a phone, `mobile-audit` (DECISIONS G910). Since M2.4 the Android libraries and the iOS
# frameworks are built by `mkLogosCppModule` with a `target` (nix/mobile-module.nix), as a module's own
# flake builds them; `build-ios-template` is M1.7's plain dylibs, which M2.2's spike links.
{
  pkgs,
  logosSdkCpp,
  # The template's sources and its generated bindings (c6.nix's `templateGenerated`).
  template,
  templateGenerated,
  # c6.nix's `mkLogosCppModule` and its phone builds.
  mkLogosCppModule,
  mobileModule,
  mobileAudit,
}:
let
  inherit (pkgs) lib;
  inherit (mobileModule) refuse;

  # The template for a phone's target, with exceptions on or off; on Android, `stl` is the NDK's C++
  # runtime asked for, which the SDK's branch links statically whatever it says (G911).
  templateModule =
    {
      target,
      exceptions ? true,
      stl ? null,
    }:
    mkLogosCppModule {
      pname = "greeter-module${lib.optionalString (!exceptions) "-noexc"}${
        lib.optionalString (stl == "c++_shared") "-ndk-shared-stl"
      }";
      src = template;
      moduleName = "greeter_module";
      exportsFile = "${templateGenerated}/greeter_module.${
        if lib.elem target mobileModule.androidTargets then "map" else "exp"
      }";
      inherit target;
      cmakeFlags = [
        "-DLOGOS_GENERATED_DIR=${templateGenerated}"
        "-DLOGOS_NO_EXCEPTIONS=${if exceptions then "OFF" else "ON"}"
      ] ++ lib.optional (stl != null) "-DANDROID_STL=${stl}";
    };

  abis = {
    x86_64 = "x86_64-linux-android";
    arm64 = "aarch64-linux-android";
  };
  androidTemplate =
    {
      abi,
      exceptions ? true,
      stl ? null,
    }:
    lib.nameValuePair "template-android-${abi}${lib.optionalString (!exceptions) "-noexc"}${
      lib.optionalString (stl == "c++_shared") "-ndk-shared-stl"
    }" (templateModule { inherit exceptions stl; target = abis.${abi}; });

  # The Android outputs, decided by the host alone: a logos-sdk-common without `android-ndk` fails these
  # and no other output (a flake that uses this one's desktop outputs on x86_64 Linux keeps working).
  androidPackages = lib.optionalAttrs (pkgs.stdenv.hostPlatform.system == "x86_64-linux") (
    lib.listToAttrs (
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
  );

  # iOS: the frameworks `mkLogosCppModule` builds, for a device and the simulator, exceptions on and off.
  iosTemplates = lib.optionals (pkgs.stdenv.hostPlatform.system == "aarch64-darwin") (
    lib.concatMap (target: [
      {
        dir = "${target}-exc";
        app = templateModule { inherit target; };
      }
      {
        dir = "${target}-noexc";
        app = templateModule {
          inherit target;
          exceptions = false;
        };
      }
    ]) mobileModule.iosTargets
  );
  buildIosTemplateFramework = pkgs.writeShellApplication {
    name = "build-ios-template-framework";
    meta.description = "Build the template module for iOS devices and the simulator with Xcode as frameworks, through mkLogosCppModule, and audit each";
    text = ''
      # Usage: build-ios-template-framework [DIR]   writes DIR/<target>-<exc|noexc>/greeter_module.framework
      # with its build.log and audit.txt (default build/ios-template-framework).
      mkdir -p "''${1:-build/ios-template-framework}"
      out=$(cd "''${1:-build/ios-template-framework}" && pwd)
      status=0
      ${lib.concatMapStrings (t: ''
        ${lib.getExe t.app} "$out/${t.dir}" || status=1
      '') iosTemplates}
      exit "$status"
    '';
  };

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
    build-ios-template-framework = {
      type = "app";
      program = lib.getExe buildIosTemplateFramework;
      inherit (buildIosTemplateFramework) meta;
    };
  };
}
