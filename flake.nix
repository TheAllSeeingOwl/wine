{
  description = "giang17/wine d2d1-dcomp-11.22 (WoW64), built from this tree with nixpkgs' wine recipe";

  inputs.nixpkgs.url = "github:NixOS/nixpkgs/nixos-unstable";

  outputs =
    { self, nixpkgs }:
    let
      system = "x86_64-linux";
      pkgs = nixpkgs.legacyPackages.${system};

      wine = pkgs.wineWow64Packages.unstableFull.overrideAttrs (old: {
        pname = "wine-d2d1-dcomp";
        version = "11.22-${self.shortRev or self.dirtyShortRev or "dirty"}";
        src = self;
        # The fork adds an Xdamage check to configure.
        buildInputs = old.buildInputs ++ [ pkgs.libxdamage ];
      });
    in
    {
      packages.${system}.default = wine;
    };
}
