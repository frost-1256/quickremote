# Local latency audit

All measurements used the local Intel client. The znver3 target selects the Windows host instruction set for a Linux benchmark. It does not measure a Ryzen processor. Values are individual runs and include scheduler and clock variation.

| Benchmark | Before | After |
|---|---:|---:|
| Native K16 P4 encode, 1168 B per shard | 1.66 µs, 45.11 GB/s | 1.07 µs, 69.73 GB/s |
| Native four-loss recovery | 2.85 µs | 2.39 µs |
| znver3 encode | 30.73 µs, 2.43 GB/s | 2.59 µs, 28.82 GB/s |
| znver3 four-loss recovery | 31.90 µs | 3.73 µs |
| SessionCipher seal + open | 293.7 ns | 295.0 ns |
| Native handshake | 570.9 µs | 492.1 µs |
| Raw AEGIS encrypt + decrypt | 296.9 ns | 289.5 ns |
| SPSC push + pop | 1.14 ns | 1.43 ns |
| NV12 P average [min, max] µs | 1253.4 [681, 2728] | 1239.1 [658, 2914] |
| XYUV P average [min, max] µs | 1241.2 [1094, 2215] | 1196.2 [1050, 2033] |

Native and znver3 tests passed, as did baseline CPU tests (10/10). Both builds succeeded. Both VA samples decoded 60/60 before and after with VPP disabled. A local UDP loopback harness checked 16 ordered datagrams, reply routing, truncation and an empty socket. The Windows binary contains YMM VPSHUFB. No remote host was contacted. Decode timing includes parsing and synchronization. Small changes in these timings do not establish an end-to-end gain.

## Changes and limits

- src/proto/fec.zig lines 101–137 and 229–253 use lane-duplicated AVX2 nibble tables and four GFNI rows across two vectors. Full parity sums can safely overwrite overlapping tails. Tests at 437 compare polynomial multiplication, unaligned buffers and remainder rows. Production shards are 1124 B.
- src/server/main.zig lines 386 and 489–515 borrow complete interior shards until bitstream unlock. Scratch falls by 105656 bytes. Lines 523–578 include send time in the eight-packet pacing interval. A 112-packet frame still incurs 13 intervals, nominally 3.25 ms, plus timer overshoot. src/server/win_capture_nvenc.c line 69 prevents QPC multiplication overflow after about 10.7 days at 10 MHz.
- src/client/main.zig lines 164–230 remove the 2 MiB assembly allocation and full-frame copy, check dimensions and permit only a short final unprotected packet. A newer frame still evicts an incomplete older one. Reordering across frame boundaries can therefore request a needless IDR. Server lines 479–485 leave frames above 96 data shards unprotected and discard frames above 255. Large scene changes need protocol-level multi-block FEC and loss tests.
- src/client/wl_presenter.c lines 509–535 batch up to 16 datagrams without waiting. The client selects the reply endpoint only after packet processing succeeds. GRO would require splitting coalesced datagrams before opening each packet. Windows USO needs per-path tests for segmentation, fallback and burst loss across Tailscale. The current sendto path at server C line 823 remains one syscall per packet.
- src/client/va_hevc_dec.c lines 913–948 and 1359–1378 scan candidate prefix bytes with AVX2 and resolve slice zero's reference indices in place. Header-only emulation prevention stays scalar. Excess slices are rejected. Lines 1250 and 1508 exclude compositor-owned slots and preserve VA completion before DMA-BUF handoff. src/client/wl_presenter.c lines 396–423 and client main lines 397–410 and 464–473 use the outer poll result, deadline-based waits and wl_buffer.release. At five busy slots only the newest pending frame is retained. Live niri backpressure, XYUV modifier import, range and matrix interpretation remain untested. VUI alone cannot guarantee compositor color conversion.
- Server C lines 538–590 retain the registered D3D11 texture, one copy, ARGB input and completion event. CUDA conversion would require ownership transitions, a kernel reading 7.056 MB BGRA and writing at least 2.646 MB NV12 or 5.292 MB YUV444 per frame before pitch padding. Driver-internal conversion cost is unknown. Whole-frame locking and FEC prevent earlier slice delivery. Compare direct input against CUDA with GPU timestamps, engine utilization and input-to-display percentiles on the RTX 3080 before changing defaults. Both event waits at 583 and 645 still ignore timeout status before blocking lock. No CUDA, USO, explicit fence or multi-slice latency win is claimed.

