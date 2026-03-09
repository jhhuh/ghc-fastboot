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
        ghc-fastboot = pkgs.haskell.lib.overrideCabal
          (hpkgs.callCabal2nix "ghc-fastboot" ./. {})
          (old: {
            # Copy linker script to build dir so BFD linker can find it
            preBuild = (old.preBuild or "") + ''
              cp ${./cbits/fastboot.ld} fastboot.ld
            '';
          });
        # Snapshot derivation: run binary once to freeze
        snapshot = pkgs.runCommand "fastboot-snapshot" {} ''
          mkdir -p $out
          ${ghc-fastboot}/bin/bench-mini-fzf-frozen 2>&1 || true
          cp /tmp/bench-mini-fzf-frozen-1M.snap $out/snapshot.snap
        '';

        # Embedded binary: objcopy snapshot into fastboot ELF section
        # The ELF loader maps this section → mremap to target_va (zero page faults)
        bench-embedded = pkgs.runCommand "bench-mini-fzf-embedded" {
          nativeBuildInputs = [ pkgs.binutils ];
        } ''
          mkdir -p $out/bin
          cp ${ghc-fastboot}/bin/bench-mini-fzf-frozen $out/bin/bench-mini-fzf-frozen
          chmod +w $out/bin/bench-mini-fzf-frozen
          objcopy --update-section fastboot=${snapshot}/snapshot.snap \
            $out/bin/bench-mini-fzf-frozen
          chmod +x $out/bin/bench-mini-fzf-frozen
        '';

        mkdocs = pkgs.runCommand "ghc-fastboot-docs" {
          nativeBuildInputs = [
            (pkgs.python3.withPackages (ps: [ ps.mkdocs ps.mkdocs-material ]))
          ];
        } ''
          cp -r ${./mkdocs.yml} mkdocs.yml
          cp -r ${./docs} docs
          mkdocs build -d $out
        '';
      in {
        packages.default = ghc-fastboot;
        packages.bench-embedded = bench-embedded;
        packages.mkdocs = mkdocs;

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
            pkgs.python3
          ];
        };
      }
    );
}
