# 独自プロトコル & WAN 超低遅延トランスポート仕様 (`src/proto`)

## 1. 設計方針

- **単一 UDP ポート多重化**: 映像・入力・カーソル・制御・USB・音声（予約）をすべて 1 本の UDP ソケットで扱う（NAT 越え・ファイアウォール通過・ローミングを単純化）。
- **x86_64 専用 Little Endian 固定**: サーバー・クライアント双方が `x86_64` のため、全フィールドを Little Endian で統一しバイトスワップを撤廃する。
- **外部暗号ライブラリ依存ゼロ**: Zig 標準ライブラリ `std.crypto` のみで `Noise_IK` と `AES-256-GCM` を実装する。

---

## 2. バイナリ・ワイヤーフォーマット

### 2.1 共通ヘッダ（固定 16 バイト）

```text
Offset  Size  Field        Description
------  ----  -----------  -------------------------------------------------
0       1B    type_flags   [7:4] PacketType (4-bit), [3] Encrypted, [2] KeyPhase, [1:0] Reserved
1       1B    sub_flags    チャネル固有フラグ（FEC種別 / Frame境界 / Mode等）
2       2B    payload_len  ペイロード長（バイト、AEADタグ含まず）
4       4B    conn_id      Connection ID（IP/Port変更時の0-RTTローミング用）
8       4B    packet_seq   単調増加シーケンス番号（AEAD 96-bit Nonce 下位32bitに直結）
12      4B    send_ts_us   送信時刻（マイクロ秒、約71分でラップ、OWD勾配計算用）
------
16      var   payload      暗号化時: Ciphertext / 平文時: Plaintext
16+len  16B   auth_tag     AES-256-GCM 認証タグ（Encrypted=0 の VPN 平文モード時は 0B）
```

- **Header AAD**: 16B 共通ヘッダ全体を AEAD の Associated Data (AAD) に含め、ヘッダ改ざん（`conn_id` や `send_ts_us` の書き換え）を防ぐ。
- **Nonce 構築（送信用バイト 0B）**: `nonce[12] = [direction(1B), key_epoch(7B), packet_seq(4B)]`（サーバー/クライアントで `direction` を変えて衝突を完全に防止）。
- **MTU 管理**: IP フラグメンテーションを根絶するため、最大 UDP ペイロード長をデフォルトで以下に制限する：
  - 直接 LAN: `1400 B`
  - VPN (Tailscale / WireGuard): `1280 B`
  - 直接 WAN: `1200 B`

### 2.2 PacketType 一覧（4-bit）

| ID | 名称 | 方向 | 優先度 | 説明 |
| :--- | :--- | :--- | :--- | :--- |
| `0x0` | `Handshake` | 双方向 | 最高 | `Noise_IK` 1-RTT 鍵交換・相互認証 |
| `0x1` | `Input` | C → S | **最高 (Pacing バイパス)** | マウス移動・ボタン・キー ScanCode（冗長同封） |
| `0x2` | `Cursor` | S → C | **最高 (Pacing バイパス)** | カーソル座標・可視性・形状ビットマップ |
| `0x3` | `Feedback` | C → S | **最高 (Pacing バイパス)** | OWD 勾配・ロス率・LTR ACK / NACK |
| `0x4` | `Video` | S → C | 高 (Pacing 対象) | HEVC フレーム断片 + FEC パリティ |
| `0x5` | `Control` | 双方向 | 高 (軽量 ARQ) | モード切替 (4:4:4/4:2:0)・解像度・SAS・設定 |
| `0x6` | `Keepalive` | 双方向 | 中 | NAT 維持・RTT 計測・CID 移動通知 |
| `0x7` | `NatPunch` | 双方向 | 中 | オプションの UDP Hole Punching 疎通確認 |
| `0x8` | `UsbStream` | 双方向 | 中〜低 (QoS 制限) | Phase 3: 信頼性・順序保証付き USB URB 転送 |
| `0x9` | `Audio` | S → C | 即時 | 48 kHz ステレオ Opus 5 ms、前フレームの冗長送信に対応 |

