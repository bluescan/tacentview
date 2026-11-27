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
# Assets directory relative to the binary (see Src/TacentView.cpp), so no XDG_DATA_DIRS is
# required. A small makeWrapper step (postFixup) also puts `zenity` on the app's runtime
# PATH so its last-resort error dialogs work.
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
        pkgs.makeWrapper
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

      # The app shows its last-resort GUI error dialogs by shelling out to `zenity`
      # (see Src/TacentView.cpp). `zenity` is a buildInput, so it is present in the store,
      # but a compiled binary does not inherit it on its runtime PATH. Wrap the binary so
      # `zenity`'s bin directory is prepended to PATH at launch, keeping those dialogs
      # self-contained without touching the (community) nixpkgs derivation.
      postFixup = ''
        wrapProgram $out/bin/tacentview --prefix PATH ":" "${pkgs.zenity}/bin"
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
