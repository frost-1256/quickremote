{
  description = "QuickRemote - Ultra-low-latency hardware-accelerated remote desktop (RTX 3080/Win11 <-> Arc 130V/NixOS)";

  inputs = {
    nixpkgs.url = "nixpkgs";
  };

  outputs = { self, nixpkgs }:
    let
      system = "x86_64-linux";
      pkgs = import nixpkgs { inherit system; };
      runtimeLibPath = pkgs.lib.makeLibraryPath [
        pkgs.gtk3
        pkgs.gtk4
        pkgs.libGL
        pkgs.libglvnd
        pkgs.wayland
        pkgs.libxkbcommon
        pkgs.fontconfig
        pkgs.freetype
        pkgs.pango
        pkgs.cairo
        pkgs.glib
        pkgs.libva
        pkgs.libdrm
        pkgs.libinput
        pkgs.seatd
        pkgs.pipewire
        pkgs.libopus
      ];
    in
    {
      devShells.${system}.default = pkgs.mkShell {
        name = "quickremote-dev";

        nativeBuildInputs = with pkgs; [
          zig
          pkg-config
          wayland-scanner
          libva-utils
          drm_info
          wayland-utils
        ];

        buildInputs = with pkgs; [
          libva
          libdrm
          wayland
          wayland-protocols
          libxkbcommon
          libinput
          seatd
          pipewire
          libopus
          gtk3
          gtk4
          libGL
          fontconfig
          freetype
          cairo
          pango
          adwaita-icon-theme
          gsettings-desktop-schemas
          nv-codec-headers-12
        ];

        shellHook = ''
          export LIBVA_DRIVERS_PATH="''${LIBVA_DRIVERS_PATH:-/run/opengl-driver/lib/dri}"
          export LIBVA_DRIVER_NAME="''${LIBVA_DRIVER_NAME:-iHD}"
          export WAYLAND_PROTOCOLS_DIR="${pkgs.wayland-protocols}/share/wayland-protocols"
          export NV_CODEC_HEADERS_DIR="${pkgs.nv-codec-headers-12}/include"
          export OPUS_SRC_DIR="${pkgs.libopus.src}"
          export LD_LIBRARY_PATH="${runtimeLibPath}''${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
          export XDG_DATA_DIRS="${pkgs.gtk3}/share/gsettings-schemas/${pkgs.gtk3.name}:${pkgs.gtk4}/share/gsettings-schemas/${pkgs.gtk4.name}:${pkgs.gsettings-desktop-schemas}/share/gsettings-schemas/${pkgs.gsettings-desktop-schemas.name}:${pkgs.adwaita-icon-theme}/share''${XDG_DATA_DIRS:+:$XDG_DATA_DIRS}"
        '';
      };
    };
}
