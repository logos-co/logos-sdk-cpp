{
  description = "logos-sdk-cpp: the C++ SDK for Logos Core modules";

  inputs = {
    # Core's C headers, written by core's own lcn-gen, and core's codec vectors and Nim kit decoder for
    # the differential run. At ce16e2e; re-pinned to logos-sdk-nim after the lift (stepSDK-plan.md §12).
    logos-core-nim.url = "git+file:///Users/dlipicar/repos/logos-new-workspace/logos-core-nim?rev=ce16e2ea3fd00ee6349c8d2b48aaceaf64d52ff2";
    # [L-1] nixpkgs follows core's.
    nixpkgs.follows = "logos-core-nim/nixpkgs";
  };

  outputs =
    {
      self,
      nixpkgs,
      logos-core-nim,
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
          core = logos-core-nim;
          lcnGen = logos-core-nim.packages.${system}.lcn-gen;
          src = lib.fileset.toSource {
            root = ./.;
            fileset = lib.fileset.unions [
              ./include
              ./tests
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
