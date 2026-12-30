# QuickRemote

[English README](README.md)

**QuickRemote** は **Windows 10/11 (NVIDIA NVENC) ホスト** と **Linux (Wayland / DRM + VA-API + PipeWire) クライアント** に特化した、Zig + C 製の超低遅延・超軽量・3D GPU 負荷ゼロのリモートデスクトップソフトウェアです。

FFmpeg・WebRTC・Electron・3D コンポジットパイプラインを一切使わず、DXGI Desktop Duplication・NVENC・WASAPI・VA-API VDBox/VeBox・DMA-BUF Wayland Direct Scanout・PipeWire を低レイヤー API で直接駆動します。ホットパスは完全ゼロアロケーション設計で、SIMD 最適化された Reed-Solomon FEC と AEGIS-256X2 / Noise_IK 暗号化 UDP トランスポートを備えています。

---

## 対応環境（限定的・特化構成）

汎用性よりも限界の速度・低遅延・省電力（待機時 CPU 0% / 3D GPU 0%）を優先しているため、対象環境は以下に絞っています：

| 側 | 対応環境 |
|---|---|
| **ホスト (サーバー)** | **Windows 10 / 11 (x86-64 AVX2 以上)** + **NVIDIA GPU (NVENC HEVC 対応)**<br>Session 0 の `LocalSystem` Windows サービス (`quickremote-svc.exe`) 付属。コールドブート直後の **Winlogon サインイン画面**・**UAC**・**`Ctrl+Alt+End` (SendSAS)**・モニタースリープ自動起床に対応。 |
| **クライアント** | **Linux (x86-64)** + **Wayland** (`niri`, Sway, Hyprland, GNOME, KDE 等) または直接 **DRM/KMS** + **VA-API HEVC ハードウェアデコード**（Intel Arc Xe2 `iHD` / `xe` で主に検証済）+ **PipeWire**。<br>単一バイナリの Zig ネイティブ GUI (`quickremote-gui` / GTK3 + Cairo CPU 描画・3D GPU 負荷 0%) を同梱。 |
| **ネットワーク** | LAN 直結、WireGuard / **Tailscale**、または付属の **UDP ホールパンチング・ランデブーサーバー** (`quickremote-rendezvous`)。 |

---

## 主な特徴

- **完全ハードウェア固定機能パイプライン（3D GPU シェーダー負荷 0%）**
  - **ホスト**: イベント駆動 DXGI Desktop Duplication → VRAM 間 `CopyResource` + `Flush()` → NVENC Async HEVC（`P1` 超低遅延、**4:4:4** デスクトップ高精細 ↔ **4:2:0** ゲーム高速モードを `Ctrl+Alt+M` で動的切替）+ WDDM `REALTIME` GPU 優先度ブースト。
  - **クライアント**: FFmpeg 不使用の自前 HEVC Annex-B パーサ → VA-API VDBox HW デコード → オプションの GPU 直結 VeBox/SFC 高画質スケーリング (`--vpp`) → **ノンブロッキング GPU フェンス Explicit Sync**（`wp_linux_drm_syncobj_v1` + `DMA_BUF_IOCTL_EXPORT_SYNC_FILE` `ppoll` 統合により `vaSyncSurface` の CPU ブロック待ちを完全撤廃！）→ ゼロコピー DMA-BUF → Wayland Direct Scanout + VRR + `wp_tearing_control_v1`。
- **ns〜µs オーダーの通信・SIMD ホットパス**
  - **Noise_IK (1-RTT)** 相互 X25519 認証 + **インプレース AEGIS-256X2** AEAD（片道 `~145 ns` / `8.0 GB/s`）、VPN 内では暗号二重化を省く **0コピー Plaintext VPN モード**（片道 `0.05 ns`）に対応。
  - **`GF(2^8) / 0x11B` Systematic Cauchy Reed-Solomon FEC**:
    - Intel GFNI (`vgf2p8mulb`) 4行レジスタ常駐カーネル: **`1.07 µs/frame`** (`69.8 GB/s`, K=16, P=4 / 18.7 KB)。
    - AVX2 (`vpshufb`) 4行 Data-outer カーネル (Zen 3 / x86-64-v3): **`1.76 µs/frame`** (`42.4 GB/s`)。
  - **Windows USO (`UDP_SEND_MSG_SIZE`)** による 1 syscall セグメント送信 + Linux `recvmmsg` バッチ受信 + `prctl(PR_SET_TIMERSLACK, 1)`（カーネルタイマー遅延 1 ns）+ オプション `SO_BUSY_POLL`。
  - **スライディング Min-OWD 輻輳制御**: ルーターのバッファブロート滞留を見逃さずパケロス前に帯域制御し、ビットレート連動マイクロバーストと 45 ms 二重 NACK で瞬断を最小化。
