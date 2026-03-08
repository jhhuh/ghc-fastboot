{
  description = "GHC Fastboot — snapshot/restore for instant Haskell startup";

  inputs = {
    nixpkgs.url = "github:NixOS/nixpkgs/nixos-24.11";
    flake-utils.url = "github:numtide/flake-utils";
    inline-cmm = {
      url = "github:jhhuh/inline-cmm";
      flake = false;
    };
  };

  outputs = { self, nixpkgs, flake-utils, inline-cmm }:
    flake-utils.lib.eachDefaultSystem (system:
      let
        pkgs = import nixpkgs {
          inherit system;
          overlays = [
            (final: prev: {
              haskellPackages = prev.haskellPackages.override {
                overrides = hfinal: hprev: {
                  inline-cmm = hfinal.callCabal2nix "inline-cmm" inline-cmm {};
                };
              };
            })
          ];
        };
        hpkgs = pkgs.haskellPackages;
      in {
        devShells.default = pkgs.mkShell {
          buildInputs = [
            hpkgs.ghc
            hpkgs.cabal-install
            hpkgs.inline-cmm
            pkgs.hyperfine
            pkgs.linuxPackages.perf
            pkgs.zstd
            pkgs.overmind
            pkgs.tmux
          ];
        };
      }
    );
}
