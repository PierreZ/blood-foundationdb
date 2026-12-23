{
  description = "A FoundationDB client for the Blood programming language";

  inputs = {
    nixpkgs.url = "github:NixOS/nixpkgs/nixpkgs-unstable";
    # The Blood compiler (built from its release source) and buildBloodPackage.
    blood-nix = {
      url = "github:sakompella/blood.nix";
      inputs.nixpkgs.follows = "nixpkgs";
    };
    # libfdb_c, fdbserver and fdbcli, one attribute per release series.
    fdb-overlay = {
      url = "github:foundationdb-rs/overlay";
      inputs.nixpkgs.follows = "nixpkgs";
    };
  };

  # The Blood compiler takes a while to bootstrap from source; this cache has it prebuilt.
  nixConfig = {
    extra-substituters = [ "https://sakompella.cachix.org" ];
    extra-trusted-public-keys = [
      "sakompella.cachix.org-1:OjPugcb7pcTP4SjrmPXLV1TdP8v6XvoetfHnigyDtiA="
    ];
  };

  outputs =
    {
      self,
      nixpkgs,
      blood-nix,
      fdb-overlay,
    }:
    let
      # The systems that both Blood and the FoundationDB overlay support.
      systems = [
        "x86_64-linux"
        "aarch64-linux"
        "aarch64-darwin"
      ];
      pkgsFor = nixpkgs.lib.genAttrs systems (
        system:
        import nixpkgs {
          inherit system;
          overlays = [
            blood-nix.overlays.default
            fdb-overlay.overlays.default
          ];
        }
      );
      eachSystem = f: nixpkgs.lib.mapAttrs (_: f) pkgsFor;

      # One FoundationDB series: libfdb_c, fdbserver and fdbcli of the same release.
      fdbFor = pkgs: series: {
        lib = pkgs."libfdb${series}";
        server = pkgs."fdbserver${series}";
        cli = pkgs."fdbcli${series}";
      };

      # The development shell over one series. `default` is 7.4, the release whose headers the
      # client embeds; `fdb73` and `fdb71` run the tests against older client libraries and
      # clusters (7.1 is the oldest libfdb_c supported).
      shellFor =
        pkgs: series:
        let
          fdb = fdbFor pkgs series;
        in
        pkgs.mkShellNoCC {
          packages = [
            pkgs.blood
            fdb.lib
            fdb.server
            fdb.cli
            # For the bindingtester harness (scripts/setup_bindingtester.sh).
            pkgs.python3
            pkgs.git
            # For scripts/sanitizer_check.sh: nixpkgs' clang links its sanitizer runtimes
            # (compiler-rt) into its resource directory, as does the clang Blood uses for
            # `blood test --asan` / `--ubsan`.
            pkgs.clang
            # llvm-symbolizer: LeakSanitizer matches sanitizers/lsan.supp against function
            # names, so without it every leak of libfdb_c's network thread is reported.
            pkgs.llvmPackages.llvm
          ];
          # The client loads libfdb_c at run time (dlopen), from FDB_LIBRARY_PATH or else
          # LD_LIBRARY_PATH (DYLD_LIBRARY_PATH on macOS); nothing links it.
          shellHook = ''
            export LD_LIBRARY_PATH="${fdb.lib}/lib''${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
            export DYLD_LIBRARY_PATH="${fdb.lib}/lib''${DYLD_LIBRARY_PATH:+:$DYLD_LIBRARY_PATH}"
          '';
        };
    in
    {
      # Older series only where the overlay packages a cluster for them.
      devShells = eachSystem (
        pkgs:
        {
          default = shellFor pkgs "74";
        }
        // builtins.listToAttrs (
          map (s: nixpkgs.lib.nameValuePair "fdb${s}" (shellFor pkgs s)) (
            builtins.filter (s: pkgs ? "fdbserver${s}") [
              "73"
              "71"
            ]
          )
        )
      );

      formatter = eachSystem (pkgs: pkgs.nixfmt-tree);
    };
}
