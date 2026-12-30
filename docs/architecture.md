# QuickRemote アーキテクチャ設計書

## 1. コンセプトとターゲット環境

**QuickRemote** は汎用性を意図的に捨て、以下の特定ハードウェア構成に極限最適化した、**超低遅延・超軽量・非干渉（作業の邪魔をしない）** リモートデスクトップソフトウェアである。

| 役割 | ハードウェア / OS | 活用する専用機能 |
| :--- | :--- | :--- |
| **Server (自宅)** | NVIDIA RTX 3080 (Ampere) / Windows 11<br>出力: `1680x1050` (16:10) | DXGI Desktop Duplication, D3D11 Zero-Copy, 第7世代 NVENC (HEVC 4:2:0 / 4:4:4, ULL, Intra Refresh, LTR) |
| **Client (外出先/実機)** | ThinkPad T14 Gen 6 / Core Ultra 5 228V (Arc 130V Xe2) / NixOS<br>Kernel: `7.3.8-cachyos`, Driver: `xe` + `iHD`<br>表示: `1920x1200 @ 60Hz` (16:10, **VRR 有効**, 12-bit), Compositor: `niri` | VA-API (`iHD`) HW デコード, DMA-BUF Zero-Copy, Display Engine HW スケーラ, VRR, CPU 命令 (`vaes`, `vpclmulqdq`, `gfni`, `avx2`) |

### スコープ（明確な取捨選択）
- **対象**: 映像（HEVC 4:4:4 デスクトップ作業 + HEVC 4:2:0 ゲーム高 FPS 切替）、マウス・キーボード入力、ハードウェアカーソル分離、LAN / VPN (Tailscale/WireGuard) / 直接 WAN (オプション NAT 越え)、Win11 ロック画面・UAC 対応、USB 転送（Phase 3）、音声（Phase 3・拡張スロット予約）。
- **非対象（削ぎ落とし）**: ゲームパッド転送、クリップボード同期、マルチOS汎用互換、FFmpeg / WebRTC / OpenSSL 等の重量級依存。

---

## 2. 最上位原則：固定機能ハードウェア全振り & 作業への無影響

CPU や 3D シェーダコア（CUDA / Xe-core）を極力起こさず、両端の **固定機能シリコン（Fixed-Function Hardware）** を数珠繋ぎにすることで、「他作業への無影響」と「限界速度」を同時に達成する。

### 活用するハードウェア支援マトリクス

| ステージ | Server (RTX 3080 / Win11) | Client (Core Ultra 5 228V / Arc 130V / NixOS) |
| :--- | :--- | :--- |
| **映像処理** | GPU DMA Copy (~10μs) + **NVENC 固定機能**（色変換内蔵・Async Event 駆動） | **VDBox** (VA-API `iHD` HW デコード) + **VeBox/SFC**（固定機能色変換・スケーリング） |
| **画面表示** | — | **Xe2 Display Engine**（Direct Scanout + HW Scaler + HW Cursor Plane + **VRR**） |
| **暗号・FEC** | `aes` / `pclmul` / `avx2` | **`vaes` + `vpclmulqdq`**（AES-GCM）, **`gfni`**（`vgf2p8mulb` 1命令 32B 並列 RS-FEC） |
| **ネットワーク** | Windows **USO** (`UDP_SEND_MSG_SIZE`) + IOCP / 高分解能タイマー | Linux **`UDP_GRO`** + `recvmmsg` / `io_uring`（完全イベント駆動） |

### リソース予算（Resource Budget）

| 指標 | Server (Win11 / RTX 3080) 目標 | Client (NixOS / Arc 130V) 目標 |
| :--- | :--- | :--- |
| **静止時 CPU 負荷** | `< 0.2%`（完全イベント駆動スリープ） | `< 0.2%`（完全イベント駆動スリープ） |
| **稼働時 CPU 時間** | `< 0.2 ms / frame`（他コアのビルド・ゲームを阻害しない） | `< 0.2 ms / frame`（暗号・GFNI FEC・制御含む） |
| **GPU 3D エンジン負荷** | **`~0%`**（NVENC 固定機能のみ、直接テクスチャ入力） | **`~0%`**（VDBox + VeBox/SFC + Display Engine 完結） |
| **常駐メモリ (RSS)** | `< 20 MB`（Service + Worker 合計） | `< 25 MB`（ユーザー空間、EGL/Vulkan 非依存時） |
| **定常状態ヒープ確保** | **0 allocs/sec**（Zero-Alloc Steady State） | **0 allocs/sec**（Zero-Alloc Steady State） |
| **ビジーループ禁止** | 原則禁止（Async Event + 高分解能 Waitable Timer） | 原則禁止（`epoll` / `io_uring` 待ち、`SO_BUSY_POLL` はデフォルト無効） |

---

## 3. End-to-End パイプラインとレイテンシ予算

```text
[Server: Win11 / RTX 3080 (1680x1050)]              [Client: NixOS / Arc 130V (1920x1200 VRR)]
DXGI Desktop Duplication                            Raw UDP (epoll / recvmmsg)
  ├─ 画面変化あり → VRAM Zero-Copy                    ├─ AES-256-GCM (vaes) / 平文(VPN時)
  │   └─ NVENC (HEVC ULL + IntraRefresh + LTR)       ├─ GFNI Reed-Solomon FEC (vgf2p8mulb)
  │       └─ Slice-aligned Packetizer + FEC + AEAD   ├─ 自前 VA-API (iHD) HW Decode (reorder=0)
  │           └─ QoS Pacer ════════════════════════► │   └─ DMA-BUF 事前エクスポートプール
  │                                                  │       ├─ [4:2:0] Direct Scanout + HW Scaler
  │                                                  │       └─ [4:4:4] 1-Pass 高画質シェーダ (1.14x)
  └─ カーソル変化のみ → 映像スキップ・最優先即送 ───► └─ HW Cursor Plane / wl_pointer.set_cursor

SendInput (ScanCode / Rel+Abs) ◄───(冗長・最優先)──── Wayland Input / evdev+libinput
```

