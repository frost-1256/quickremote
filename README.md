# QuickRemote

[日本語版 README (Japanese)](README.ja.md)

**QuickRemote** is a bare-metal, ultra-low-latency, zero-3D-GPU-overhead remote desktop system written in **Zig** and **C** for **Windows 10/11 (NVIDIA NVENC) hosts** and **Linux (Wayland / DRM + VA-API + PipeWire) clients**.

It skips FFmpeg, WebRTC, Electron, and 3D GPU compositing pipelines entirely—driving DXGI Desktop Duplication, NVENC, WASAPI, Intel/AMD VA-API VDBox/VeBox, DMA-BUF Wayland Direct Scanout, and PipeWire directly with zero-allocation hot paths, SIMD-accelerated Reed-Solomon FEC, and an AEGIS-256X2 / Noise_IK encrypted UDP transport.

---

## Scope & Requirements

QuickRemote is intentionally specialized for maximum speed and minimum latency rather than broad legacy platform support:

| Side | Supported Environment |
|---|---|
| **Host (Server)** | **Windows 10 / 11 (x86-64 AVX2+)** with **NVIDIA GPU (NVENC HEVC)**<br>Includes a `LocalSystem` Session 0 Windows Service (`quickremote-svc.exe`) for cold-boot **Winlogon sign-in**, **UAC**, **SendSAS (`Ctrl+Alt+End`)**, and automatic monitor wake from Display Sleep. |
| **Client** | **Linux (x86-64)** with **Wayland** (e.g. `niri`, Sway, Hyprland, GNOME, KDE) or raw **DRM/KMS** VT, **VA-API HEVC hardware decode** (tested primarily on Intel Arc Xe2 `iHD` / `xe`, compatible with VA-API HEVC drivers), and **PipeWire** for audio.<br>Includes a single-binary Zig-native GUI (`quickremote-gui`, powered by GTK3 + Cairo CPU renderer — 0% 3D GPU, ~0% idle CPU). |
| **Network** | Direct LAN, WireGuard / **Tailscale**, or optional built-in **UDP Hole-Punching Rendezvous** (`quickremote-rendezvous`). |

---

## Architecture & Highlights

- **Zero-Copy Video Pipeline (0% 3D GPU Shader Load)**
  - **Host**: Event-driven DXGI Desktop Duplication → VRAM-to-VRAM `CopyResource` + `Flush()` → NVENC Async HEVC (`P1` Ultra-Low-Latency, **4:4:4** desktop crispness & **4:2:0** fast game mode switchable live with `Ctrl+Alt+M`) + WDDM `REALTIME` GPU priority (`D3DKMTSetProcessSchedulingPriorityClass` + `IDXGIDevice::SetGPUThreadPriority(+7)`).
  - **Client**: Custom FFmpeg-less HEVC Annex-B bitstream parser → VA-API VDBox hardware decode → optional GPU-chained VeBox/SFC HQ scaling (`--vpp`) → **Non-blocking GPU Fence Explicit Sync** (`wp_linux_drm_syncobj_v1` + `DMA_BUF_IOCTL_EXPORT_SYNC_FILE` `ppoll` fallback, eliminating `vaSyncSurface` CPU stalls!) → Zero-Copy DMA-BUF → Wayland Direct Scanout + VRR + `wp_tearing_control_v1`.
- **Sub-µs / ns Protocol & SIMD Hot Paths**
  - **Noise_IK (1-RTT)** mutual X25519 authentication + **in-place AEGIS-256X2** AEAD (`~145 ns` one-way, `~8.0 GB/s`) or **0-copy Plaintext VPN mode** (`0.05 ns` one-way inside Tailscale/WireGuard).
  - **Systematic Cauchy Reed-Solomon FEC** over `GF(2^8) / 0x11B`:
    - Intel GFNI (`vgf2p8mulb`) 4-row YMM register-blocked kernel: **`1.07 µs/frame`** (`69.8 GB/s`) for K=16, P=4 (18.7 KB).
    - AVX2 (`vpshufb`) 4-row data-outer kernel (Zen 3 / x86-64-v3): **`1.76 µs/frame`** (`42.4 GB/s`).
  - **Windows USO (`UDP_SEND_MSG_SIZE`)** 1-syscall segmented UDP bursts + Linux `recvmmsg` batching + `prctl(PR_SET_TIMERSLACK, 1)` (1 ns kernel timer slack) + optional `SO_BUSY_POLL`.
  - **Sliding-Window Min-OWD Congestion Control**: Prevents standing bufferbloat without sawtooth oscillation, paired with bitrate-aware micro-burst pacing and redundant 45 ms NACK recovery.