---

## 3. 認証・暗号化 & ローミング

### 3.1 1-RTT 相互認証 (`Noise_IK`)
- 事前準備として、サーバーとクライアントの X25519 静的公開鍵（32B）を互いに登録する（SSH `authorized_keys` 方式、CA・パスワード不要）。
- **Message 1 (`C → S`)**: `e, es, s, ss` + 初期ケイパビリティ（暗号化希望 / 平文希望等）。未登録クライアントの公開鍵は即座にサイレントドロップ。
- **Message 2 (`S → C`)**: `e, ee, se` + 割り当てられた `conn_id` + サーバー解像度 (`1680x1050`)。
- 合計 **1-RTT** で前方秘匿性（Forward Secrecy）付きのセッション鍵を確立する。

### 3.2 データプレーン暗号 (`AEGIS-256X2`) & VPN 時の二重暗号化回避
- 実機ベンチマーク結果に基づき、データプレーンには VAES ハードウェア命令ネイティブの **`AEGIS-256X2`**（1168B パケット片道 **~139 ns / 8.4 GB/s**、AES-256-GCM 比 **26.8 倍高速**）を採用する。
- Tailscale / WireGuard 経由と明示指定された場合、`Noise_IK` で相互認証した上で `Encrypted = 0`（データプレーン平文）を選択可能。
- 直接 WAN 接続時は常に `AEGIS-256X2` を強制する。

### 3.3 0-RTT Connection Migration（外出先ローミング対応）
- 外出先で Wi-Fi ↔ 5G テザリング切替やスリープ復帰によりクライアントの送信元 IP/Port が変化しても、サーバーは `conn_id` に一致しかつ AEAD 検証（または認証済みシーケンス）を通過したパケットを受けた瞬間に宛先エンドポイントを更新し、再ハンドシェイクなしで即座に映像送出を継続する。

---

## 4. 映像ロス対策（0-RTT GFNI FEC + NVENC LTR 回復）

### 4.1 Video ペイロード先頭ヘッダ（12B）
```text
frame_id     : u32  // フレーム連番
pkt_idx      : u16  // 0..data_pkts-1 はデータ、data_pkts..data_pkts+parity_pkts-1 は FEC パリティ
data_pkts    : u8   // 本フレームのデータパケット総数 (K)
parity_pkts  : u8   // 本フレームのパリティパケット総数 (P)
frame_flags  : u8   // [0] 4:4:4, [1] 10-bit, [2] IDR, [3] IntraRefresh, [4] MarkLTR, [5] RefLTR
ltr_slot     : u8   // 参照または登録する LTR スロット番号 (0..1)
slice_offset : u16  // フレーム先頭またはスライス境界整合情報
```

### 4.2 適応 Reed-Solomon FEC (GF(2⁸))
- **`K <= 4`（デスクトップ微小差分）**: XOR / 複製パリティ（計算コストほぼゼロ）。
- **`K >= 5`**: Systematic Reed-Solomon over GF(2⁸)。
  - Client (Core Ultra 5 228V) では **AVX2 + GFNI (`vgf2p8mulb`)** による 32 バイト並列ガロア体乗算を実装し、数 GB/s 以上の復元速度で CPU 負荷を事実上ゼロにする。
  - パリティ率 `P/K` はクライアントからの実測ロス率報告に応じて `0%`（クリーン LAN）〜 `30%`（不安定 WAN）まで動的調整。

### 4.3 LTR (Long-Term Reference) による帯域スパイク無し回復
- サーバーはクライアントが正常デコード完了した直近フレームを NVENC の LTR スロット（2 枠）へ順次登録する。
- FEC で救えないバーストロスが発生した場合、クライアントは即座に `Feedback(NACK, last_good_ltr_slot)` を返送する。
- サーバーは巨大なフル I フレーム（通常フレームの 5〜10 倍で WAN を詰まらせる原因）を打たず、**`last_good_ltr_slot` からの差分フレーム**として次フレームをエンコードし、帯域を跳ね上げずに 1 RTT で画面破綻を完全解消する。