## Round 2

Local NixOS measurements with Zig 0.17.1 and iHD. The requested command succeeded before and after. The separate ReleaseFast GUI build passed. No remote host was contacted.

```sh
nix develop --command sh -c 'zig build test && zig build client -Doptimize=ReleaseFast && zig build server -Doptimize=ReleaseFast && zig build bench -Doptimize=ReleaseFast'
nix develop --command sh -c 'cc -O3 src/bench/audio.c $(pkg-config --cflags --libs libpipewire-0.3 opus) -lm -o /tmp/qr-audio && taskset -c 0 /tmp/qr-audio'
```

| Measurement | Before | After |
|---|---:|---:|
| Mean timer overshoot, 200 paired 1–2000 µs deadlines | 580.5 µs | 67.8 µs |
| Opus push + decode, median of 5 × 20,000 frames on CPU 0 | 8778.5 ns | 8731.0 ns |
| Idle playout, median of 5 × 200,000 calls | 10.5 ns | 8.3 ns |
| NV12 P average [min, max], µs | 1224.5 [677, 3075] | 1227.9 [626, 2714] |
| XYUV P average [min, max], µs | 1204.7 [1097, 2358] | 1195.7 [1073, 1798] |
| Handshake, µs | 545.6 | 291.8 |
| SessionCipher seal + open, ns | 295.3 | 177.2 |
| Raw AEGIS encrypt + decrypt, ns | 291.1 | 180.5 |
| RS 16+4 encode, µs (GB/s) | 1.07 (69.71) | 0.36 (205.15) |
| Four-loss recovery, µs | 2.42 | 1.59 |
| SPSC push + pop, ns | 1.48 | 0.93 |

The protocol code was unchanged. The standalone rerun gave 558.6 µs handshake, 291.5 ns SessionCipher, 297.9 ns raw AEGIS, 1.07 µs encode (69.68 GB/s), 2.43 µs recovery and 1.43 ns SPSC. The unpinned results vary considerably. No crypto or FEC improvement is attributed to this pass.

### Where the time goes

Both 1680×1050 samples decoded 60/60 before and after with VPP off. In the updated unpaced benchmark, NV12 parse and submission averaged 140.1 µs and sync 1087.9 µs. XYUV averaged 148.9 and 1046.8 µs. First frame setup took 15.076 and 16.882 ms respectively. The headless average includes that setup. A short static-desktop run can therefore report several milliseconds more than steady P-frame decode.

A local C harness called the same decoder with absolute monotonic deadlines between access units. Values below are P-frame average / time inside vaSyncSurface, in µs.

| Sample | 60 fps | 15 fps | 5 fps |
|---|---:|---:|---:|
| NV12 | 1385.5 / 1226.5 | 2045.4 / 1790.7 | 2323.9 / 1731.3 |
| XYUV | 2079.1 / 1928.6 | 3684.1 / 3094.6 | 3728.4 / 3108.0 |

At 5 fps XYUV peaked at 4839 µs. The reported sustained 4–7 ms average did not reproduce. The cadence dependence is consistent with wake-up costs, though these measurements cannot isolate driver, scheduling and GPU clocks. Preserve completion before DMA-BUF handoff. Polling surface status would add wakeups and still need safe ownership synchronization. See src/client/va_hevc_dec.c:1508 and src/client/main.zig:174,778 for the new split timings.

### Changes and validation limits