- **超低遅延音声 (WASAPI ↔ PipeWire)**
  - イベント駆動 WASAPI ループバック → 静的リンク AVX2 **Opus 5 ms**（`RESTRICTED_LOWDELAY`、0 遅延冗長ピギーバック、適応ジッターバッファ＋クロスフェード）または LAN 向け **0-ns 非圧縮 48 kHz PCM16** (`--audio-pcm`) → Lock-free `_Atomic` SPSC リング (`1.0 ns/op`) → PipeWire 5 ms クォンタム再生。
- **ゲーム向け入力・カーソル最適化**
  - Wayland ハードウェアカーソル分離（0 ms ローカルカーソル）、FPS ゲーム（VRChat / Unity / 各種 FPS 等）の相対マウスロック自動検出、ホスト入力スレッド `THREAD_PRIORITY_TIME_CRITICAL` 化、1 kHz マウス送信、クライアント上り入力パケットの Wi-Fi WMM `AC_VO` (`DSCP EF` / `SO_PRIORITY=6`) 最優先化。
- **その他の機能**
  - **ミニマル Native GUI (`quickremote-gui`)**: プロファイル管理・ライブ ping・鍵生成・USB デバイス選択。
  - **パフォーマンス HUD (`Ctrl+Alt+O`)**: 3D GPU 負荷ゼロの `wl_subsurface` ビットマップ表示（OFF 時は完全デタッチして Direct Scanout を維持）。
  - **USB 転送 (`--usb`)**: Linux `usbfs` 非同期 URB を QoS Tier-3 信頼ストリームで転送（ホスト側 `127.0.0.1:3240` の USB/IP ブリッジ経由で `usbip-win2` と連携）。

---

## 実測ベンチマーク

Intel Core Ultra 5 228V (Lunar Lake, GFNI+AVX2) および `-Dcpu=znver3` (AVX2 `vpshufb`) 上で `zig build bench -Doptimize=ReleaseFast` を計測した結果：

| 処理 | Native (GFNI + AVX2) | `-Dcpu=znver3` (AVX2) |
|---|---:|---:|
| Lock-free SPSC Ring (`push+pop`) | **1.00 ns/op** | **1.03 ns/op** |
| In-Place Plaintext VPN (`seal+open`, 1168 B) | **0.11 ns/pkt** | **0.11 ns/pkt** |
| In-Place AEGIS-256X2 (`seal+open`, 1168 B) | **291.9 ns/pkt** (片道 ~146 ns, 8.00 GB/s) | **289.3 ns/pkt** (片道 ~145 ns, 8.07 GB/s) |
| RS-FEC Encode (K=16, P=4, 18.7 KB フレーム) | **1.07 µs/frame** (69.80 GB/s) | **1.76 µs/frame** (42.39 GB/s) |
| RS-FEC Recover (4 パケット連続欠損復旧) | **2.37 µs/frame** | **3.71 µs/frame** |
| Noise_IK 1-RTT ハンドシェイク | **559 µs** | **567 µs** |

---

## ビルド方法

### NixOS / Nix Flakes（推奨）

`flake.nix` に Zig・Wayland プロトコル・VA-API・PipeWire・Opus・GTK3・Windows クロスコンパイル用の `nv-codec-headers` / `libopus` ソースがすべて定義されています。

```bash
nix develop

# 単体テスト・ベンチマーク
zig build test
zig build bench -Doptimize=ReleaseFast

# Linux クライアント・GUI・ランデブーサーバーのビルド
zig build client -Doptimize=ReleaseFast
zig build gui -Doptimize=ReleaseFast
zig build rendezvous -Doptimize=ReleaseFast

# Windows 10/11 ホスト + Session 0 サービスのクロスコンパイル
# デフォルト CPU は x86_64_v3 (AVX2+FMA+AES-NI)。Ryzen 5000 以降なら -Dserver-cpu=znver3 も指定可能
zig build server -Doptimize=ReleaseFast
```

生成物（`zig-out/bin/`）:
- Linux: `quickremote-client`, `quickremote-gui`, `quickremote-rendezvous`, `quickremote-bench`
- Windows: `quickremote-host.exe`, `quickremote-svc.exe`

### その他の Linux ディストリビューション

Zig 0.17 以降、`wayland`, `wayland-protocols`, `wayland-scanner`, `libva`, `libdrm`, `libseat`, `libinput`, `pipewire`, `opus`, `gtk3`（GUI 用）を導入し、Windows クロスコンパイル時は `NV_CODEC_HEADERS_DIR` / `OPUS_SRC_DIR` を指定して同様に `zig build` できます。