- **Ultra-Low-Latency Audio (WASAPI ↔ PipeWire)**
  - Event-driven WASAPI Loopback → statically linked AVX2 **Opus 5 ms** (`RESTRICTED_LOWDELAY`, 0-latency piggybacked packet redundancy, adaptive crossfade jitter buffer) OR **0-ns raw 48 kHz PCM16** (`--audio-pcm` for LAN) → lock-free atomic SPSC ring (`1.0 ns/op`) → native PipeWire 5 ms quantum.
- **Responsive Input & FPS Game Support**
  - Hardware Wayland cursor plane (0 ms local cursor), automatic FPS relative mouse capture detection (Unity/VRChat/FPS games), `THREAD_PRIORITY_TIME_CRITICAL` host injection, 1 kHz mouse reporting, and Wi-Fi WMM `AC_VO` (`DSCP EF` / `SO_PRIORITY=6`) prioritization on client uplink input packets.
- **Optional Features**
  - **Minimalist Native GUI (`quickremote-gui`)**: Profile management, live ping status, X25519 key setup, USB device selector, zero idle CPU/GPU.
  - **Performance HUD (`Ctrl+Alt+O`)**: Zero-3D-GPU `wl_subsurface` bitmap overlay (completely detached when OFF to preserve Direct Scanout).
  - **USB Forwarding (`--usb`)**: Pure Linux `usbfs` async URBs over a QoS Tier-3 reliable stream (`quickremote-host` exposes a localhost USB/IP bridge on `127.0.0.1:3240` for `usbip-win2`).

---

## Measured Local Benchmarks

Measured on Intel Core Ultra 5 228V (Lunar Lake, GFNI+AVX2) and `-Dcpu=znver3` (AVX2 `vpshufb`) with `zig build bench -Doptimize=ReleaseFast`:

| Operation | Native (GFNI + AVX2) | `-Dcpu=znver3` (AVX2) |
|---|---:|---:|
| Lock-free SPSC Ring (`push+pop`) | **1.00 ns/op** | **1.03 ns/op** |
| In-Place Plaintext VPN (`seal+open`, 1168 B) | **0.11 ns/pkt** | **0.11 ns/pkt** |
| In-Place AEGIS-256X2 (`seal+open`, 1168 B) | **291.9 ns/pkt** (~146 ns one-way, 8.00 GB/s) | **289.3 ns/pkt** (~145 ns one-way, 8.07 GB/s) |
| RS-FEC Encode (K=16, P=4, 18.7 KB frame) | **1.07 µs/frame** (69.80 GB/s) | **1.76 µs/frame** (42.39 GB/s) |
| RS-FEC Recover (4-packet burst loss) | **2.37 µs/frame** | **3.71 µs/frame** |
| Noise_IK 1-RTT Full Handshake | **559 µs** | **567 µs** |

---

## Building from Source

### NixOS / Nix Flakes (Recommended)

`flake.nix` provides Zig, `wayland-protocols`, `libva`, `pipewire`, `libopus`, `gtk3`, `nv-codec-headers`, and `libopus` sources for cross-compiling the Windows host directly from Linux.

```bash
nix develop

# Run unit tests & SIMD benchmarks
zig build test
zig build bench -Doptimize=ReleaseFast

# Build Linux client, native GUI, and optional rendezvous server
zig build client -Doptimize=ReleaseFast
zig build gui -Doptimize=ReleaseFast
zig build rendezvous -Doptimize=ReleaseFast

# Cross-compile Windows 10/11 host + Session 0 service from Linux
# Default target CPU: x86_64_v3 (AVX2+FMA+AES-NI). Use -Dserver-cpu=znver3 for Ryzen 5000+.
zig build server -Doptimize=ReleaseFast
```

Outputs are written to `zig-out/bin/`:
- Linux: `quickremote-client`, `quickremote-gui`, `quickremote-rendezvous`, `quickremote-bench`
- Windows: `quickremote-host.exe`, `quickremote-svc.exe`

### Other Linux Distributions

Install Zig 0.17+, `wayland`, `wayland-protocols`, `wayland-scanner`, `libva`, `libdrm`, `libseat`, `libinput`, `pipewire`, `opus`, and `gtk3` (for GUI), plus `nv-codec-headers` and `libopus` sources (`NV_CODEC_HEADERS_DIR`, `OPUS_SRC_DIR`) if cross-compiling the Windows host, then run the same `zig build` commands.