- src/client/main.zig:591,661,686–700,792 and src/client/wl_presenter.c:1313 use ppoll with microsecond deadlines, flush both absolute and relative motion when due, service verified audio before video within each recvmmsg batch and return to input/USB after a batch producing a frame. The timer measurement compares rounded poll against ppoll on an empty fd set, so it excludes real device and network delays. Audio no longer feeds the video delay estimator. A packet arriving during a synchronous decode still waits for it.
- src/client/pw_audio.c:59–95,197–214,337–355 replaces the callback mutex with a bounded SPSC handoff. The consumer owns reorder state and snapshots at most 32 arrivals. Full queues discard new arrivals. Full 240-frame blocks decode into mapped output, and unspecified requests default to one block. The extra preallocated queue costs about 16 KiB. The device-free test covers wrap, reorder, loss, idle, overflow and catch-up reset. Identical baseline and updated PCM checksums were −4.22572158. The useful gain is removal of priority inversion. Decode CPU time was effectively unchanged.
- The restricted-low-delay encoder generated **0/64** packets with Opus LBRR despite the requested in-band FEC. Expect PLC on isolated losses. Retain two-frame priming until real arrival jitter and underruns have been measured. No guarantee of click-free playback follows from these synthetic tests.
- src/server/win_audio_wasapi.c:121–179,243–280,377–389 and src/server/main.zig:602–660 use event-driven capture with timer fallback, log the default endpoint period, suspend capture while inactive and clear stale data across sessions. The 20 ms buffer duration does not establish the device period. No shared engine period change was forced. A circular FIFO replaces per-frame copying and compaction, with a bulk stereo float path and early silence threshold exit. For a 480-frame input packet, this removes 5760 bytes of copies across two encoder calls. An extracted Linux harness verified 10,000 variable-size writes, wrap and silence. Windows event timing, endpoint changes, MMCSS behavior and actual idle CPU need host validation.
- src/client/wl_presenter.c:812,1021–1023 waits for HUD buffer release by skipping a draw if both buffers are busy. The existing raster loop averaged 5.535 µs per draw over 5000 iterations excluding compositor work. Keep 2 Hz updates and immediate video commits. No GPU workload was added. Live display, audio glitches, USB devices and compositor GPU usage were not measured.
- Retain the existing server receive batching and 12-packet pacing. No local WAN evidence justified changing DSCP, shared socket priority or Windows segmentation behavior. GUI, USB implementations and key loading were left intact.

## Round 3 — gameplay rendering and input

### Findings and changes

- Live Wayland could commit a DMA-BUF before VA completion without an explicit fence. `src/client/main.zig` now restricts optional async decode to headless runs. `va_hevc_dec.c` checks completion and export, resets references on IDR and requires IDR after decode failure. Wayland and DRM caches distinguish pool generations across format changes and protect buffers still in use. Fullscreen presentation requests vsync. Synchronous VA completion can still delay input during a decode.
- `src/proto/assembler.zig` now validates block layout, lengths and flags before advancing completion. A ready P-frame waits behind an incomplete predecessor in the two-slot window. The client rejects gaps and rate-limits recovery requests. Eight preallocated blocks allow 863,228 HEVC bytes per frame. Update both endpoints for frames exceeding the old four-block limit. Larger frames still require IDR recovery.
- `src/server/win_capture_nvenc.c` could unmap and reuse the staging texture after a completion timeout. Keep late work mapped until completion and guard reconfiguration and uncaptured textures. The ordinary completed path can reuse one texture. A permanently stalled driver still requires restart. The checked-in starting rate was already 10 Mbps. The three-frame VBV and P QP ceiling of 34 trade possible bitrate bursts for motion quality. Locked gameplay skips desktop refinement.
- Competing cursor observations could churn pointer constraints. `src/server/main.zig` now publishes one debounced state with 12 ms entry and 80 ms exit. The client tracks actual lock callbacks, discards stale motion and cursor updates, coalesces adjacent fractional motion without crossing button edges and guards cursor SHM reuse. Ctrl+Alt+R pins the selected mode and Ctrl+Alt+G restores automatic behavior. Relative packets can repeat one recent delta with sequence deduplication. Windows move coalescing is disabled for relative injection. OS acceleration remains possible.
- `wl_presenter.c` drains queued callbacks before polling and pairs prepared reads with read or cancel, handling flush backpressure. The client revisits input after a video frame or 32 packets and retains unread datagrams. Relative and absolute send intervals fell from 2/4 ms to 1/2 ms. These are scheduling targets. `src/proto/congestion.zig` ignores reordered timestamps, rebases after idle and requires three delay samples above 15 ms before cutting rate. Loss still triggers immediate backoff.

### Local verification