### レイテンシ予算（LAN 目安 / WAN は + 片道 RTT）
- **Server Capture → NVENC 完了**: `~2.0 – 3.5 ms`
- **Packetize + AEAD + FEC**: `< 0.1 ms`
- **LAN 転送**: `~0.3 – 0.8 ms`
- **Decrypt + FEC + VA-API Decode**: `~1.2 – 2.0 ms`
- **VRR / Direct Scanout Flip**: `~0.5 – 2.0 ms`
- **Glass-to-Glass 合計（LAN）**: **`~4.5 – 8.5 ms`**（カーソル操作体感はローカル描画により `~0 ms`）

---

## 4. メモリ・スレッドモデル（Zig Zero-Alloc 設計）

### 4.1 Zero-Allocation Steady State
- セッション開始時に、パケットプール、FEC ワークスペース、SPSC ロックフリーリングバッファ、DMA-BUF サーフェスプールをすべて一括事前確保する。
- デバッグ / テストビルドでは、ストリーミングのホットパスへ **確保が走った瞬間に `panic` する `FailAllocator`** を注入し、定常状態の動的確保 0 回を機械的に保証する。

### 4.2 最小スレッド構成（ロックフリー SPSC 接続）
スレッド切り替えとキャッシュスラッシングを抑えるため、最小限の専用スレッドのみで構成する。

- **Server (`quickremote-host.exe`)**:
  1. `Capture/Encode Thread`: DXGI 待機 → NVENC 投入 → ビットストリーム取得 → TX リング投入（イベント駆動）
  2. `Net I/O & Input Thread`: UDP 送信（QoS ペーシング）＋ UDP 受信（Feedback / Input / Cursor）→ 即 `SendInput`
- **Client (`quickremote-client`)**:
  1. `Net RX & Decode Thread`: UDP 受信（`recvmmsg`）→ 復号 → FEC 復元 → 即 VA-API 投入
  2. `Present & Input Thread`: Wayland / DRM イベントループ → デコード完了フレームの即フリップ ＋ キー/マウス入力の即 UDP 送信

---

## 5. リポジトリ & クロスビルド構成

NixOS 上の単一開発環境（`flake.nix`）から、Linux クライアントと Windows サーバーの両方をビルド可能にする（Windows 側に Visual Studio 不要）。

```text
quickremote/
├── flake.nix               # Zig, libva, libdrm, wayland, wayland-protocols, libinput, libxkbcommon
├── build.zig               # client (x86_64-linux-gnu), server (x86_64-windows-gnu), rendezvous, bench
├── docs/
│   ├── architecture.md     # 本ドキュメント
│   ├── protocol.md         # 独自 UDP プロトコル・暗号化・FEC・輻輳制御・QoS
│   ├── server-win11.md     # Win11 Service + DXGI + D3D11 + NVENC 設計
│   └── client-nixos.md     # NixOS + VA-API + Wayland/DRM-KMS + USB 転送設計
└── src/
    ├── proto/              # 共通: パケット, Noise_IK, AES-GCM, GFNI FEC, OWD 輻輳制御, SPSC Ring
    ├── server/             # Win11: svc, host, dxgi, nvenc, input, (usb_bridge)
    ├── client/             # NixOS: vaapi, hevc_parser, presenter(wayland/drm), input, (usbfs)
    └── rendezvous/         # オプション: 極小 UDP Hole Punching ランデブー
```

### ターゲット CPU 最適化フラグ
- **Client**: `-Dcpu=lunarlake` 相当（`+avx2,+vaes,+vpclmulqdq,+gfni,+sha`）
- **Server**: `-Dcpu=x86_64_v3+aes+pclmul`（ホスト CPU に合わせて調整可）

---

## 6. 段階的実装ロードマップ（最短で動かす）

余計な事前抽象化を避け、各 Phase で必ず実機計測しながら積み上げる。

| Phase | ゴール | 実装内容 |
| :--- | :--- | :--- |
| **Phase 0: 基盤 & 実測ハーネス** | 足回りとハードウェア実力の確定 | `flake.nix`, `build.zig`, 共通プロトコル (`Noise_IK`, `AES-256-GCM`, GFNI Reed-Solomon) 単体ベンチ、NixOS 実機で `VA-API (4:2:0 & 4:4:4) → DMA-BUF → niri` 描画検証 |
| **Phase 1: 最速 LAN MVP** | まず画面が映り操作できる最短構成 | Server (`DXGI + NVENC HEVC 4:2:0/4:4:4 + SendInput`) ⇄ Client (`自前 VA-API + Wayland + 1680x1050→1920x1200 スケーリング + カーソル分離`)、Glass-to-Glass & CPU/GPU 負荷計測 |
| **Phase 2: WAN 超高速化 & Service化** | 外出先からの実運用を完成 | 適応 GFNI FEC, NVENC LTR 回復, OWD Gradient 輻輳制御, Packet Pacing, CID ローミング, `quickremote-svc.exe` (ロック画面/UAC/SAS), オプションのランデブー (UDP Hole Punching) |
| **Phase 3: 極限化 & 拡張** | 残り要素をクリーンに追加 | DRM/KMS 直接描画バックエンド (`evdev/libinput`), USB 転送 (`usbfs` + `UsbStream` QoS 分離 + `usbip-win2` ブリッジ), 音声 (`WASAPI → Opus → PipeWire`) |