---

## Quick Start

### 1. Generate X25519 Keys

On Linux (or Windows with `quickremote-host.exe --keygen`):

```bash
mkdir -p ~/.config/quickremote
./zig-out/bin/quickremote-client --keygen ~/.config/quickremote/client
./zig-out/bin/quickremote-client --keygen ~/.config/quickremote/server
```

Copy `server.key` and `client.pub` to the Windows host (e.g. `C:\QuickRemote\`), and keep `client.key` and `server.pub` in `~/.config/quickremote/` on the Linux client.

### 2. Install & Start the Windows Host Service (Administrator PowerShell)

Copy `quickremote-host.exe`, `quickremote-svc.exe`, `server.key`, and `client.pub` into `C:\QuickRemote\`:

```powershell
# Open UDP 47990 on Windows Firewall
New-NetFirewallRule -DisplayName "QuickRemote UDP 47990" -Direction Inbound -Protocol UDP -LocalPort 47990 -Action Allow -Profile Any

# Install & start Session 0 LocalSystem Service (auto-starts at boot, works on Winlogon/UAC)
C:\QuickRemote\quickremote-svc.exe --install --444 --port 47990 --bitrate 12 --fec 20 --key C:\QuickRemote\server.key --client-key C:\QuickRemote\client.pub
```

Check `C:\QuickRemote\svc_host.log` to confirm `Listening on UDP :47990`.

### 3. Connect from Linux

- **GUI**:
  ```bash
  ./quickremote-gui
  ```
- **CLI**:
  ```bash
  # Direct LAN (AEGIS-256X2 encrypted)
  ./zig-out/bin/quickremote-client 192.168.1.100 --fullscreen --capture

  # Over Tailscale / WireGuard (skip inner AEAD + VeBox HQ scaling)
  ./zig-out/bin/quickremote-client 100.x.y.z --plaintext-vpn --vpp --vpp-size 1920x1200 --fullscreen --capture
  ```

Run `./zig-out/bin/quickremote-client --help` or `quickremote-host.exe --help` for all options.

---

## Keyboard Shortcuts (Client)

| Shortcut | Action |
|---|---|
| `Ctrl + Alt + F` | Toggle Fullscreen |
| `Ctrl + Alt + G` | Toggle Pointer / Keyboard Capture |
| `Ctrl + Alt + R` | Toggle Manual FPS Relative Mouse Lock |
| `Ctrl + Alt + M` | Live Chroma Switch (`4:4:4` Desktop ↔ `4:2:0` Game) |
| `Ctrl + Alt + O` | Toggle Performance HUD Overlay |
| `Ctrl + Alt + End` | Send Windows SAS (`Ctrl+Alt+Del` for Lock Screen / UAC) |
| `Ctrl + Alt + Q` | Quit |

---

## Optional: UDP Hole-Punching Rendezvous (No VPN)

If you want direct P2P over the internet without Tailscale/WireGuard, run `quickremote-rendezvous` on a small VPS with UDP `47991` open (it only exchanges `IP:Port` pairs—video traffic never passes through the server):

```bash
# On VPS
./quickremote-rendezvous --port 47991

# Add to Windows host arguments
--rendezvous <VPS_IPV4> --rendezvous-port 47991 --room <shared-secret>

# On Linux client (keep --plaintext-vpn OFF so AEGIS-256X2 encrypts traffic!)
./zig-out/bin/quickremote-client 0.0.0.0 --rendezvous <VPS_IPV4> --rendezvous-port 47991 --room <shared-secret>
```

---

## Documentation

- [docs/architecture.md](docs/architecture.md) — System architecture & design goals
- [docs/protocol.md](docs/protocol.md) — Wire format, Noise_IK handshake, FEC & congestion control
- [docs/server-win11.md](docs/server-win11.md) — Windows DXGI / NVENC / WASAPI host design
- [docs/client-nixos.md](docs/client-nixos.md) — Linux VA-API / Wayland / DRM client design
- [docs/low-layer-audit.md](docs/low-layer-audit.md) — Low-level profiling & optimization notes

---

## License

Copyright (C) 2026 QuickRemote Contributors.

This program is free software: you can redistribute it and/or modify it under the terms of the **GNU Affero General Public License v3.0** as published by the Free Software Foundation. See [LICENSE](LICENSE) for details.