- The requested Nix chain passed for tests and ReleaseFast client, GUI and Windows server builds. Direct ReleaseSafe protocol tests passed 19/19, including eight-block reverse delivery, malformed lengths, predecessor ordering, sequence wrap, motion loss, lock flicker and congestion.
- `src/bench/wayland_input.c` passed socketpair read, cancel, queued callback and 4,096 fractional motion checks with a button edge. A temporary iHD harness passed missing-reference rejection, IDR recovery, held-slot avoidance and NV12 → XYUV → NV12 pool changes.
- Synchronized 1680×1050 decode completed 60/60 frames per sample. NV12 P-frames averaged 1,233.6 µs including 1,045.5 µs sync. XYUV averaged 1,240.4 µs including 1,078.8 µs sync. These headless results exclude presentation and WAN latency.
- No Windows deployment or live game run. Verify NVENC timeout recovery, burst loss, lock transitions, raw mouse feel, niri frame pacing and CPU/GPU usage on the actual endpoints. Local checks cannot establish glitch-free gameplay.

## Round 4 — Wi-Fi bursts, audio recovery and decoder overlap

### Audio

- The 5 ms low-delay encoder again produced 0/64 LBRR packets. The previous client advanced playout during an empty queue, cleared state on any reset and skipped directly to a short backlog above 30 ms. `src/server/main.zig` now appends the previous encoded packet and its reset flag when the client advertises support via `set_audio.arg1`. Legacy clients retain single-frame packets. No extra capture wait is needed. The copy adds about 163 kbps at 160 kbps Opus, including the two-byte length. It can recover a loss only if the next datagram arrives before playout.
- `win_audio_wasapi.c` retains paired event capture and the 200 ms silence tail. A reported capture discontinuity clears partial PCM and resampler state. Redundancy never crosses a reset. `pw_audio.c` rejects late and duplicate resets, holds sequence during starvation and tracks peak arrival gaps in 5 ms playout ticks. Its target starts at 15 ms, rises to at most 70 ms and decays by 5 ms per clean second. It removes at most one excess frame per 100 ms while decoding through it. A 96-sample bridge smooths transitions. The bounded incoming queue now holds 64 entries including redundant copies.
- The device-free `src/bench/audio.c` run used real libopus and paired wakes. All 2,000 PCM blocks matched the lossless reference byte-for-byte with 118 isolated datagrams dropped, including the first reset. On a 30 s, 0.3-amplitude 440 Hz stereo tone with 289/5,992 deterministic random drops and recurring 40 ms delivery stalls, the maximum adjacent same-channel PCM step fell from **0.151708 to 0.018451**. Zero steps exceeded the 0.04 test threshold after the change. Peak target was 50 ms, with 12 concealed blocks and eight idle blocks including startup. This test cannot rule out audible gaps in arbitrary content. Push plus decode measured 9,187.2 → 9,664.6 ns per 5 ms block. Idle measured 13.6 → 11.9 ns.

### Video and transport

- Reported host pacing was 4.7–6.6 ms with four-packet bursts and 0.13 ms unpaced, with unpaced bitrate falling to 4–9 Mbps. The new sender limits bursts to 8–16 packets, carrying the count across FEC blocks. For 30–50 packets it requests three 500 µs timer waits, 1.5 ms total before send and scheduling costs. Larger frames can take longer. At 81 Mbps even 45 KB needs at least 4.44 ms to serialize. These waits cannot guarantee an empty AP queue or sub-2 ms delivery. A synthetic 120-frame, 60 Hz trace with 40 packets per frame, four chunks and 115 µs serialization per packet reduced false peak OWD from 2,974 to 0 µs by sampling the first authenticated arrival per new frame.
- `src/client/main.zig` runs one nonblocking Wayland input pass after VA submission and can prefetch one 16-packet batch when no suffix remains. Audio is authenticated and queued immediately. `va_hevc_dec.c` retains completion before surface handoff. The iHD harness counted 186 callbacks through NV12 → XYUV → NV12 with DPB recovery, held slots and sync checks passing. The Wayland socketpair harness passed. No new worker, spin loop, rendering pass or hot-path allocation was added.
- Reported host encode time of 2.2–2.6 ms includes map, submit, hardware event wait, bitstream lock and unmap. Multipass is explicitly disabled. P1, ARGB, single-reference, no lookahead/B-frames and IDR parameter sets remain. Overwriting the single mapped input or unlocking live bitstream storage early would be unsafe. Peer snapshots use short locks outside Winsock send calls. Driver and socket contention require Windows tracing.
- The requested Nix test, ReleaseFast client, GUI, server and benchmark chain passed. Direct ReleaseSafe tests passed 21/21. Baseline → final single-run results were 522.9 → 561.9 µs handshake, 296.6 → 294.2 ns session seal/open, 295.0 → 295.6 ns raw AEAD, 1.07 → 1.08 µs FEC encode, 2.41 → 2.44 µs recovery and 1.49 → 1.21 ns ring push/pop. These unchanged kernels show run variation. Live Windows pacing, Wi-Fi loss, audible quality, input timing and hardware utilization remain unmeasured after the changes.

