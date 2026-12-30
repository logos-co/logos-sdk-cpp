{
  description = "logos-sdk-cpp: the C++ SDK for Logos Core modules";

  inputs = {
    # Language-neutral SDK common package (logos-co/logos-sdk-common): C headers written by
    # lcn-common, oracle codec vectors, reference decoder & validator for differential runs,
    # `lcn-common describe`, and committed `.lcnbd` descriptions.
    logos-sdk-common.url = "github:logos-co/logos-sdk-common";
    # [L-1] nixpkgs follows logos-sdk-common's.
    nixpkgs.follows = "logos-sdk-common/nixpkgs";
  };

  outputs =
    {
      self,
      nixpkgs,
      logos-sdk-common,
    }:
    let
      inherit (nixpkgs) lib;
      systems = [
        "x86_64-linux"
        "aarch64-linux"
        "aarch64-darwin"
      ];
      forAllSystems = f: lib.genAttrs systems f;
      perSystem =
        system:
        import ./nix/checks.nix {
          pkgs = nixpkgs.legacyPackages.${system};
          common = logos-sdk-common;
          lcnCommon = logos-sdk-common.packages.${system}.lcn-common;
          lcnConform = logos-sdk-common.packages.${system}.lcn-conform;
          # The NDK alone (common's G915 package), and the audit of a library for a phone. On x86_64
          # Linux a common without it is an error where an Android library is evaluated (the Android
          # checks among them), not Android checks that quietly vanish; other outputs do not read it.
          androidNdk =
            logos-sdk-common.packages.${system}.android-ndk
              or (if system == "x86_64-linux" then throw "logos-sdk-common has no android-ndk" else null);
          mobileAudit = logos-sdk-common.packages.${system}.mobile-audit;
          src = lib.fileset.toSource {
            root = ./.;
            fileset = lib.fileset.unions [
              ./cmake
              ./include
              ./template
              ./tests
              ./tools
            ];
          };
        };
      bySystem = forAllSystems perSystem;
    in
    {
      lib =
        forAllSystems (system: bySystem.${system}.lib)
        // {
          mkLogosCppModule =
            {
              system,
              ...
            }@args:
            bySystem.${system}.lib.mkLogosCppModule (builtins.removeAttrs args [ "system" ]);
          mkLogosCppHostBridge =
            { system, ... }@args:
            bySystem.${system}.lib.mkLogosCppHostBridge (builtins.removeAttrs args [ "system" ]);
        };
      packages = forAllSystems (system: bySystem.${system}.packages);
      checks = forAllSystems (system: bySystem.${system}.checks);
      apps = forAllSystems (system: bySystem.${system}.apps);
      devShells = forAllSystems (system: {
        default = bySystem.${system}.devShell;
      });
    };
}