---

## クイックスタート

### 1. X25519 鍵ペアの生成

```bash
mkdir -p ~/.config/quickremote
./zig-out/bin/quickremote-client --keygen ~/.config/quickremote/client
./zig-out/bin/quickremote-client --keygen ~/.config/quickremote/server
```

- **Windows ホスト側**（例: `C:\QuickRemote\`）へ `server.key` と `client.pub` を配置
- **Linux クライアント側**（`~/.config/quickremote/`）へ `client.key` と `server.pub` を残す

### 2. Windows ホストサービスの登録（管理者 PowerShell）

`C:\QuickRemote\` に `quickremote-host.exe`, `quickremote-svc.exe`, `server.key`, `client.pub` を置いて実行します：

```powershell
# Windows ファイアウォールで UDP 47990 を許可
New-NetFirewallRule -DisplayName "QuickRemote UDP 47990" -Direction Inbound -Protocol UDP -LocalPort 47990 -Action Allow -Profile Any

# Session 0 LocalSystem サービスとして登録・起動（PC 起動時に自動起動、ロック画面/UAC対応）
C:\QuickRemote\quickremote-svc.exe --install --444 --port 47990 --bitrate 12 --fec 20 --key C:\QuickRemote\server.key --client-key C:\QuickRemote\client.pub
```

`C:\QuickRemote\svc_host.log` に `Listening on UDP :47990` と出ていれば準備完了です。

### 3. Linux から接続

- **GUI で接続**:
  ```bash
  ./quickremote-gui
  ```
- **CLI で接続**:
  ```bash
  # 自宅 LAN 直結（AEGIS-256X2 暗号化）
  ./zig-out/bin/quickremote-client 192.168.1.100 --fullscreen --capture

  # Tailscale / WireGuard 経由（VPN 平文最適化 + VeBox 高画質スケーリング）
  ./zig-out/bin/quickremote-client 100.x.y.z --plaintext-vpn --vpp --vpp-size 1920x1200 --fullscreen --capture
  ```

詳細オプションは `./zig-out/bin/quickremote-client --help` / `quickremote-host.exe --help` を参照してください。

---

## ショートカットキー（クライアント）

| キー | 機能 |
|---|---|
| `Ctrl + Alt + F` | フルスクリーン切替 |
| `Ctrl + Alt + G` | マウス・キーボードキャプチャ切替 |
| `Ctrl + Alt + R` | FPS 相対マウスロックの手動切替 |
| `Ctrl + Alt + M` | クロマ動的切替（`4:4:4` デスクトップ ↔ `4:2:0` ゲーム） |
| `Ctrl + Alt + O` | パフォーマンス HUD 表示切替 |
| `Ctrl + Alt + End` | Windows SAS (`Ctrl+Alt+Del`) 送信（ロック画面 / UAC 用） |
| `Ctrl + Alt + Q` | 終了 |

---

## オプション: ランデブー P2P（VPN なしで NAT 越え）

Tailscale 等を使わず公開 IPv4 を持つ VPS 経由で P2P 穴あけ（STUN + シグナリング相当）を行う場合：

```bash
# VPS 側 (UDP 47991 を開放。映像データは一切中継しません)
./quickremote-rendezvous --port 47991

# Windows ホストの起動引数に追加
--rendezvous <VPSのIPv4> --rendezvous-port 47991 --room <任意の合言葉>

# Linux クライアント側（※VPN なしなので --plaintext-vpn は付けない）
./zig-out/bin/quickremote-client 0.0.0.0 --rendezvous <VPSのIPv4> --rendezvous-port 47991 --room <任意の合言葉>
```

---

## 設計ドキュメント

- [docs/architecture.md](docs/architecture.md) — 全体アーキテクチャ
- [docs/protocol.md](docs/protocol.md) — ワイヤプロトコル・Noise_IK・FEC・輻輳制御
- [docs/server-win11.md](docs/server-win11.md) — Windows DXGI / NVENC / WASAPI 設計
- [docs/client-nixos.md](docs/client-nixos.md) — Linux VA-API / Wayland / DRM 設計
- [docs/low-layer-audit.md](docs/low-layer-audit.md) — 低レイヤープロファイリング・最適化記録

---

## ライセンス

Copyright (C) 2026 QuickRemote Contributors.

本ソフトウェアは **GNU Affero General Public License v3.0 (AGPL-3.0)** のもとで公開されています。詳細は [LICENSE](LICENSE) を参照してください。
