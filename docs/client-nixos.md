# Client 側詳細設計（NixOS / Intel Arc 130V / `niri` & DRM-KMS）

## 1. 実機環境（検証済み前提）

本クライアントは実機（ThinkPad T14 Gen 6）のハードウェア・カーネル・コンポジタ特性に完全最適化して設計する。

- **CPU**: Intel Core Ultra 5 228V (`avx2`, `vaes`, `vpclmulqdq`, `gfni`, `sha_ni`)
- **GPU / Media**: Intel Arc 130V (Xe2) / カーネルドライバ `xe` / VA-API `iHD_drv_video.so` (`/dev/dri/renderD128`)
- **Display**: `eDP-1` `1920x1200 @ 60Hz` (16:10, Scale 1, Max 12-bit, **VRR 有効**)
- **Compositor**: `niri` (Wayland) + TTY からの DRM/KMS 直接描画モード併用
- **Kernel**: `7.3.8-cachyos (PREEMPT_DYNAMIC)`

---

## 2. FFmpeg レス自前 VA-API 超低遅延デコーダ (`src/client/vaapi.zig`)

### 2.1 なぜ FFmpeg (`libavcodec`) を使わないか
1. **隠れ遅延の根絶**: 汎用デコーダ内部のフレームスレッド・リオーダリングバッファ（+1〜2 フレーム）を構造的に排除する。
2. **LTR 同期**: サーバーの NVENC LTR スロット管理と、クライアントの VA-API DPB (Decoded Picture Buffer) を 1:1 で直接同期できる。
3. **極小バイナリ & 低メモリ**: 依存は `libva` / `libva-drm` のみ。

### 2.2 パイプライン詳細
- **初期化**: `/dev/dri/renderD128` を `vaGetDisplayDRM()` で直接開く（Wayland にも X11 にも非依存なため、Wayland バックエンドと DRM/KMS バックエンドでデコーダを完全に共有）。
- **対応プロファイル**:
  - 4:2:0 8-bit: `VAProfileHEVCMain` → `NV12`
  - 4:2:0 10-bit: `VAProfileHEVCMain10` → `P010`
  - 4:4:4 8/10-bit: `VAProfileHEVCMain444` / `VAProfileHEVCSccMain` → 起動時 `vaQuerySurfaceAttributes` で `iHD` がサポートする最適フォーマット（`XYUV` / `Y410` 等）を自動選択。
- **自前極小 HEVC パーサ**: サーバーが自分の NVENC 出力に限定されるため、必要な NAL (`VPS` / `SPS` / `PPS` / `SliceSegmentHeader`) だけをゼロアロケーションでパースし、`VAPictureParameterBufferHEVC` / `VASliceParameterBufferHEVC` / `VASliceDataBufferType` を直接 `vaRenderPicture` へ投入する。
- **DMA-BUF 事前エクスポートプール**:
  - 起動時に 4〜6 枚の `VASurfaceID` を確保し、`vaExportSurfaceHandle(..., VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2, ...)` で `VADRMPRIMESurfaceDescriptor`（fd, fourcc, DRM modifier, stride, offset）を取得してキャッシュ。
  - ストリーミング中は毎フレーム `export/close` を行わず、ゼロシステムコールで描画側へ参照渡しする。

---

## 3. 1680x1050 → 1920x1200：完全固定機能（3D ゼロ）表示戦略

サーバーの `1680x1050` (16:10) と ThinkPad の `1920x1200` (16:10) はアスペクト比完全一致（拡大率 `8/7 = 1.142857x`）。**3D エンジン（Xe-core / EGL / Vulkan）を極力起こさず、Intel 固定機能シリコンだけで完結させる優先順位**で設計する。

| 優先順位・パス | 適用モード | 使用する固定機能ハードウェア | メリット |
| :--- | :--- | :--- | :--- |
| **Path 1 (最優先): Display Direct Scanout** | 4:2:0 ゲーム / 省電力 | **VDBox** (Decode) → DMA-BUF (`NV12`/`P010`) → **Xe2 Display Engine HW Scaler** | **3D 稼働 0%、VPP 稼働 0%**、理論上最小遅延・最小電力 |
| **Path 2 (最優先 4:4:4): VA-API VPP / SFC** | 4:4:4 デスクトップ / 文字重視 | **VDBox** (Decode) → **VeBox / SFC 固定機能**（色変換 + `1680x1050→1920x1200` AVS 高品質スケーリング + シャープネス）→ DMA-BUF (`XRGB8888`/`XRGB2101010`) → Direct Scanout | **3D エンジン稼働 0% のまま** 4:4:4 の色変換と非整数 1.14x 高画質拡大を完結。**Mesa/EGL/Vulkan 依存すら不要** |
| **Path 3 (フォールバック): 1-Pass シェーダ** | Phase 0 実測で SFC が 4:4:4 非対応または文字鮮明さが不足した場合のみ | DMA-BUF → 最小 GLES3/Vulkan 1-Pass Lanczos2 + シャープニング (`< 0.2 ms`) | 確実に文字視認性を担保する保険パス |

