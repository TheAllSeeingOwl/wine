{
  description = "Prebuilt giang17/wine release (d2d1-dcomp-11.0) with a patched Wayland driver, run in an FHS env";

  inputs.nixpkgs.url = "github:NixOS/nixpkgs/nixos-unstable";

  outputs =
    { self, nixpkgs }:
    let
      system = "x86_64-linux";
      pkgs = nixpkgs.legacyPackages.${system};

      # The giang17/wine release that is installed, and our own version: the number of that
      # release and a counter for our changes, which starts at 1 again with every release.
      release = "11.0-1713-g122703699f";
      version = "11.0-1713.1";
      tarName = "wine-d2d1-dcomp-${release}";

      # The Wayland driver, built from this tree: unlike the release's it leaves title bars
      # and window frames to the compositor (xdg-decoration). `release` has to be a release
      # of the same source, as the driver is loaded into that release's win32u.
      waylandDriver = pkgs.stdenv.mkDerivation {
        pname = "wine-d2d1-dcomp-winewayland";
        inherit version;
        src = self;
        nativeBuildInputs = with pkgs; [
          bison
          flex
          perl
          pkg-config
          wayland-scanner
          pkgsCross.mingw-msvcrt-x86_64.buildPackages.gcc # configure insists on a PE compiler
        ];
        buildInputs = with pkgs; [
          freetype
          libGL
          libxkbcommon
          vulkan-loader
          wayland
        ];
        configureFlags = [
          "--enable-archs=x86_64"
          "--disable-tests"
          "--without-x"
        ];
        enableParallelBuilding = true;
        buildFlags = [ "dlls/winewayland.drv/winewayland.so" ];
        installPhase = ''
          install -Dm755 -t $out dlls/winewayland.drv/winewayland.so
        '';
        # The debug info refers to the compiler, which would end up in the closure.
        stripDebugList = [ "." ];
      };

      # The release tarball, unmodified except for the Wayland driver.
      unwrapped = pkgs.stdenvNoCC.mkDerivation {
        pname = "wine-d2d1-dcomp-unwrapped";
        version = release;
        src = pkgs.fetchurl {
          url = "https://github.com/giang17/wine/releases/download/build-${release}/${tarName}-x86_64.tar.xz";
          # Same digest as the release's .sha256 file (0c38ee81...c69b).
          hash = "sha256-DDjugcnQVKbkRqOVKCDt7sZwx7a9E3QU7ufZ8pH7xps=";
        };
        dontConfigure = true;
        dontBuild = true;
        dontFixup = true;
        installPhase = ''
          mkdir -p $out
          cp -a . $out

          install -m755 ${waylandDriver}/winewayland.so $out/lib/wine/x86_64-unix/winewayland.so
        '';
      };

      fhs = pkgs.buildFHSEnv {
        name = "wine-d2d1-dcomp-fhs";
        # NEEDED entries of the release plus the libs Wine dlopen()s.
        # WoW64 build (no i386-unix), so no 32-bit libs.
        # Without SDL2: nixpkgs has sdl2-compat, which aborts and takes winebus down when
        # SDL3 can't be loaded, e.g. because LD_LIBRARY_PATH has another PipeWire version.
        # Wine reads the input devices with udev instead.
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
            unixodbc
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
            passthru = { inherit unwrapped fhs waylandDriver; };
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