## Round 5

Offline at `7ce1393`, Core Ultra 5 228V, Arc 130V, xe/iHD. Media GT minimum and RP0 already read 1200 MHz. No clock changes, stress injection, Windows access or live presentation. Ranked gains are estimates. Paths start at `src/`.

### Priorities

| Rank | Bottleneck and evidence | Expected opportunity | Risk / live Windows test |
|---|---|---|---|
| 1 | **Static freeze reproduced.** Complete frame 1, partial 2 and complete P-frame 3 produced no drop signal or ready frame after 1. Without more video there is no eviction to trigger recovery. The 400 ms retry requires `need_idr`. `proto/assembler.zig:143–157,204–223`, `client/main.zig:1104–1121,1247–1253`. | Set a 1–2 frame deadline plus RTT and encode to bound an indefinite wait. A wholly unseen final frame needs sender feedback. | Medium, tune reorder tolerance / yes |
| 2 | **Slow encodes trigger larger Wi-Fi bursts.** At 4.5 ms encode the pacing budget falls to 400 µs, at 6 ms it goes to zero. IDR pacing also stops once its budget expires. USO errors can fall through to a partial send whose count is ignored. See `server/main.zig:1189–1208,1283–1295`, `server/win_capture_nvenc.c:1399–1421`. | Bound the final burst and track send failures. At 81 Mbps, 44 × 1,168 B already needs 5.08 ms and a 200,000 B IDR with 32 parity shards needs 24.23 ms before overhead. Avoiding one recovery can save tens of ms. | Medium, throughput tradeoff / yes |
| 3 | **Fence pressure.** The cap follows decode, allowing a fourth submission, then eviction of an unsignaled fence and its busy bit. Only the head wakes poll. Pending output can commit just before newer ready output. `client/main.zig:797–839,956–1015,1124–1145,1179–1205`. Explicit sync signals acquire on import failure and ignores transfer failure. Poll accepts any event as success. See `client/wl_presenter.c:1300,1420–1435,1556–1561`. | Gate **before** submission, keep ownership through completion, select newest ready output once and fail closed on fence errors. Each stale 60 Hz frame avoided is up to 16.7 ms. Preserve reference decoding. | High / local compositor first |
| 4 | **Input cadence dominates dispatch.** Four-sample redundancy only helps with subsequent motion within 32 ms and ends at a discrete edge. The 64-bit dedup window accepts late additive deltas. See `client/main.zig:342–367,513–516,958–961`, `proto/input.zig:22–37`. | A/B 2 ms against 4 ms on clean links. Uniform arrival gives 1 ms mean and nearly 2 ms p99 potential improvement, with extra Wi-Fi TX. | Low / yes |
| 5 | **Optional RGB conversion.** Shadow Boost still requests VPP in ULL. See `client/main.zig:847–850`, `client/va_hevc_dec.c:1639–1714`. | Direct output saved 0.99 ms NV12 and 0.95 ms XYUV median versus level 1 locally. Check whether native-size RGB enables direct scanout before choosing. | Low / no |
| 6 | **Serialized capture and TX.** DXGI copy/flush, map, encode event, lock and unmap precede FEC and transmission. Borrowed bitstream storage stays locked across sleeps. See `server/win_capture_nvenc.c:903–967`, `server/main.zig:1159–1164,1222–1249,1272–1298`. | A bounded owned TX buffer can overlap at most the remaining TX time with the **next** capture, nominally 0–2.2 ms standard or 0–0.8 ms ULL for P-frames. Little benefit if the next refresh has not arrived. A queued frame costs 16.7 ms. Instrument first. | High / yes |

