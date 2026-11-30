{
  description = "logos-sdk-cpp: the C++ SDK for Logos Core modules";

  inputs = {
    # Language-neutral SDK common package (dlipicar/logos-sdk-common): C headers written by
    # lcn-common, oracle codec vectors, reference decoder & validator for differential runs,
    # `lcn-common describe`, and committed `.lcnbd` descriptions.
    logos-sdk-common.url = "github:dlipicar/logos-sdk-common";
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
          src = lib.fileset.toSource {
            root = ./.;
            fileset = lib.fileset.unions [
              ./include
              ./tests
              ./tools
            ];
          };
        };
    in
    {
      packages = forAllSystems (system: (perSystem system).packages);
      checks = forAllSystems (system: (perSystem system).checks);
      devShells = forAllSystems (system: {
        default = (perSystem system).devShell;
      });
    };
}
