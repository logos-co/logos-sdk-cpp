{
  description = "logos-sdk-cpp: the C++ SDK for Logos Core modules";

  inputs = {
    # Core's C headers, written by core's own lcn-gen, core's codec vectors and Nim kit for the
    # differential runs, its `lcn-gen describe` and its committed descriptions, the format's own
    # among them (C2). At SDK-1's 636f1e4 (C1 was at ce16e2e, its ancestor); planning moves the pin.
    # Re-pinned to logos-sdk-nim after the lift (stepSDK-plan.md §12).
    logos-core-nim.url = "git+file:///Users/dlipicar/repos/logos-new-workspace/logos-core-nim?ref=sdk-1&rev=636f1e41c604bb8eccbea10397f81d8fa937f5c8";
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