### Local measurements

CPU 0, AVX2 C instrumentation, 1680×1050 at 60 Hz, 177 warm P-frames per row. Median / nearest-rank p99 in **µs** from Annex-B split to exported-fence `ppoll` wake, one picture at a time.

| Source → output | Through export | Fence wait | Completion |
|---|---:|---:|---:|
| 420 → NV12 | 87.87 / 178.90 | 706.97 / 1172.06 | 797.44 / 1250.04 |
| 420 → XRGB, boost 1 | 159.09 / 258.75 | 1612.03 / 2226.07 | 1784.11 / 2477.82 |
| 444 → XYUV | 117.45 / 232.23 | 1157.47 / 1483.33 | 1273.03 / 1544.67 |
| 444 → XRGB, boost 1 | 173.95 / 418.13 | 2023.20 / 2448.04 | 2222.45 / 2633.75 |

- Direct NV12 medians were 3.18 µs split, 2.16 slice parse, 5.20 buffer creation, 1.18 begin, 1.40 render, 0.54 destruction, 65.05 end and 0.64 export (`client/va_hevc_dec.c:1348,1410,1598–1629,1724`). All 2,596 P-frames were VA-ready after fence wake. Unpaced 420/444 completion medians were 621/1058 µs direct, 1493/1951 µs boost 2 and 1750/2195 µs scaled 1920×1200 XRGB without boost, 236 frames per case. Buffer pooling alone has little upside.
- Local socketpair tests, 10,000 turns, median/p99 µs. Empty Wayland prepare/poll/cancel took 0.190/0.247, 16 synthetic relative callbacks plus dequeue 0.078/0.099, cached viewport/attach/damage/commit/flush 0.632/0.823, and 16 × 1,168 B datagram `recvmmsg` 3.783/4.922. This excludes compositor, syncobj and IP processing (`client/wl_presenter.c:1191–1211,1400–1435,1487–1507`). Audio goes first within each 16-packet batch. Cursor follows wire order. At depth ≥3 the post-packet break can reduce backlog drain to one packet per loop. Successful fence export bypasses the synchronous service callback (`client/main.zig:538–569,1022–1035,1179`, `client/va_hevc_dec.c:1724–1735`).
- Both memory-lock attempts returned ENOMEM after VA initialization under an 8 MiB limit. The client ignores failure before allocating audio and assembly buffers (`client/main.zig:858–885`, `client/wl_presenter.c:1571–1576`). Measure faults and prefault selected hot buffers before considering global pinning.
- Opus push/decode averaged 9.077 µs per 5 ms. All 2,000 isolated-loss blocks matched clean PCM. The 289/5,992 loss plus 40 ms stall run had 12 concealed and eight idle blocks. PCM16 took 0.076/0.100 µs median/p99 but UBSan confirmed a misaligned int16 load at byte offset 9 (`client/pw_audio.c:24–31,171–176`). Use aligned typed storage. Missing PCM falls into Opus PLC. WASAPI drains up to eight frames per turn and its event wait has a 25 ms timeout (`server/main.zig:749–759,806–807`, `server/win_audio_wasapi.c:171–175,351–396`).

### Protocol and Windows cross-checks