---

## 5. キュー遅延ゼロ指向の輻輳制御 & QoS スケジューラ

### 5.1 OWD Gradient（片道遅延勾配）検知
- クライアントは映像フレームごとに最初に届いた認証済みパケットから相対片道遅延の変化量を算出する（時刻同期不要）：
  $$\Delta \text{owd}_i = (r_i - r_{i-1}) - (s_i - s_{i-1})$$
- フィルタリングした推定キュー滞留時間（Queuing Delay）を `Feedback` でサーバーへ送る（50 ms ごと、または NACK 送信時）：
  - `queuing_delay < 5 ms` かつロス・NACK なしが 4 回連続 → ビットレートを緩やかに引き上げ（最大上限まで）。
  - `queuing_delay > 15 ms` が 3 回連続 → ビットレートを 20% 削減。
  - 回復不能ロス発生 → 即座にビットレート削減 + FEC パリティ率引き上げ。

### 5.2 非ビジーループ Packet Pacing & 厳格な QoS 優先度
1 フレーム `N` パケットを一気に `sendto` するとルータ/Wi-Fi のキューでバースト落ちするため、送信スケジューラは以下の優先度でペーシング送出する：

1. **Tier 0 (Pacing 完全バイパス・即時送出)**: `Input`, `Cursor`, `Feedback`, `Handshake`, `Audio`
2. **Tier 1 (マイクロ秒ペーシング)**: `Video` — FEC 込みのパケット数を N とし、1 回につき `clamp(ceil(N/4), 8, 16)` パケットまで送信。バースト間のみ高分解能タイマーで 500 µs 待機。
3. **Tier 2 (中優先)**: `Control`, `UsbStream` (Interrupt / Isochronous URB)
4. **Tier 3 (余剰帯域のみ)**: `UsbStream` (Bulk URB) — 推定空き帯域内に厳密にトークンバケット制限し、USB 大容量転送中でも映像・入力のレイテンシを 1ms も悪化させない。

---

## 6. 入力・カーソル冗長送信（再送待ち 0ms）

- **マウス移動 (`Input`)**: クライアントの高頻度ポーリングを 250〜500Hz（2〜4ms）でデルタ統合し、直近 3 回分の相対/絶対イベントを 1 パケット（~32B）に同封。1 パケット落ちても次パケットで即補完。
- **キー / マウスボタン (`Input`)**: ScanCode ベース（OS 間の配列ズレ防止）。直近 4 イベントのリング履歴を毎パケットに冗長同封し、ACK されるまで短周期（5ms）で再送して取りこぼしを物理的にゼロにする。

---

## 7. オプションの NAT 越え（ランデブー + UDP Hole Punching）

- **第一経路（ランデブー不要）**: LAN 直結 または Tailscale / WireGuard IP 指定で即 `Noise_IK` 接続。
- **オプション経路（ポート開放・VPN なし直接 WAN）**:
  - 同じコードベースから生成する極小バイナリ `quickremote-rendezvous` を任意の VPS 等に配置可能。
  - サーバーが公開鍵署名付きで自身の外部 `IP:Port` を登録 → クライアント接続時に互いの外部 `IP:Port` を交換 → 双方同時に `NatPunch` パケットを送出して NAT に穴を開け、以降は **完全直接 P2P（映像・入力は一切ランデブーを経由しない）**。


### 音声の冗長送信

クライアントは `set_audio.arg1` の bit 0 で対応を通知する。未通知の場合は従来どおり 8 バイトの `AudioHeader` に Opus 1 フレームを続ける。ヘッダーの flags は bit 0 が Opus、bit 1 が現フレームのリセット、bit 2 が前フレーム同梱、bit 3 が前フレームのリセットを表す。bit 2 が立っている場合は現フレーム、直前のフレーム（seq−1）、現フレーム長（u16 LE）の順に格納する。各 Opus フレームは 1〜512 バイト。リセット境界をまたぐ同梱は行わない。
