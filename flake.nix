{
  description = "Prebuilt giang17/wine release (d2d1-dcomp-11.0), run in an FHS env";

  inputs.nixpkgs.url = "github:NixOS/nixpkgs/nixos-unstable";

  outputs =
    { self, nixpkgs }:
    let
      system = "x86_64-linux";
      pkgs = nixpkgs.legacyPackages.${system};

      version = "11.0-1428-g72a2955fc3";
      tarName = "wine-d2d1-dcomp-${version}";

      # The release tarball, unmodified.
      unwrapped = pkgs.stdenvNoCC.mkDerivation {
        pname = "wine-d2d1-dcomp-unwrapped";
        inherit version;
        src = pkgs.fetchurl {
          url = "https://github.com/giang17/wine/releases/download/build-${version}/${tarName}-x86_64.tar.xz";
          # Same digest as the release's .sha256 file (d0804247...bdac).
          hash = "sha256-0IBCR5ukRuz4EwnVwiaLY7ZsdkvzncAHQ/hq4RADvaw=";
        };
        dontConfigure = true;
        dontBuild = true;
        dontFixup = true;
        installPhase = ''
          mkdir -p $out
          cp -a . $out
        '';
      };

      fhs = pkgs.buildFHSEnv {
        name = "wine-d2d1-dcomp-fhs";
        # NEEDED entries of the release plus the libs Wine dlopen()s.
        # WoW64 build (no i386-unix), so no 32-bit libs.
        targetPkgs =
          pkgs: with pkgs; [
            alsa-lib
            glib
            libgphoto2
            gst_all_1.gstreamer
            gst_all_1.gst-plugins-base
            gst_all_1.gst-plugins-good
            gst_all_1.gst-plugins-bad
            gst_all_1.gst-plugins-ugly
            gst_all_1.gst-libav
            ocl-icd
            libpulseaudio
            udev
            libunwind
            libusb1
            wayland
            libxkbcommon
            libx11
            libxext
            libxcomposite
            libxcursor
            libxdamage
            libxfixes
            libxinerama
            libxi
            libxrandr
            libxrender
            libxxf86vm
            dbus
            libGL
            fontconfig
            freetype
            gnutls
            libkrb5
            unixODBC
            SDL2
            vulkan-loader
          ];
        profile = ''
          export GST_PLUGIN_SYSTEM_PATH_1_0=/usr/lib/gstreamer-1.0
        '';
        runScript = pkgs.writeShellScript "wine-d2d1-dcomp-run" ''exec "$@"'';
        # Don't kill wine when whatever launched it exits.
        dieWithParent = false;
      };

      # One wrapper per program in the release's bin/ (wine, wineserver, winecfg, ...).
      wine =
        pkgs.runCommand "wine-d2d1-dcomp-${version}"
          {
            passthru = { inherit unwrapped fhs; };
            meta.mainProgram = "wine";
          }
          ''
            mkdir -p $out/bin
            for p in ${unwrapped}/bin/*; do
              n=$(basename "$p")
              printf '#!%s\nexec %s %s "$@"\n' ${pkgs.runtimeShell} ${fhs}/bin/${fhs.name} "$p" > "$out/bin/$n"
              chmod +x "$out/bin/$n"
            done
          '';
    in
    {
      packages.${system}.default = wine;
    };
}