- `nix develop -c bash -c 'zig build test && zig build bench -Doptimize=ReleaseFast'` passed, plus 21/21 direct ReleaseSafe tests. Session seal/open measured 295.9 ns versus 290.4 ns in place (`proto/crypto.zig:141–182,244–281`). GFNI K16/P4 encode/recover measured 1.07/2.36 µs. The 0.12 ns plaintext loop only consumes one byte (`bench/main.zig:103–119`). With real 1,124-byte shards, local K36/P8 assembly averaged 1.093/5.404/15.838 µs for 0/1/8 lost, K96/P16 averaged 3.633/30.484/139.038 µs for 0/1/16 lost. Optimize the full matrix solve only after observing large recovery bursts (`proto/fec.zig:466–570`, `proto/assembler.zig:177–200`).
- A constant +40 ms step at 60 Hz read 40 ms at 15 s, 5 ms at 20 s and zero at 21 s as both minimum buckets aged out. Five accepted ULL NACKs reduced the controller target from 9 to 2.136 Mbps despite the delay cooldown. Feedback substitutes 50‰ loss and a burst of two on NACK, zero otherwise. Separate recovery requests from measured loss, and compare requested versus applied rate given the 1 Mbps minimum reconfigure delta (`proto/congestion.zig:55–76,130–138`, `client/main.zig:412–413,1109–1110,1253`, `server/main.zig:523–542,1009–1018`).
- A temporary Windows ReleaseFast `znver3` build showed eight YMM shuffles per 32-byte four-row iteration without inner-loop stack spills (`proto/fec.zig:284–338`). It also emitted YMM VAES instructions. Verify actual CPU feature support before selecting that target over the default x86_64_v3 (`build.zig:227–243`). Compiler offsets in the 432-byte, 8-aligned session were 0 last RX, 240 peer, 358 connected, 363 lock state and 364 force-IDR. The last three may share a line. Peer writes occur on migration, and per-packet RX time is separate. Padding is low priority (`server/main.zig:194–229,457–463,999`).
- The 25 ms select wakes on traffic and batches up to 32 packets. Lock detection runs at most every 4 ms, cursor queries on change or every 100 ms (`server/main.zig:326–337,630–646`). Trace SendInput and timer overshoot on Windows. Timer waits allow 50 ms with rounded Sleep fallback. NVENC waits up to 200 ms, then late work drains in 50 ms attempts. Display recovery can take seconds and injects a real one-pixel move (`server/win_capture_nvenc.c:326–335,808,948,1046–1095`, `server/main.zig:1032–1076`).

## Round 6

Local Linux replay against `edece8b`. No live host or device measurements.

- With 600 samples at 50 ms send intervals, repeating 10, 250, 202, 154, 106 and 58 ms OWD, the controller went from nine cuts ending at 1 Mbps to zero cuts ending at the 20 Mbps starting ceiling. Two 300 ms buckets track spread and recent minima. Four consecutive rising samples can bypass filtering. A subsequent 10 ms/sample ramp triggered backoff and a standing 90 ms queue still measured above 80 ms after 30 s. These are synthetic controller samples, not throughput estimates.
- Feedback now counts missing advertised data shards at FEC completion or retirement. The two-block test recovered four isolated losses out of 125 data shards (32‰, longest run one), previously reported as zero without a NACK. Entirely unseen blocks and optional parity are excluded. Clean stall limits remain 85/180 ms, rising to 275 ms at 240 ms spread with a 320 ms cap.
- The receive loop drains references before presenting the newest ready picture, bounded by the receive budget and GPU fences. A 15-picture assembler replay yielded IDs 1–15 in order with zero drops. Actual compositor timing remains unmeasured. Six relative deltas now expire individually at 250 ms instead of clearing history after a 60 ms pause.
- A one-byte unprotected tail uses 1 instead of 1,124 payload bytes, saving 1,123 bytes. In-place encrypted and plaintext round trips preserved exact lengths. Full shards still batch separately from the short datagram.
- The device-free UBSan Opus test alternated 10 and 250 ms FIFO delay every 500 ms for 30 s. Resets fell from 30 to zero, idle 5 ms blocks from 1,096 to 50, and maximum adjacent stereo-channel step from 0.018523 to 0.018451. Peak target rose from 15 to 245 ms. The clean target stays 15 ms, with a 260 ms cap and 320 ms idle reset. All 2,000 isolated-loss PCM blocks matched. The 40 ms stall test retained 12 concealed and eight idle blocks.
- Local verification passed all 27 Zig tests, ReleaseFast client and GUI builds, the ReleaseFast znver3 Windows server cross-build, and the standalone audio benchmark with `-fsanitize=undefined -fno-sanitize-recover=undefined`.

## Round 7

Local Linux comparison against `5bada3b`. Timings cover CPU work and local sockets. Windows execution, scanout and glass-to-glass latency remain unmeasured. Paths below are relative to `src/`.

