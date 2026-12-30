# Server 側詳細設計（Windows 11 / RTX 3080）

## 1. ターゲット特性と軽量化の基本方針

- **GPU**: NVIDIA RTX 3080 (Ampere / GA102 / 第7世代 NVENC)
  - 対応コーデック: HEVC 8-bit/10-bit 4:2:0 および **HEVC 4:4:4**（※ AV1 エンコード非対応）。
- **モニタ出力**: `1680x1050` (16:10)
  - クライアント（`1920x1200` / 16:10）とアスペクト比完全一致のため、**サーバー側では一切スケーリングせず `1680x1050` ネイティブ原寸のままエンコード**する（帯域約 23% 削減、NVENC 処理時間短縮、GPU 3D 負荷削減）。
- **ホスト作業への非干渉**:
  - 静止時はイベント駆動スリープで CPU `~0%` / GPU `0%`。
  - 稼働時も NVENC 固定機能ハードウェアに処理を閉じ込め、CUDA / 3D シェーダコアを極力消費しない。

---

## 2. ロック画面・UAC 完全対応：2 プロセス構成

Windows のセッション分離（Session 0 Isolation）により、Session 0 のサービスから直接 DXGI / D3D11 / NVENC を実行することはできない。そのため、最小限の 2 プロセス構成を採る。

```text
[Session 0 / LocalSystem]
quickremote-svc.exe  (常駐監視のみ・RSS < 3MB)
  └─ WTSGetActiveConsoleSessionId() を監視
  └─ 自身の SYSTEM トークンを複製し TokenSessionId をアクティブセッションへ設定
  └─ CreateProcessAsUserW() で Worker を起動

[Session 1+ / LocalSystem]
quickremote-host.exe (映像キャプチャ・NVENC・UDP・入力インジェクション)
  ├─ OpenInputDesktop() + SetThreadDesktop() で通常 / ロック画面 / UAC を透過追従
  └─ sas.dll の SendSAS(FALSE) でリモートから Ctrl+Alt+Del 送信可能
```

### デスクトップ切替の無停止追従
- 通常デスクトップ（`Default`）↔ ロック画面（`Winlogon`）↔ UAC（`Secure Desktop`）の切り替えが発生すると、`IDXGIOutputDuplication::AcquireNextFrame` が `DXGI_ERROR_ACCESS_LOST` を返す。
- Worker は即座に `OpenInputDesktop` → `SetThreadDesktop` → `IDXGIOutputDuplication` 再生成を数十 ms で実行し、クライアントとの UDP セッションを切断せずストリーミングを継続する。
- ※ Phase 1 (LAN MVP) ではまず `quickremote-host.exe` 単体で動かして最速で映像・遅延を検証し、Phase 2 で `quickremote-svc.exe` ラッパーを被せる（ロジックは完全に分離する）。

---

## 3. Zero-Copy 映像パイプライン（DXGI → D3D11 → NVENC）

すべて RTX 3080 上の単一 `ID3D11Device` 内で完結させ、CPU メモリへのピクセルコピーを完全に排除する。

### 3.1 キャプチャ (`IDXGIOutputDuplication`)
1. `AcquireNextFrame(timeout_ms, &frame_info, &resource)` でイベント駆動待機（ビジーループ無し）。
2. **分岐最適化（軽さの核心）**:
   - **タイムアウト（画面・カーソル共に変化なし）**:
     - Desktop モード時は何もしない（エンコード 0 回、送信 0 バイト）。
     - 一定時間ぶりのフレーム維持が必要な場合のみ Keepalive。
   - **`frame_info.AccumulatedFrames == 0` かつカーソル変化あり**:
     - マウスが動いただけで画面ピクセルは変わっていない状態。
     - **映像エンコードを完全にスキップ**し、`PointerPosition` / `GetFramePointerShape` の結果だけを `Cursor` パケットで最優先即送信する。
   - **`frame_info.AccumulatedFrames > 0`（画面更新あり）**:
     - `IDXGIResource` から `ID3D11Texture2D` を取得し、そのまま NVENC パイプラインへ渡す。
     - 同時にカーソル変化があれば `Cursor` パケットも即送信（映像にはカーソルを焼き込まない）。

### 3.2 GPU 3D エンジン負荷 0% 戦略（固定機能直結パス）
- **最優先パス（3D/Compute シェーダ 0 回）**:
  - `IDXGIOutputDuplication` が返す `DXGI_FORMAT_B8G8R8A8_UNORM`（10-bit 時は `R10G10B10A2_UNORM`）を、GPU Copy/DMA エンジン上の `CopyResource`（`1680x1050` BGRA ≒ 7MB、RTX 3080 の 760 GB/s VRAM 帯域で **~10 μs**）で事前登録済みの NVENC 入力リングテクスチャへ逃がし、即座に `ReleaseFrame()` する。
  - そのテクスチャをそのまま NVENC (`NV_ENC_BUFFER_FORMAT_ARGB` / `ABGR10`) へ渡し、色空間変換も NVENC 側の固定機能シリコンで完結させる。
  - これにより **RTX 3080 の 3D/CUDA コア負荷を 0.0% に保ち、ホスト側のゲームや GPU 作業のフレームタイムへ一切干渉しない**。
