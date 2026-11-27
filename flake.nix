# Build TacentView directly from this repository, without waiting on a nixpkgs roll.
#
#   nix run  github:bluescan/tacentview                 # run from the default branch
#   nix run  github:bluescan/tacentview/<commit-sha>    # run a specific commit
#
#   # ...or, from a checkout of this repository:
#   nix build .        # build; the resulting store path is symlinked to ./result
#   nix run .          # run the locally built binary
#
# This mirrors the in-tree nixpkgs derivation (pkgs/by-name/ta/tacentview/package.nix):
# the same build inputs, the same cmake flags (PACKAGE_NIX and
# FETCHCONTENT_SOURCE_DIR_TACENT), and the same install layout (<out>/bin/tacentview plus
# <out>/share/tacentview/Assets). Because PACKAGE_NIX is set, the application locates its
# Assets directory relative to the binary (see Src/TacentView.cpp), so no makeWrapper or
# XDG_DATA_DIRS is required.
{
  description = "Image and texture viewer";

  inputs = {
    # `nixos-unstable` is used so that a `tacent` build is guaranteed to be available (the
    # nixpkgs tacentview package and its tacent dependency live there). For stricter
    # reproducibility, pin to a specific commit, e.g.
    #   nixpkgs.url = "github:NixOS/nixpkgs/<nixpkgs-rev>";
    nixpkgs.url = "github:NixOS/nixpkgs/nixos-unstable";
  };

  outputs = { self, nixpkgs }:
  let
    systems = [ "x86_64-linux" "aarch64-linux" "x86_64-darwin" "aarch64-darwin" ];

    mkTacentView = pkgs:
    pkgs.stdenv.mkDerivation (finalAttrs: {
      pname = "tacentview";
      version = "1.0.47";

      # Build from this repository (the flake's own source).
      src = self;

      nativeBuildInputs = [
        pkgs.cmake
        pkgs.ninja
        pkgs.installShellFiles
        pkgs.autoPatchelfHook
      ];

      buildInputs = [
        pkgs.stdenv.cc.cc.lib
        pkgs.tacent
        pkgs.libx11
        pkgs.libxcb
        pkgs.zenity
      ];

      runtimeDependencies = [ pkgs.libGL ];

      cmakeFlags = [
        (pkgs.lib.cmakeFeature "FETCHCONTENT_SOURCE_DIR_TACENT" "${pkgs.tacent.src}")
        (pkgs.lib.cmakeBool "PACKAGE_NIX" true)
      ];

      installPhase = ''
        runHook preInstall

        installBin tacentview

        mkdir -p $out/share/tacentview
        cp -r ../Assets $out/share/tacentview/
        cp -r ../Linux/deb_template/usr/share/icons $out/share
        cp -r ../Linux/deb_template/usr/share/applications $out/share

        runHook postInstall
      '';

      meta = {
        description = "Image and texture viewer";
        homepage = "https://github.com/bluescan/tacentview";
        license = pkgs.lib.licenses.isc;
        maintainers = [ { name = "Tristan Grimmer"; github = "bluescan"; } ];
        mainProgram = "tacentview";
        platforms = with pkgs.lib.platforms; linux ++ darwin;
      };
    });
  in
  {
    packages = nixpkgs.lib.genAttrs systems (system:
      { tacentview = mkTacentView nixpkgs.legacyPackages.${system}; });

    # `nix run github:bluescan/tacentview` uses this app.
    apps = nixpkgs.lib.genAttrs systems (system:
      {
        default = {
          type = "app";
          program = "${packages.${system}.tacentview}/bin/tacentview";
        };
      });

    defaultPackage = nixpkgs.lib.genAttrs systems (system: packages.${system}.tacentview);
  };
}