※ 画面更新パケットが届いていない静止時は一切再描画・フリップを行わない（CPU / GPU / メディアエンジン 0%）。

---

## 4. 描画 & 入力バックエンド抽象化 (`Presenter`)

デコーダ出力の `DmaBufFrame` と `CursorUpdate` を共通インターフェース `Presenter` へ渡し、起動オプションで 2 つのバックエンドを切り替え可能にする。

### 4.1 Backend A: Wayland（普段使い・`niri` 最適化 / Phase 1 実装）
- **使用プロトコル**:
  - `wl_compositor`, `xdg_shell`（ウィンドウ / フルスクリーン切替）
  - `zwp_linux_dmabuf_v1`（DMA-BUF 直接 `wl_buffer` 化、キャッシュ再利用）
  - `wp_viewport`（Direct Scanout 時の `1680x1050 → 1920x1200` ハードウェアスケーリング）
  - `wp_presentation`（実際のスキャンアウト時刻を取得し、正確な遅延テレメトリを計測）
  - `zwp_keyboard_shortcuts_inhibit_v1`（フルスクリーン時に `Super` / `Alt+Tab` を `niri` に奪われず Win11 へ透過送信）
  - `zwp_relative_pointer_v1` + `zwp_pointer_constraints_v1`（FPS 等のポインタロック・相対入力）
  - `wl_pointer.set_cursor`（サーバーから分離送信されたカーソル形状をローカル即描画）
  - `wp_tearing_control_v1`（対応時・非 VRR 時の即時提示フォールバック）
- **VRR (`eDP-1`) の活用**:
  - `wl_surface.frame` 待ちで 60Hz に縛られず、デコード完了した瞬間に `wl_surface.commit` することで、`niri` + `eDP-1` の VRR を活かしてフレーム到着タイミングに画面リフレッシュを同期させる。

### 4.2 Backend B: DRM/KMS 直接描画（TTY 極限モード / Phase 3 実装）
- `libseat` 経由で root 権限なしに DRM マスター取得（コンポジタ完全レス）。
- `drmModeAtomicCommit`（`DRM_MODE_ATOMIC_NONBLOCK` + `VRR_ENABLED=1` / 非同期フリップ対応時 `DRM_MODE_PAGE_FLIP_ASYNC`）。
- 映像を Primary / Overlay Plane へ、分離カーソルを **`DRM_PLANE_TYPE_CURSOR`** へ直接設定（カーソル遅延 0.x ms）。
- 入力は `evdev` / `libinput` 直接読み取り（`epoll` / `io_uring` でイベント取得から UDP 送出まで数十 μs）。

---

## 5. USB 転送機能（Phase 3 実装・プロトコルは初期から予約）

外出先の ThinkPad に挿した USB デバイスを自宅の Windows 11 へ透過パススルーする設計。

- **Client (NixOS) 側**:
  - Linux カーネルの **`usbfs` (`/dev/bus/usb/BBB/DDD`)** を Zig から直接 `ioctl(USBDEVFS_SUBMITURB / USBDEVFS_REAPURB)` で非同期制御（追加カーネルモジュール不要・ユーザー空間完結）。
  - ユーザーが明示指定した VID:PID またはバス・ポートのデバイスのみを `USBDEVFS_CLAIMINTERFACE` でアタッチし、URB を QuickRemote の `UsbStream` チャネルへ流す。
- **Server (Windows 11) 側**:
  - Windows 11 のドライバ署名強制（DSE）をクリーンに満たすため、Microsoft UDE ベースの成熟した署名済み OSS ドライバ **`usbip-win2`** と連携する。
  - `quickremote-host.exe` 内に極小の localhost USB/IP ブリッジを持ち、`UsbStream` チャネル経由で届いた URB を `usbip-win2` へ受け渡す。
- **映像・入力への無影響保証**:
  - `docs/protocol.md` の QoS スケジューラにより、USB Bulk 転送は映像・入力の余剰帯域のみを使用するため、大容量転送中でもデスクトップ操作や映像の低遅延が維持される。

---

## 6. ネットワーク & バッテリー配慮（NixOS）

- **完全イベント駆動 & NIC オフロード**: 受信待機は `epoll` + `recvmmsg`（または `io_uring`）で行い、ビジーループを行わない。`UDP_GRO` によるカーネル/NIC 受信結合を活用してシステムコール回数と CPU 割り込みを最小化する。`SO_BUSY_POLL` はデフォルト無効（LAN 極限計測時のみフラグで有効化）。
- **省電力**: デスクトップ静止時はネットワーク受信・VA-API デコード・画面コミットがすべて停止し、ThinkPad の他作業やバッテリー持続時間への影響を最小化する。