- **フォールバック（必要時のみ最小 Compute Shader）**:
  - 実測で NVENC 直接 `ARGB` 入力時の 4:4:4 色精度（BT.709 Full Range）に不足が出た場合のみ、事前コンパイル済み DXBC（`@embedFile`）の軽量 Compute Shader（`< 0.05 ms`）へ切り替えられる構造を残す。

### 3.3 NVENC (RTX 3080) 限界低遅延パラメータ設計

- **Async Event 駆動 (`enableEncodeAsync = 1`)**:
  - Windows 専用機能である NVENC 非同期モード＋Win32 `completionEvent` を使用。ポーリングせずにエンコード完了の瞬間に OS イベントで起床するため、**遅延最小化と CPU 0% 待機**を両立する。
- **余分な解析パスの完全無効化**:
  - `enableLookahead = 0`, `enableAQ = 0`（空間/時間 AQ の追加解析パスを切ってエンコード時間を極限まで短縮）, `zeroReorderDelay = 1`。

動的モード切替（Desktop 4:4:4 ↔ Game 4:2:0）をサポートする。

| 項目 | Desktop / Coding モード | Game / High-FPS モード |
| :--- | :--- | :--- |
| **Codec** | `NV_ENC_CODEC_HEVC_GUID` | `NV_ENC_CODEC_HEVC_GUID` |
| **Chroma** | **YUV 4:4:4** (`chromaFormatIDC = 3`) | **YUV 4:2:0** (`chromaFormatIDC = 1`) |
| **Bit Depth** | 8-bit (オプション 10-bit) | 8-bit / 10-bit |
| **Frame Pacing** | イベント駆動 VFR（更新時のみ、上限 60/120Hz） | 高 FPS ターゲット（60〜120Hz+） |
| **Tuning / Preset** | `ULTRA_LOW_LATENCY` / `P3`（WAN 高圧縮） | `ULTRA_LOW_LATENCY` / `P1`（最速） |
| **Rate Control** | `CBR` + `vbvBufferSize = bitrate / fps` | `CBR` + `vbvBufferSize = bitrate / fps` |
| **GOP / Refresh** | `INFINITE_GOPLENGTH` + **Intra Refresh** | `INFINITE_GOPLENGTH` + **Intra Refresh** |
| **LTR 回復** | `enableLTR = 1`, `ltrNumFrames = 2` | `enableLTR = 1`, `ltrNumFrames = 2` |
| **Reorder 禁止** | `max_num_reorder_pics = 0`（B フレーム 0） | `max_num_reorder_pics = 0`（B フレーム 0） |
| **Slice 分割** | `sliceMode = 3` (`sliceModeData = 4`) | `sliceMode = 3` (`sliceModeData = 4`) |

- **実行時ビットレート変更**: 輻輳制御からの要求時は `nvEncReconfigureEncoder` を使用し、エンコーダ再起動・IDR 挿入なしで次フレームから即時ビットレート反映。
- **DLL ロード**: NVIDIA ドライバに標準同梱されている `nvEncodeAPI64.dll` を `LoadLibraryA` + `NvEncodeAPICreateInstance` で動的ロードするため、追加ランタイム配布は不要。

---

## 4. 入力インジェクション (`SendInput`)

- **キーボード**: クライアントから受け取った USB HID / Evdev 由来のコードを表引きして Windows Hardware **ScanCode (`KEYEVENTF_SCANCODE` / `KEYEVENTF_EXTENDEDKEY`)** で注入。NixOS と Windows 11 間の JIS/US 配列ズレを完全に防ぐ。
- **マウス**:
  - 通常時（カーソル分離）: `MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE`（クライアント側で `1920x1200` → `0..65535` 正規化済み座標をそのまま適用）。
  - ポインタロック時（FPS 等）: `MOUSEEVENTF_MOVE`（相対デルタ注入）。
- **特殊操作**: リモートの専用ショートカットで `SendSAS(FALSE)` を呼び、ロック画面の `Ctrl+Alt+Del` を実行可能。

---

## 5. ネットワークオフロード・OS スケジューラ & クロスビルド方針

- **NIC ハードウェアオフロード (Windows USO)**: LAN / 非ペーシング送信時は `UDP_SEND_MSG_SIZE` (UDP Segmentation Offload) を使い、1 フレーム分のパケット分割・チェックサム計算を NIC ハードウェアへオフロードしてシステムコール回数を 1 回に圧縮する。
- **タイマー精度**: ペーシングやフレーム待機が必要な間だけ `CREATE_WAITABLE_TIMER_HIGH_RESOLUTION` を使用（セッション切断・静止時は OS タイマー分解能を上げっぱなしにせず、ホストの省電力を阻害しない）。
- **スレッド優先度**: `AvSetMmThreadCharacteristicsW("Games")` または `THREAD_PRIORITY_ABOVE_NORMAL` を設定（CPU 実行時間自体が `< 0.3 ms/frame` と極短なため、他アプリのフレームタイムやビルドを圧迫しない）。
- **Zig クロスコンパイル**: NixOS 上から `zig build -Dtarget=x86_64-windows-gnu` で単一 `.exe`（`quickremote-host.exe` / `quickremote-svc.exe`）を生成。Win32 / DXGI / D3D11 は使用する COM vtable のみを最小定義した薄い Zig モジュールで叩き、ビルド時間とバイナリサイズを極小に保つ。