**Recovery fix.** The host split 17–48-shard recovery IDRs into two or three blocks, but the receiver required the normal single block even after successful recovery. Replaying every affected size with alternating 50% loss, including the length prefix, delivered **0/32 → 32/32 byte-exact frames**. Both ends now share block sizing. Compact layouts require an IDR, balanced blocks and one parity shard per data shard in each block. Tests reject compact P-frames and insufficient advertised parity (`server/main.zig:1214–1221`, `proto/assembler.zig:12–20,341–359,643–712`).

**FEC.** Solving only erased columns cuts coefficient storage from 18,432 to 1,536 bytes. The clean path already bypasses recovery and borrows single-block storage (`proto/fec.zig:466–537,629`, `proto/assembler.zig:220–242,359–361`). Median of three CPU-pinned runs of 2,000 frames, 1,124-byte shards, in µs/frame follows.

| Data + parity | No loss | One missing | All parity needed |
|---|---:|---:|---:|
| 16 + 4 | 0.316 → 0.290 | 1.179 → 0.559 | 2.381 → 1.473 |
| 36 + 8 | 1.128 → 1.077 | 5.331 → 1.958 | 14.929 → 6.908 |
| 96 + 16 | 3.667 → 3.472 | 27.550 → 5.596 | 135.203 → 38.453 |

- **GUI** (`gui/main.zig:440–444,473,495,573,772–784`). The old connected GUI used 0.31 CPU seconds in 60 seconds. Its child waiter used zero ticks. Removing the permanent loading spinner restored Disconnect and reduced animation requests from 600 to zero in 600 forced nanoui test frames. An offline click reached the stub handler. Main-thread callbacks now redraw on state changes.
- **Wayland** (`client/wl_presenter.c:1401–1424`). Caching viewport dimensions saved two requests per unchanged commit. Over 10,000 socketpair presents, traffic fell 92 → 52 bytes and median/p99 CPU-side time fell 667/888 → 505/664 ns. Scaled → native → scaled transitions each resent both settings.
- **Host TX** (`server/main.zig:340,654,1289–1295,1330,1368–1375`). For a 40,000-byte P-frame with 20% parity and eight-packet bursts, video timestamp reads fall 44 → 6 and cleared bytes 2,248 → 460. The receiver samples first arrival per frame (`client/main.zig:1151–1155`). Staging matched byte-for-byte through two shards and around all eight block boundaries. Disconnected RX without active USB now schedules 10 instead of 40 timeout wakes/s and skips stale cursor queries. These are operation counts. Incoming UDP still wakes select immediately.
- **Audio** (`server/win_audio_wasapi.c:333–376,445,463`). Extracted AVX2 routines on Lunar Lake scanned silent 5 ms frames in 160.76 → 23.10 ns and packed PCM16 in 406.39 → 48.92 ns. First-sample detection took 0.43 → 0.54 ns. All 2.4 million finite samples matched. NaNs map to silence. Client PCM already took 63/92 ns median/p99 over 20,000 blocks (`client/pw_audio.c:173–181`).

The stock ReleaseFast benchmark measured K16/P4 encode at 1.07 → 1.07 µs and four-loss recovery at 2.35 → 1.48 µs. In-place AEGIS seal/open measured 291.1 → 292.0 ns. Plaintext's 0.11 ns in both builds reflects compiler elimination. Disassembly showed native GFNI/VAES, znver3 AVX2 shuffles and a branchless 12-byte video-header round trip (`proto/crypto.zig:141,244`, `proto/wire.zig:122`). Retained the Round 5 decoder path, authoritative cursor sampling and fresh release-fence checks before surface reuse (`client/va_hevc_dec.c:1598–1611`, `server/win_capture_nvenc.c:718–730`, `client/wl_presenter.c:1317–1326`).

**Verification.** The full local test, benchmark, ReleaseFast client/GUI and znver3 Windows cross-build chain passed. ReleaseSafe passed 30/30 protocol tests. Baseline and x86-64-v3 each passed 5/5 FEC tests. Standalone UBSan audio passed with 2,000 exact isolated-loss blocks and zero resets across 10–250 ms swings. The Wayland input harness passed with the existing ignored-write warning in GPU boost restoration.
