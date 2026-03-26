{
  description = "Development for verilator";

  outputs = { self, nixpkgs, systems, ... }@inputs: let
    pkgs' = system: import nixpkgs {
      inherit system;
      overlays = [];
    };
    forSystems = f: nixpkgs.lib.genAttrs (import systems) (system: let
      pkgs = pkgs' system;

      args = { inherit pkgs; };
    in f args);

  in {
    packages = forSystems ({ pkgs, ... }: {
      verilator = pkgs.verilator.overrideAttrs (old: {
        nativeBuildInputs = old.nativeBuildInputs or [] ++ [
          pkgs.cmake
          pkgs.pkg-config
          pkgs.automake
          pkgs.autoconf
        ];
        buildInputs = old.buildInputs or [] ++ [
          pkgs.onetbb
          pkgs.hwloc
        ];
      });
    });
  };

  inputs = {
    nixpkgs.url = "github:NixOS/nixpkgs/nixos-unstable";
    systems.url = "github:nix-systems/default";
  };
}


