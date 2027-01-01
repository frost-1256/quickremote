const std = @import("std");
const proto = @import("proto");
const c = @import("c_client");

// Matching Phase 1/2 dev keys
const DEV_SERVER_SEED: [32]u8 = @splat(0x11);
const DEV_CLIENT_SEED: [32]u8 = @splat(0x33);

const MAX_SHARDS_PER_FRAME: usize = 256;
const SHARD_PAYLOAD_BYTES: usize = 1124;

const CliConfig = struct {
    host: [:0]const u8 = "127.0.0.1",
    port: u16 = 47990,
    show_help: bool = false,
    fullscreen: bool = false,
    capture: bool = false,
    use_vpp: bool = false,
    vpp_w: u32 = 1920,
    vpp_h: u32 = 1200,
    plaintext_vpn: bool = false,
    decode_bench_path: ?[]const u8 = null,
    headless_frames: u32 = 0,
    keygen_prefix: ?[]const u8 = null,
    key_arg: ?[]const u8 = null,
    server_key_arg: ?[]const u8 = null,
    rendezvous_host: ?[:0]const u8 = null,
    rendezvous_port: u16 = 47991,
    room: ?[]const u8 = null,
    usb_list: bool = false,
    usb_selector: ?[:0]const u8 = null,
    use_drm: bool = false,
    dev_keys: bool = false,
    initial_chroma_444: ?bool = null,
    audio: bool = true,
    audio_pcm: bool = false,
    busy_poll: bool = false,
    gpu_boost: bool = false,
    ultra_low_latency: bool = false,
    shadow_boost: u8 = 0,
    overlay: bool = false,
    sync_decode: bool = false,
    async_headless: bool = false,
};

fn parseArgs(args: []const [:0]const u8) CliConfig {
    var cfg: CliConfig = .{};
    var i: usize = 1;
    while (i < args.len) : (i += 1) {
        const a = args[i];
        if (std.mem.eql(u8, a, "--help") or std.mem.eql(u8, a, "-h")) {
            cfg.show_help = true;
        } else if (std.mem.eql(u8, a, "--fullscreen") or std.mem.eql(u8, a, "-f")) {
            cfg.fullscreen = true;
        } else if (std.mem.eql(u8, a, "--capture") or std.mem.eql(u8, a, "-c")) {
            cfg.capture = true;
        } else if (std.mem.eql(u8, a, "--vpp")) {
            cfg.use_vpp = true;
        } else if (std.mem.eql(u8, a, "--vpp-size") and i + 1 < args.len) {
            i += 1;
            const sz = args[i];
            if (std.mem.indexOfScalar(u8, sz, 'x')) |xi| {
                const w = std.fmt.parseInt(u32, sz[0..xi], 10) catch 0;
                const h = std.fmt.parseInt(u32, sz[xi + 1 ..], 10) catch 0;
                if (w >= 320 and w <= 7680 and h >= 240 and h <= 4320) {
                    cfg.vpp_w = w;
                    cfg.vpp_h = h;
                    cfg.use_vpp = true;
                }
            }
        } else if (std.mem.eql(u8, a, "--drm")) {
            cfg.use_drm = true;
        } else if (std.mem.eql(u8, a, "--dev-keys")) {
            cfg.dev_keys = true;
        } else if (std.mem.eql(u8, a, "--420")) {
            cfg.initial_chroma_444 = false;
        } else if (std.mem.eql(u8, a, "--444")) {
            cfg.initial_chroma_444 = true;
        } else if (std.mem.eql(u8, a, "--no-audio")) {
            cfg.audio = false;
        } else if (std.mem.eql(u8, a, "--audio-pcm")) {
            cfg.audio_pcm = true;
        } else if (std.mem.eql(u8, a, "--busy-poll")) {
            cfg.busy_poll = true;
        } else if (std.mem.eql(u8, a, "--gpu-boost")) {
            cfg.gpu_boost = true;
        } else if (std.mem.eql(u8, a, "--ull") or std.mem.eql(u8, a, "--ultra-low-latency")) {
            cfg.ultra_low_latency = true;
            cfg.initial_chroma_444 = false;
            cfg.busy_poll = true;
        } else if (std.mem.eql(u8, a, "--shadow-boost")) {
            if (i + 1 < args.len and args[i + 1].len == 1 and args[i + 1][0] >= '0' and args[i + 1][0] <= '2') {
                i += 1;
                cfg.shadow_boost = args[i][0] - '0';
            } else {
                cfg.shadow_boost = 1;
            }
        } else if (std.mem.eql(u8, a, "--overlay")) {
            cfg.overlay = true;
        } else if (std.mem.eql(u8, a, "--sync-decode")) {
            cfg.sync_decode = true;
        } else if (std.mem.eql(u8, a, "--async-decode")) {
            cfg.async_headless = true;
        } else if (std.mem.eql(u8, a, "--plaintext-vpn")) {
            cfg.plaintext_vpn = true;
        } else if (std.mem.eql(u8, a, "--usb-list")) {
            cfg.usb_list = true;
        } else if (std.mem.eql(u8, a, "--usb") and i + 1 < args.len) {
            i += 1;
            cfg.usb_selector = args[i];
        } else if (std.mem.eql(u8, a, "--port") and i + 1 < args.len) {
            i += 1;
            cfg.port = std.fmt.parseInt(u16, args[i], 10) catch 47990;
        } else if (std.mem.eql(u8, a, "--decode-bench") and i + 1 < args.len) {
            i += 1;
            cfg.decode_bench_path = args[i];
        } else if (std.mem.eql(u8, a, "--headless-frames") and i + 1 < args.len) {
            i += 1;
            cfg.headless_frames = std.fmt.parseInt(u32, args[i], 10) catch 60;
        } else if (std.mem.eql(u8, a, "--keygen") and i + 1 < args.len) {
            i += 1;
            cfg.keygen_prefix = args[i];
        } else if (std.mem.eql(u8, a, "--key") and i + 1 < args.len) {
            i += 1;
            cfg.key_arg = args[i];
        } else if (std.mem.eql(u8, a, "--server-key") and i + 1 < args.len) {
            i += 1;
            cfg.server_key_arg = args[i];
        } else if (std.mem.eql(u8, a, "--rendezvous") and i + 1 < args.len) {
            i += 1;
            cfg.rendezvous_host = args[i];
        } else if (std.mem.eql(u8, a, "--rendezvous-port") and i + 1 < args.len) {
            i += 1;
            cfg.rendezvous_port = std.fmt.parseInt(u16, args[i], 10) catch 47991;
        } else if (std.mem.eql(u8, a, "--room") and i + 1 < args.len) {
            i += 1;
            cfg.room = args[i];
        } else if (a.len > 0 and a[0] != '-') {
            cfg.host = a;
        }
    }
    return cfg;
}

fn printUsage() void {
    std.debug.print(
        \\QuickRemote Ultra-Low-Latency Linux Client (VA-API + Wayland/DRM + PipeWire)
        \\
        \\Usage: quickremote-client <host-ipv4> [options]
        \\
        \\Options:
        \\  --port <n>            Host UDP port (default: 47990)
        \\  -f, --fullscreen      Start in fullscreen mode
        \\  -c, --capture         Capture pointer/keyboard on enter
        \\  --444 / --420         Initial chroma subsampling (default: host setting)
        \\  --vpp                 Enable VA-API VeBox/SFC HQ hardware scaling
        \\  --vpp-size <WxH>      Target output resolution for --vpp (default: 1920x1200)
        \\  --drm                 Direct DRM/KMS atomic scanout (VT / no compositor)
        \\  --no-audio            Disable PipeWire audio streaming
        \\  --audio-pcm           Request 0-ns uncompressed 48kHz PCM16 audio (LAN)
        \\  --busy-poll           Enable Linux SO_BUSY_POLL (50 us) on UDP socket
        \\  --gpu-boost           Raise Media/Decode GPU min clock while streaming (auto-restores on exit)
        \\  --ull                 Ultra-Low-Latency mode (4:2:0, 9Mbps cap, 25% FEC, <0.8ms pace, direct decode)
        \\  --shadow-boost [1|2]  Hardware VeBox Shadow Boost / High-Contrast for dark games (toggle: Ctrl+Alt+B)
        \\  --overlay             Show performance HUD on startup (toggle: Ctrl+Alt+O)
        \\  --plaintext-vpn       Skip inner AEAD inside an encrypted VPN (e.g. Tailscale)
        \\  --keygen <prefix>     Generate X25519 keypair (<prefix>.key / <prefix>.pub)
        \\  --key <path>          Client private key (default: ~/.config/quickremote/client.key)
        \\  --server-key <path>   Host public key (default: ~/.config/quickremote/server.pub)
        \\  --dev-keys            Use built-in deterministic test keys (testing only)
        \\  --rendezvous <ip>     Optional UDP hole-punching rendezvous server IPv4
        \\  --rendezvous-port <n> Rendezvous UDP port (default: 47991)
        \\  --room <id>           Shared rendezvous room ID
        \\  --usb-list            List local USB devices available for forwarding
        \\  --usb <busid|vid:pid> Forward a local USB device over QoS Tier-3 stream
        \\  -h, --help            Show this help message
        \\
    , .{});
}

fn runDecodeBench(io: std.Io, allocator: std.mem.Allocator, path: []const u8, use_vpp: bool, vpp_w: u32, vpp_h: u32, shadow_boost: u8) !void {
    const file = try std.Io.Dir.cwd().openFile(io, path, .{});
    defer file.close(io);
    const stat = try file.stat(io);
    const data = try allocator.alloc(u8, @intCast(stat.size));
    defer allocator.free(data);
    _ = try file.readPositionalAll(io, data, 0);

    const dec = c.qr_dec_create(use_vpp, vpp_w, vpp_h) orelse return error.DecoderInitFailed;
    defer c.qr_dec_destroy(dec);
    if (shadow_boost > 0) c.qr_dec_set_shadow_boost(dec, shadow_boost);

    var au_starts: std.ArrayList(usize) = .empty;
    defer au_starts.deinit(allocator);

    var i: usize = 0;
    var seen_vcl = false;
    while (i + 5 < data.len) {
        if (data[i] == 0 and data[i + 1] == 0 and data[i + 2] == 0 and data[i + 3] == 1) {
            const nt = (data[i + 4] >> 1) & 0x3F;
            const is_au_head = (nt == 32 or nt == 33 or nt == 34);
            const is_vcl = (nt <= 21);
            if (au_starts.items.len == 0) {
                try au_starts.append(allocator, i);
                seen_vcl = is_vcl;
            } else if (seen_vcl and (is_au_head or is_vcl)) {
                try au_starts.append(allocator, i);
                seen_vcl = is_vcl;
            } else if (is_vcl) {
                seen_vcl = true;
            }
            i += 4;
        } else {
            i += 1;
        }
    }

    var total_dec_us: u64 = 0;
    var total_sync_us: u64 = 0;
    var total_vpp_us: u64 = 0;
    var min_dec_us: u32 = std.math.maxInt(u32);
    var max_dec_us: u32 = 0;
    var ok_frames: u32 = 0;

    for (au_starts.items, 0..) |start, idx| {
        const end = if (idx + 1 < au_starts.items.len) au_starts.items[idx + 1] else data.len;
        var out: c.QrDecodedFrame = undefined;
        if (c.qr_dec_decode_frame(dec, data[start..end].ptr, @intCast(end - start), 0, &out)) {
            if (idx > 0) {
                total_dec_us += out.decode_us;
                total_sync_us += out.sync_us;
                total_vpp_us += out.vpp_us;
                min_dec_us = @min(min_dec_us, out.decode_us);
                max_dec_us = @max(max_dec_us, out.decode_us);
            }
            if (ok_frames == 0 or ok_frames == 1) {
                const fcc = [4]u8{
                    @truncate(out.drm_format & 0xFF),
                    @truncate((out.drm_format >> 8) & 0xFF),
                    @truncate((out.drm_format >> 16) & 0xFF),
                    @truncate((out.drm_format >> 24) & 0xFF),
                };
                std.debug.print("[decode-bench] Frame #{d} OK (poc={d}): {d}x{d} fourcc='{s}' dec={d}us vpp={d}us len={d}B\n", .{
                    ok_frames, out.poc, out.width, out.height, fcc, out.decode_us, out.vpp_us, end - start,
                });
            }
            ok_frames += 1;
        } else {
            std.debug.print("[decode-bench] Frame #{d} FAILED (len={d})\n", .{ idx, end - start });
        }
    }

    if (ok_frames == 0) return error.DecodeFailed;
    const p_frames = if (ok_frames > 1) ok_frames - 1 else 1;
    const avg_dec = @as(f64, @floatFromInt(total_dec_us)) / @as(f64, @floatFromInt(p_frames));
    const avg_sync = @as(f64, @floatFromInt(total_sync_us)) / @as(f64, @floatFromInt(p_frames));
    std.debug.print("[decode-bench] P-frame parse+submit={d:.1} us sync={d:.1} us\n", .{ avg_dec - avg_sync, avg_sync });
    const avg_vpp = @as(f64, @floatFromInt(total_vpp_us)) / @as(f64, @floatFromInt(p_frames));
    std.debug.print("[decode-bench] DONE {d}/{d} frames ({s}): P-frame HW decode avg={d:.1} us (min={d} us, max={d} us), vpp avg={d:.1} us\n", .{
        ok_frames, au_starts.items.len, path, avg_dec, min_dec_us, max_dec_us, avg_vpp,
    });
}

const FecFrameAssembler = proto.assembler.FecFrameAssembler;

fn sendControl(
    udp_fd: c_int,
    cipher: *proto.crypto.SessionCipher,
    tx_buf: []u8,
    cmd: proto.wire.ControlCommand,
    arg0: u8,
    arg1: u32,
) void {
    const ctrl: proto.wire.ControlPayload = .{
        .cmd = cmd,
        .arg0 = arg0,
        .arg1 = arg1,
    };
    const ts: u32 = @truncate(c.qr_posix_now_us());
    for (0..2) |_| {
        const wlen = cipher.sealPacket(tx_buf, .control, 0, ts, std.mem.asBytes(&ctrl)) catch return;
        _ = c.qr_posix_udp_send(udp_fd, tx_buf.ptr, @intCast(wlen));
    }
}

/// Zero-Alloc redundant input sender:
/// - Discrete events (keys, repeats, clicks, wheel) are kept in a 4-event history ring
///   and sent bundled + duplicated so single/double UDP drops never lose a key or add RTT wait!
/// - Pointer motion is sent directly as a single event.
const InputSender = struct {
    discrete_seq: u32 = 1,
    motion_seq: u32 = 1,
    rel_seq: u32 = 1,
    /// 6-deep relative mouse history ring (96 B): recovers up to 5 consecutive Wi-Fi drops
    /// (20-24 ms of continuous loss) with ZERO lost camera movement and ZERO double-delta stutter!
    rel_history: [6]proto.wire.InputEvent = undefined,
    rel_history_len: usize = 0,
    rel_times: [6]u64 = undefined,
    history: [4]proto.wire.InputEvent = undefined,
    history_len: usize = 0,

    fn send(
        self: *InputSender,
        udp_fd: c_int,
        cipher: *proto.crypto.SessionCipher,
        tx_buf: []u8,
        ev: c.QrWlEvent,
    ) void {
        const kind: proto.wire.InputEventKind = switch (ev.type) {
            c.QR_WL_EV_MOUSE_ABS => .mouse_abs,
            c.QR_WL_EV_MOUSE_REL => .mouse_rel,
            c.QR_WL_EV_MOUSE_BUTTON => .mouse_button,
            c.QR_WL_EV_MOUSE_WHEEL => .mouse_wheel,
            c.QR_WL_EV_KEY => if ((ev.flags & 2) != 0) .key_down else .key_up,
            else => return,
        };
        const is_motion = (kind == .mouse_abs or kind == .mouse_rel or kind == .mouse_wheel);
        const seq = if (kind == .mouse_rel) blk: {
            const s = self.rel_seq;
            self.rel_seq +%= 1;
            break :blk s;
        } else if (is_motion) blk: {
            const s = self.motion_seq;
            self.motion_seq +%= 1;
            break :blk s;
        } else blk: {
            const s = self.discrete_seq;
            self.discrete_seq +%= 1;
            break :blk s;
        };
        const ie: proto.wire.InputEvent = .{
            .seq = seq,
            .kind = kind,
            .flags = if (ev.type == c.QR_WL_EV_KEY) (ev.flags & 1) else ev.flags,
            .code = ev.code,
            .x = ev.x,
            .y = ev.y,
        };

        // Relative deltas carry a 6-deep sliding history so up to 5 consecutive Wi-Fi packet
        // drops recover seamlessly with zero lost camera motion.
        // ONLY reset history on switch to desktop mouse_abs — NEVER on WASD/clicks/scroll while aiming!
        if (kind == .mouse_abs) {
            self.rel_history_len = 0;
        }
        if (is_motion) {
            const now = c.qr_posix_now_us();
            var rel_bundle: [6]proto.wire.InputEvent = undefined;
            var payload: []const u8 = std.mem.asBytes(&ie);
            if (kind == .mouse_rel) {
                const skip = proto.input.expiredRelative(self.rel_times[0..self.rel_history_len], now);
                if (skip != 0) {
                    self.rel_history_len -= skip;
                    for (0..self.rel_history_len) |i| {
                        self.rel_history[i] = self.rel_history[i + skip];
                        self.rel_times[i] = self.rel_times[i + skip];
                    }
                }
                self.rel_times[self.rel_history_len] = now;
                self.rel_history[self.rel_history_len] = ie;
                self.rel_history_len += 1;
                for (0..self.rel_history_len) |i| rel_bundle[i] = self.rel_history[i];
                payload = std.mem.sliceAsBytes(rel_bundle[0..self.rel_history_len]);
            }
            const wlen = cipher.sealPacket(tx_buf, .input, 0, @truncate(now), payload) catch return;
            _ = c.qr_posix_udp_send(udp_fd, tx_buf.ptr, @intCast(wlen));
            return;
        }

        // Shift 4-event discrete history ring and push newest event at tail
        if (self.history_len < 4) {
            self.history[self.history_len] = ie;
            self.history_len += 1;
        } else {
            self.history[0] = self.history[1];
            self.history[1] = self.history[2];
            self.history[2] = self.history[3];
            self.history[3] = ie;
        }

        var bundle: [4 * @sizeOf(proto.wire.InputEvent)]u8 = undefined;
        const ev_sz = @sizeOf(proto.wire.InputEvent);
        for (0..self.history_len) |i| {
            @memcpy(bundle[i * ev_sz .. (i + 1) * ev_sz], std.mem.asBytes(&self.history[i]));
        }
        const payload = bundle[0 .. self.history_len * ev_sz];

        // sub_flags = 1: discrete stream (keys/clicks) - transmit twice for 0-RTT WAN loss immunity
        const ts: u32 = @truncate(c.qr_posix_now_us());
        for (0..2) |_| {
            const wlen = cipher.sealPacket(tx_buf, .input, 1, ts, payload) catch return;
            _ = c.qr_posix_udp_send(udp_fd, tx_buf.ptr, @intCast(wlen));
        }
    }
};

fn sendFeedback(
    udp_fd: c_int,
    cipher: *proto.crypto.SessionCipher,
    tx_buf: []u8,
    last_good_fid: u32,
    nack_fid: u32,
    owd_us: i32,
    loss: FecFrameAssembler.Loss,
    echo_ts: u32,
) void {
    const fb: proto.wire.FeedbackPayload = .{
        .last_good_frame_id = last_good_fid,
        .nack_frame_id = nack_fid,
        .queuing_delay_us = owd_us,
        .loss_permille = loss.permille(),
        .max_burst_loss = loss.burst,
        .last_good_ltr_slot = 0,
        .echo_send_ts_us = echo_ts,
        .echo_hold_us = 0,
    };
    const wlen = cipher.sealPacket(tx_buf, .feedback, 0, @truncate(c.qr_posix_now_us()), std.mem.asBytes(&fb)) catch return;
    _ = c.qr_posix_udp_send(udp_fd, tx_buf.ptr, @intCast(wlen));
}

const LiveIo = struct {
    input_tx: InputSender = .{},
    last_mouse_tx_us: u64 = 0,
    pending_mouse: ?c.QrWlEvent = null,
    pending_rel_x: i32 = 0,
    pending_rel_y: i32 = 0,
    pending_wheel_x: i32 = 0,
    pending_wheel_y: i32 = 0,
    current_chroma_444: bool = true,
    packets: [c.QR_RX_BATCH][proto.wire.MAX_UDP_PACKET_BYTES]u8 = undefined,
    info: [c.QR_RX_BATCH]c.QrRxInfo = undefined,
    batch_count: usize = 0,
    batch_pos: usize = 0,
    recv_us: u32 = 0,
    audio_pkts_rx: u32 = 0,
    total_bytes_rx: u64 = 0,
    udp_fd: c_int,
    cipher: *proto.crypto.SessionCipher,
    tx_buf: []u8,
    wl: ?*c.QrWlPresenter,
    drm: ?*c.QrDrmPresenter,
    dec: ?*c.QrVaHevcDecoder = null,
    audio: ?*c.QrPwAudio,
    stopped: bool = false,
    serviced: bool = false,
    mouse_interval_us: u64 = 4_000,

    fn events(self: *LiveIo, now_us: u64) bool {
        const wl = self.wl;
        const drm = self.drm;
        if (wl) |p| {
            if (c.qr_wl_is_rel_locked(p)) {
                self.pending_mouse = null;
            } else {
                self.pending_rel_x = 0;
                self.pending_rel_y = 0;
            }
        }
        var ev: c.QrWlEvent = undefined;
        while (if (wl) |p| c.qr_wl_pop_event(p, &ev) else c.qr_drm_pop_event(drm.?, &ev)) {
            if (ev.type == c.QR_WL_EV_QUIT) return false;
            if (ev.type == c.QR_WL_EV_TOGGLE_CHROMA) {
                self.current_chroma_444 = !self.current_chroma_444;
                sendControl(self.udp_fd, self.cipher, self.tx_buf, .set_chroma_444, @intFromBool(self.current_chroma_444), 0);
                std.debug.print("[client] Requested dynamic chroma switch -> {s}\n", .{
                    if (self.current_chroma_444) "4:4:4 (Desktop)" else "4:2:0 (Game/Fast)",
                });
                continue;
            }
            if (ev.type == c.QR_WL_EV_SEND_SAS) {
                sendControl(self.udp_fd, self.cipher, self.tx_buf, .send_sas, 0, 0);
                std.debug.print("[client] Sent Ctrl+Alt+Del (SAS) to host\n", .{});
                continue;
            }
            if (ev.type == c.QR_WL_EV_TOGGLE_SHADOW) {
                if (self.dec) |d| {
                    const next_lv: u8 = (c.qr_dec_get_shadow_boost(d) + 1) % 3;
                    c.qr_dec_set_shadow_boost(d, next_lv);
                }
                continue;
            }
            if (ev.type == c.QR_WL_EV_MOUSE_ABS) {
                if (wl) |p| if (c.qr_wl_is_rel_locked(p)) continue;
                self.pending_mouse = ev;
            } else if (ev.type == c.QR_WL_EV_MOUSE_REL) {
                if (wl) |p| if (!c.qr_wl_is_rel_locked(p)) continue;
                self.pending_rel_x +|= ev.x;
                self.pending_rel_y +|= ev.y;
            } else if (ev.type == c.QR_WL_EV_MOUSE_WHEEL) {
                self.pending_wheel_x += ev.x;
                self.pending_wheel_y += ev.y;
            } else {
                if (self.pending_mouse) |pm| {
                    self.input_tx.send(self.udp_fd, self.cipher, self.tx_buf, pm);
                    self.pending_mouse = null;
                    self.last_mouse_tx_us = now_us;
                }
                if (self.pending_rel_x != 0 or self.pending_rel_y != 0) {
                    self.input_tx.send(self.udp_fd, self.cipher, self.tx_buf, .{ .type = c.QR_WL_EV_MOUSE_REL, .code = 0, .flags = 0, .x = self.pending_rel_x, .y = self.pending_rel_y });
                    self.pending_rel_x = 0;
                    self.pending_rel_y = 0;
                    self.last_mouse_tx_us = now_us;
                }
                if (self.pending_wheel_x != 0 or self.pending_wheel_y != 0) {
                    self.input_tx.send(self.udp_fd, self.cipher, self.tx_buf, .{ .type = c.QR_WL_EV_MOUSE_WHEEL, .code = 0, .flags = 0, .x = self.pending_wheel_x, .y = self.pending_wheel_y });
                    self.pending_wheel_x = 0;
                    self.pending_wheel_y = 0;
                    self.last_mouse_tx_us = now_us;
                }
                self.input_tx.send(self.udp_fd, self.cipher, self.tx_buf, ev);
            }
        }
        // Smooth 250 Hz (4 ms) standard / 500 Hz (2 ms) in --ull mode (0 us on first move after pause):
        const mouse_interval_us: u64 = self.mouse_interval_us;
        if (now_us - self.last_mouse_tx_us >= mouse_interval_us) {
            if (self.pending_mouse) |pm| {
                self.input_tx.send(self.udp_fd, self.cipher, self.tx_buf, pm);
                self.pending_mouse = null;
                self.last_mouse_tx_us = now_us;
            }
            if (self.pending_rel_x != 0 or self.pending_rel_y != 0) {
                self.input_tx.send(self.udp_fd, self.cipher, self.tx_buf, .{ .type = c.QR_WL_EV_MOUSE_REL, .code = 0, .flags = 0, .x = self.pending_rel_x, .y = self.pending_rel_y });
                self.pending_rel_x = 0;
                self.pending_rel_y = 0;
                self.last_mouse_tx_us = now_us;
            }
            if (self.pending_wheel_x != 0 or self.pending_wheel_y != 0) {
                self.input_tx.send(self.udp_fd, self.cipher, self.tx_buf, .{ .type = c.QR_WL_EV_MOUSE_WHEEL, .code = 0, .flags = 0, .x = self.pending_wheel_x, .y = self.pending_wheel_y });
                self.pending_wheel_x = 0;
                self.pending_wheel_y = 0;
                self.last_mouse_tx_us = now_us;
            }
        }
        return true;
    }

    fn receive(self: *LiveIo) bool {
        const count = c.qr_posix_udp_recv_batch(self.udp_fd, &self.packets[0], self.packets[0].len, &self.info, self.info.len);
        if (count <= 0) return false;
        self.batch_pos = 0;
        self.batch_count = @intCast(count);
        self.recv_us = @truncate(c.qr_posix_now_us());
        // An earlier completed video frame can block for several ms.
        // Use the clear type only for scheduling, then verify as usual.
        for (0..self.batch_count) |idx| {
            const n = self.info[idx].len;
            if (n < proto.wire.COMMON_HEADER_SIZE or self.packets[idx][0] >> 4 != @backingInt(proto.wire.PacketType.audio)) continue;
            self.info[idx].len = 0;
            self.total_bytes_rx += n;
            const opened = self.cipher.openPacketInPlace(self.packets[idx][0..n]) catch continue;
            if (opened.plaintext.len <= @sizeOf(proto.wire.AudioHeader)) continue;
            const ah = std.mem.bytesToValue(proto.wire.AudioHeader, opened.plaintext[0..@sizeOf(proto.wire.AudioHeader)]);
            if (ah.channels != 2 or ah.frame_samples != 240) continue;
            c.qr_posix_udp_accept_peer(&self.info[idx]);
            self.audio_pkts_rx += 1;
            const body = opened.plaintext[@sizeOf(proto.wire.AudioHeader)..];
            if ((ah.flags & 1) == 0) {
                if (self.audio) |a| c.qr_audio_push_pcm16(a, ah.seq, body.ptr, @intCast(body.len), (ah.flags & 2) != 0);
                continue;
            }
            const pair = proto.wire.audioFrames(ah.flags, body) orelse continue;
            if (self.audio) |a| if (pair.previous) |prev| c.qr_audio_push_opus(a, ah.seq -% 1, prev.ptr, @intCast(prev.len), (ah.flags & 8) != 0);
            const opus_data = pair.current;
            if (self.audio) |a| c.qr_audio_push_opus(a, ah.seq, opus_data.ptr, @intCast(opus_data.len), (ah.flags & 2) != 0);
        }
        return true;
    }

    // Called synchronously after vaEndPicture. Never recurse into decode or
    // present, and never overwrite an unread suffix of the current batch.
    fn duringDecode(ctx: ?*anyopaque) callconv(.c) void {
        const self: *LiveIo = @ptrCast(@alignCast(ctx.?));
        if (self.serviced or self.stopped) return;
        self.serviced = true;
        const p = self.wl orelse return;
        var writable = false;
        if (c.qr_wl_prepare_poll(p, &writable) < 0) {
            self.stopped = true;
            return;
        }
        var udp_ready = false;
        var ui_ready = false;
        _ = c.qr_posix_ppoll3_us(self.udp_fd, c.qr_wl_get_fd(p), -1, writable, 0, &udp_ready, &ui_ready, null);
        if (!c.qr_wl_dispatch_pending(p, ui_ready) or !self.events(c.qr_posix_now_us())) {
            self.stopped = true;
            return;
        }
        if (udp_ready and self.batch_pos == self.batch_count) _ = self.receive();
    }
};

pub fn main(init: std.process.Init) !void {
    const io = init.io;
    const arena = init.arena.allocator();
    const args = try init.minimal.args.toSlice(arena);
    const cfg = parseArgs(args);

    if (cfg.show_help) {
        printUsage();
        return;
    }

    if (cfg.usb_list) {
        c.qr_usb_list_devices();
        return;
    }

    if (cfg.keygen_prefix) |prefix| {
        const kp = try proto.keyfile.generateAndSaveKeyPair(io, arena, prefix);
        const pub_hex = proto.keyfile.encodeHex(kp.public_key);
        std.debug.print("[keygen] Saved {s}.key and {s}.pub\n[keygen] Public key: {s}\n", .{ prefix, prefix, pub_hex });
        return;
    }

    if (cfg.decode_bench_path) |path| {
        try runDecodeBench(io, arena, path, cfg.use_vpp, cfg.vpp_w, cfg.vpp_h, cfg.shadow_boost);
        return;
    }

    const udp_fd = c.qr_posix_udp_connect(cfg.host.ptr, cfg.port);
    if (udp_fd < 0) return error.UdpConnectFailed;

    // Optional UDP Hole-Punching via Rendezvous server (--rendezvous <ip> --room <id>)
    if (cfg.rendezvous_host) |rvz_host| {
        if (cfg.room) |room| {
            var rvz_addr: u32 = 0;
            var rvz_port: u16 = 0;
            if (c.qr_posix_udp_parse_ipv4(rvz_host.ptr, cfg.rendezvous_port, &rvz_addr, &rvz_port)) {
                const room_hash = proto.keyfile.hashRoomId(room);
                const reg: proto.wire.RendezvousPacket = .{
                    .kind = .register,
                    .role = .client,
                    .room_hash = room_hash,
                };
                var rvz_rx: [64]u8 = undefined;
                var punched = false;
                for (0..15) |_| {
                    _ = c.qr_posix_udp_send_to(udp_fd, std.mem.asBytes(&reg).ptr, @sizeOf(proto.wire.RendezvousPacket), rvz_addr, rvz_port);
                    var r_rvz = false;
                    _ = c.qr_posix_poll2(udp_fd, -1, 200, &r_rvz, null);
                    if (!r_rvz) continue;
                    var src_info: c.QrRxInfo = undefined;
                    if (c.qr_posix_udp_recv_batch(udp_fd, &rvz_rx, rvz_rx.len, &src_info, 1) != 1) continue;
                    if (src_info.len == @sizeOf(proto.wire.RendezvousPacket) and std.mem.eql(u8, rvz_rx[0..4], "QRVZ")) {
                        const rp = std.mem.bytesToValue(proto.wire.RendezvousPacket, rvz_rx[0..@sizeOf(proto.wire.RendezvousPacket)]);
                        if (rp.kind == .peer_info and rp.peer_ipv4_be != 0 and rp.peer_port_be != 0) {
                            const host_ep: c.QrRxInfo = .{ .len = 0, .addr_be = rp.peer_ipv4_be, .port_be = rp.peer_port_be, ._pad = 0 };
                            c.qr_posix_udp_accept_peer(&host_ep);
                            const punch: proto.wire.RendezvousPacket = .{
                                .kind = .punch,
                                .role = .client,
                                .room_hash = room_hash,
                            };
                            for (0..3) |_| {
                                _ = c.qr_posix_udp_send(udp_fd, std.mem.asBytes(&punch).ptr, @sizeOf(proto.wire.RendezvousPacket));
                            }
                            std.debug.print("[client] Rendezvous resolved host & punched NAT pinhole!\n", .{});
                            punched = true;
                            break;
                        }
                    }
                }
                if (!punched) {
                    std.debug.print("[client] Rendezvous timeout waiting for host in room '{s}'\n", .{room});
                    return error.RendezvousTimeout;
                }
            }
        }
    }

    // Auto-load production keys from ~/.config/quickremote/{client.key,server.pub} if present
    var auto_client_key_path: ?[]const u8 = null;
    var auto_server_pub_path: ?[]const u8 = null;
    if (!cfg.dev_keys) {
        if (init.environ_map.get("HOME")) |home| {
            const def_ck = try std.fmt.allocPrint(arena, "{s}/.config/quickremote/client.key", .{home});
            const def_sp = try std.fmt.allocPrint(arena, "{s}/.config/quickremote/server.pub", .{home});
            if (cfg.key_arg == null) {
                if (std.Io.Dir.cwd().openFile(io, def_ck, .{})) |f| {
                    f.close(io);
                    auto_client_key_path = def_ck;
                } else |_| {}
            }
            if (cfg.server_key_arg == null) {
                if (std.Io.Dir.cwd().openFile(io, def_sp, .{})) |f| {
                    f.close(io);
                    auto_server_pub_path = def_sp;
                } else |_| {}
            }
        }
    }

    const eff_server_key = cfg.server_key_arg orelse auto_server_pub_path;
    const eff_client_key = cfg.key_arg orelse auto_client_key_path;

    const server_pub = if (eff_server_key) |k|
        try proto.keyfile.loadKey32(io, k)
    else
        proto.crypto.KeyPair.generateDeterministic(DEV_SERVER_SEED).public_key;
    const client_static = if (eff_client_key) |k|
        try proto.keyfile.loadKeyPair(io, k)
    else
        proto.crypto.KeyPair.generateDeterministic(DEV_CLIENT_SEED);
    const client_eph = proto.crypto.KeyPair.generate(io);

    const hs_init = try proto.crypto.ClientHandshake.initiate(client_static, client_eph, server_pub, .{
        .requested_mode = if (cfg.plaintext_vpn) .plaintext_vpn else .aegis_256_x2,
        .mtu = proto.wire.DEFAULT_MTU_WAN,
    });
    var client_hs = hs_init.hs;

    var tx_buf: [proto.wire.MAX_UDP_PACKET_BYTES]u8 = undefined;
    var rx_buf: [proto.wire.MAX_UDP_PACKET_BYTES]u8 = undefined;

    const hs_hdr = proto.wire.CommonHeader.init(
        .handshake,
        false,
        false,
        0,
        @sizeOf(proto.crypto.HandshakeClientMsg),
        0,
        0,
        @truncate(c.qr_posix_now_us()),
    );
    hs_hdr.encode(tx_buf[0..proto.wire.COMMON_HEADER_SIZE]);
    @memcpy(
        tx_buf[proto.wire.COMMON_HEADER_SIZE .. proto.wire.COMMON_HEADER_SIZE + @sizeOf(proto.crypto.HandshakeClientMsg)],
        std.mem.asBytes(&hs_init.msg),
    );

    var cipher: proto.crypto.SessionCipher = undefined;
    var server_resp: proto.crypto.ServerResp = undefined;
    var connected = false;

    const t_hs0 = c.qr_posix_now_us();
    const hs_pkt_len = proto.wire.COMMON_HEADER_SIZE + @sizeOf(proto.crypto.HandshakeClientMsg);
    // Up to 24 x 250ms = 6.0s retry budget (survives brief Tailscale/Wi-Fi blackouts);
    // normal clean connections still finish in 1 RTT (~15-45ms) on attempt 0.
    for (0..24) |attempt| {
        _ = c.qr_posix_udp_send(udp_fd, &tx_buf, hs_pkt_len);
        if (attempt >= 2) {
            // Send a redundant pair during heavy packet loss so handshake punches through 50%+ loss
            _ = c.qr_posix_udp_send(udp_fd, &tx_buf, hs_pkt_len);
        }
        var r_udp = false;
        _ = c.qr_posix_poll2(udp_fd, -1, 250, &r_udp, null);
        if (!r_udp) continue;
        // Drain any queued packets in case a stale datagram arrived before the handshake response
        var drain: usize = 0;
        while (drain < 8) : (drain += 1) {
            var source: c.QrRxInfo = undefined;
            if (c.qr_posix_udp_recv_batch(udp_fd, &rx_buf, rx_buf.len, &source, 1) != 1) break;
            const n = source.len;
            if (n == proto.wire.COMMON_HEADER_SIZE + @sizeOf(proto.crypto.HandshakeServerMsg)) {
                const smsg = std.mem.bytesToValue(
                    proto.crypto.HandshakeServerMsg,
                    rx_buf[proto.wire.COMMON_HEADER_SIZE..][0..@sizeOf(proto.crypto.HandshakeServerMsg)],
                );
                const fin = client_hs.finalize(smsg) catch continue;
                c.qr_posix_udp_accept_peer(&source);
                cipher = fin.cipher;
                server_resp = fin.resp;
                connected = true;
                break;
            }
        }
        if (connected) break;
    }
    if (!connected) {
        std.debug.print("[client] Handshake timeout connecting to {s}:{d}\n", .{ cfg.host, cfg.port });
        return error.HandshakeTimeout;
    }
    const hs_rtt_us = c.qr_posix_now_us() - t_hs0;
    std.debug.print("[client] Connected to {s}:{d} in {d} us! cid=0x{x:0>8}, server={d}x{d}, cipher={s}, keys={s}, GFNI_FEC={}\n", .{
        cfg.host,
        cfg.port,
        hs_rtt_us,
        server_resp.conn_id,
        server_resp.width,
        server_resp.height,
        @tagName(cipher.mode),
        if (eff_client_key != null) "custom" else "dev",
        proto.fec.has_avx2_gfni,
    });

    if (cfg.ultra_low_latency) {
        // Ultra-Low-Latency mode trades peak bitrate & VPP scaling for minimum possible latency & stutter
        sendControl(udp_fd, &cipher, &tx_buf, .set_low_latency, 1, 9_000);
        std.debug.print("[client] Ultra-Low-Latency mode ON (4:2:0, 9Mbps cap, 25% FEC, direct decode, busy-poll)\n", .{});
    } else if (cfg.initial_chroma_444) |want_444| {
        sendControl(udp_fd, &cipher, &tx_buf, .set_chroma_444, @intFromBool(want_444), 0);
    }
    const want_pcm = cfg.audio_pcm and !cfg.ultra_low_latency;
    const audio_caps: u32 = proto.wire.AUDIO_RED | (if (want_pcm) proto.wire.AUDIO_PCM16 else 0);
    sendControl(udp_fd, &cipher, &tx_buf, .set_audio, @intFromBool(cfg.audio), audio_caps);

    // Zero-alloc FIFO of GPU-submitted frames awaiting DMA-BUF sync_file completion
    // (eliminates blocking vaSyncSurface stalls so keyboard/mouse/audio run at <0.2ms!).
    const InFlightItem = struct {
        frame: c.QrDecodedFrame,
        submit_us: u64,
    };
    const InFlightRing = struct {
        items: [4]InFlightItem = undefined,
        head: usize = 0,
        count: usize = 0,

        fn headFenceFd(self: *const @This()) c_int {
            if (self.count == 0) return -1;
            return self.items[self.head].frame.fence_fd;
        }

        fn busyMask(self: *const @This()) u32 {
            var m: u32 = 0;
            for (0..self.count) |i| {
                const idx = (self.head + i) % 4;
                m |= @as(u32, 1) << @intCast(self.items[idx].frame.slot_index);
            }
            return m;
        }

        fn push(self: *@This(), frame: c.QrDecodedFrame, submit_us: u64) void {
            if (self.count == 4) {
                // Drop oldest if ring is full (should never happen since we cap before decode)
                c.qr_posix_close_fd(self.items[self.head].frame.fence_fd);
                self.head = (self.head + 1) % 4;
                self.count -= 1;
            }
            const tail = (self.head + self.count) % 4;
            self.items[tail] = .{ .frame = frame, .submit_us = submit_us };
            self.count += 1;
        }

        const PopResult = union(enum) {
            pending,
            ready: InFlightItem,
            failed,
        };

        fn popSignaled(self: *@This()) PopResult {
            if (self.count == 0) return .pending;
            const fd = self.items[self.head].frame.fence_fd;
            const st = c.qr_posix_fence_poll_status(fd);
            if (st == 0) return .pending;
            var item = self.items[self.head];
            c.qr_posix_close_fd(item.frame.fence_fd);
            item.frame.fence_fd = -1;
            self.head = (self.head + 1) % 4;
            self.count -= 1;
            // Fail-closed: discard errored fence without committing corrupt pixels!
            return if (st > 0) .{ .ready = item } else .failed;
        }

        fn clear(self: *@This()) void {
            while (self.count > 0) {
                c.qr_posix_close_fd(self.items[self.head].frame.fence_fd);
                self.head = (self.head + 1) % 4;
                self.count -= 1;
            }
        }
    };

    if (cfg.gpu_boost) _ = c.qr_posix_gpu_boost_enable();
    defer if (cfg.gpu_boost) c.qr_posix_gpu_boost_restore();

    // Tune scheduler before VA-API init (do NOT use mlockall(MCL_FUTURE) before driver mmaps!)
    c.qr_posix_tune_realtime();
    if (cfg.busy_poll) c.qr_posix_udp_set_busy_poll(udp_fd, 50);

    const eff_vpp = cfg.use_vpp and !cfg.ultra_low_latency;
    const dec = c.qr_dec_create(eff_vpp, cfg.vpp_w, cfg.vpp_h) orelse return error.DecoderInitFailed;
    defer c.qr_dec_destroy(dec);
    if (cfg.shadow_boost > 0) c.qr_dec_set_shadow_boost(dec, cfg.shadow_boost);
    // Only an explicitly requested headless submission benchmark may skip completion.
    const use_async = cfg.headless_frames > 0 and cfg.async_headless and !cfg.sync_decode;
    c.qr_dec_set_async(dec, use_async);
    const use_fence_sync = !cfg.sync_decode and !use_async;
    c.qr_dec_set_fence_export(dec, use_fence_sync);

    var audio: ?*c.QrPwAudio = null;
    if (cfg.audio and cfg.headless_frames == 0) {
        audio = c.qr_audio_create();
    }
    defer if (audio) |a| c.qr_audio_destroy(a);

    var wl: ?*c.QrWlPresenter = null;
    var drm: ?*c.QrDrmPresenter = null;
    var explicit_sync = false;
    if (cfg.headless_frames == 0) {
        if (cfg.use_drm) {
            drm = c.qr_drm_create() orelse return error.DrmInitFailed;
        } else {
            wl = c.qr_wl_create(cfg.vpp_w, cfg.vpp_h, cfg.fullscreen, cfg.capture) orelse return error.WaylandInitFailed;
            if (use_fence_sync) {
                explicit_sync = c.qr_wl_enable_explicit_sync(wl.?, c.qr_dec_get_drm_fd(dec));
            }
            if (cfg.overlay) c.qr_wl_set_hud_visible(wl.?, true);
        }
    }
    defer if (wl) |p| c.qr_wl_destroy(p);
    defer if (drm) |d| c.qr_drm_destroy(d);
    var in_flight: InFlightRing = .{};
    defer in_flight.clear();

    var assembler = try FecFrameAssembler.init(arena);
    defer assembler.deinit(arena);

    // Optional Phase 3 USB forwarding (pure Linux usbfs -> QoS Tier-3 reliable UsbStream)
    var usb_exp: ?*c.QrUsbExporter = null;
    var usb_stream: ?*proto.usb_stream.UsbStream = null;
    if (cfg.usb_selector) |sel| {
        usb_exp = c.qr_usb_create(sel.ptr);
        if (usb_exp == null) {
            std.debug.print("[usb] Device '{s}' not found! Run with --usb-list to see local devices.\n", .{sel});
            return error.UsbDeviceNotFound;
        }
        usb_stream = try proto.usb_stream.UsbStream.init(arena);
    }
    defer if (usb_exp) |u| c.qr_usb_destroy(u);
    defer if (usb_stream) |us| us.deinit(arena);
    var usb_io_buf: [4096]u8 = undefined;
    var usb_pkt_buf: [proto.usb_stream.UsbStream.MAX_WIRE_PAYLOAD]u8 = undefined;

    var live: LiveIo = .{
        .udp_fd = udp_fd,
        .cipher = &cipher,
        .tx_buf = &tx_buf,
        .wl = wl,
        .drm = drm,
        .dec = dec,
        .audio = audio,
        // Keep 250 Hz (4 ms, 0 us on first edge) in ALL modes including --ull:
        // 500-1000 Hz client TX collides with half-duplex Wi-Fi RX A-MPDU and causes mouse clumps!
        .mouse_interval_us = 4_000,
    };
    // Selectively pin only our hot crypto/RX/input/assembler buffers (safe under 8 MiB RLIMIT_MEMLOCK)
    _ = c.qr_posix_lock_range(&tx_buf, tx_buf.len);
    _ = c.qr_posix_lock_range(&rx_buf, rx_buf.len);
    _ = c.qr_posix_lock_range(&live, @sizeOf(LiveIo));
    _ = c.qr_posix_lock_range(&assembler, @sizeOf(FecFrameAssembler));
    if (wl != null) c.qr_dec_set_service(dec, LiveIo.duringDecode, &live);
    var sampled_fid: ?u32 = null;
    var owd: proto.congestion.OwdEstimator = .{};
    var frames_decoded: u32 = 0;
    var total_dec_us: u64 = 0;
    var total_sync_us: u64 = 0;
    var last_fb_us: u64 = c.qr_posix_now_us();
    var pending_frame: ?c.QrDecodedFrame = null;
    var last_cursor_ts: ?u32 = null;
    const t_stream_start = last_fb_us;
    var last_good_fid: u32 = 0;
    var last_nack_us: u64 = 0;
    var need_idr = true;
    var incomplete_fid: ?u32 = null;
    var incomplete_since_us: u64 = 0;
    var last_owd_us: i32 = 0;
    var last_server_ts_us: u32 = 0;
    var hud_last_us: u64 = t_stream_start;
    var hud_was_visible: bool = false;
    var hud_prev_frames: u32 = 0;
    var hud_prev_bytes: u64 = 0;
    var hud_prev_dec_us: u64 = 0;
    var hud_prev_audio: u32 = 0;

    // In headless E2E mode, also exercise server SendInput path with a harmless 0-delta mouse event
    if (cfg.headless_frames > 0) {
        live.input_tx.send(udp_fd, &cipher, &tx_buf, .{ .type = c.QR_WL_EV_MOUSE_REL, .code = 0, .flags = 0, .x = 0, .y = 0 });
    }

    // Cursor shape assembly buffer (Zero-Alloc, max 128x128 BGRA)
    var cur_shape_buf: [128 * 128 * 4]u8 = undefined;
    var cur_shape_w: u16 = 0;
    var cur_shape_h: u16 = 0;
    var cur_shape_hx: u16 = 0;
    var cur_shape_hy: u16 = 0;
    var cur_shape_expected: u32 = 0;
    var cur_shape_got: u32 = 0;
    var cur_shape_ts: ?u32 = null;
    var cur_shape_time: u64 = 0;
    var cur_shape_mask: u64 = 0;

    const ui_fd: c_int = if (wl) |p| c.qr_wl_get_fd(p) else if (drm) |d| c.qr_drm_get_input_fd(d) else -1;

    // A batch may contain several whole video frames. Preserve the unread
    // suffix across input turns instead of blocking on every frame at once.

    while (!live.stopped) {
        live.serviced = false;
        var r_udp = false;
        var r_wl = false;
        var r_usb = false;
        var r_fence = false;
        const usb_fd: c_int = if (usb_exp) |u| c.qr_usb_get_fd(u) else -1;
        const fence_fd: c_int = in_flight.headFenceFd();
        const t_now0 = c.qr_posix_now_us();
        var deadline: u64 = if (live.batch_pos < live.batch_count) 0 else last_fb_us + 50_000;
        if (live.pending_rel_x != 0 or live.pending_rel_y != 0 or live.pending_mouse != null or live.pending_wheel_x != 0 or live.pending_wheel_y != 0) {
            deadline = @min(deadline, live.last_mouse_tx_us + live.mouse_interval_us);
        }
        if (incomplete_fid != null) {
            const st_dl = assembler.stallInfo();
            const stall_limit_us: u64 = owd.stallLimit(st_dl.has_ready_successor);
            deadline = @min(deadline, incomplete_since_us + stall_limit_us);
        }
        if (wl) |p| {
            const rep_dl = c.qr_wl_next_repeat_us(p, t_now0);
            if (rep_dl < deadline) deadline = rep_dl;
        }
        if (usb_stream) |us| {
            const usb_dl = us.nextTimerUs(t_now0);
            if (usb_dl < deadline) deadline = usb_dl;
        }
        var want_write = false;
        if (wl) |p| {
            const prepared = c.qr_wl_prepare_poll(p, &want_write);
            if (prepared < 0) break;
            if (prepared > 0) deadline = 0;
        }
        const wait_us = deadline -| c.qr_posix_now_us();
        _ = c.qr_posix_ppoll4_us(udp_fd, ui_fd, usb_fd, fence_fd, want_write, wait_us, &r_udp, &r_wl, &r_usb, &r_fence);
        const now_us = c.qr_posix_now_us();
        var video_active_tick = false;

        // 1. Drain Wayland or DRM/libinput events + event-driven key repeat
        if (wl != null or drm != null) {
            if (wl) |p| {
                if (!c.qr_wl_dispatch_pending(p, r_wl)) break;
                c.qr_wl_tick_repeat(p, now_us);
            } else if (drm) |d| {
                if (r_wl and !c.qr_drm_dispatch_input(d)) break;
            }
            if (!live.events(now_us)) return;
        }

        // 1.5. Reap GPU-completed frames FIRST, then present ONLY the single newest ready frame
        // (prevents an older pending_frame from committing ahead of a newer GPU-completed frame!).
        {
            var ready_df: ?c.QrDecodedFrame = null;
            if (r_fence or in_flight.count > 0) {
                while (true) {
                    switch (in_flight.popSignaled()) {
                        .pending => break,
                        .failed => continue,
                        .ready => |item| {
                            const gpu_wait = now_us -| item.submit_us;
                            total_dec_us += gpu_wait;
                            total_sync_us += gpu_wait;
                            ready_df = item.frame;
                        },
                    }
                }
            }
            if (ready_df) |df| {
                if (pending_frame) |old_pf| c.qr_posix_close_fd(old_pf.fence_fd);
                pending_frame = df;
            }
            if (pending_frame) |df| {
                if (wl) |p| {
                    const busy_wl = c.qr_wl_busy_slots(p);
                    if (@as(u32, @popCount(busy_wl)) + 3 < c.qr_dec_pool_size(dec)) {
                        _ = c.qr_wl_present_dmabuf(p, &df);
                        c.qr_posix_close_fd(df.fence_fd);
                        pending_frame = null;
                    }
                } else if (drm) |d| {
                    _ = c.qr_drm_present_dmabuf(d, &df);
                    c.qr_posix_close_fd(df.fence_fd);
                    pending_frame = null;
                }
            }
        }

        // 2. Give audio priority. Decode every reference in the bounded drain,
        // replacing latest_df until the batch ends or GPU work backs up.
        if (r_udp or live.batch_pos < live.batch_count) {
            var latest_df: ?c.QrDecodedFrame = null;
            for (0..32 / c.QR_RX_BATCH) |_| {
                if (live.batch_pos == live.batch_count) {
                    if (!live.receive()) break;
                }
                while (live.batch_pos < live.batch_count) {
                    const idx = live.batch_pos;
                    live.batch_pos += 1;
                    const n = live.info[idx].len;
                    if (n == 0) continue;
                    live.total_bytes_rx += n;
                    const opened = cipher.openPacketInPlace(live.packets[idx][0..n]) catch continue;
                    c.qr_posix_udp_accept_peer(&live.info[idx]);
                    if (opened.header.packetType() == .cursor) {
                        const csub = opened.header.sub_flags & 0x7F;
                        if (csub == 0 and opened.plaintext.len == @sizeOf(proto.wire.CursorHeader)) {
                            const ch = std.mem.bytesToValue(proto.wire.CursorHeader, opened.plaintext[0..@sizeOf(proto.wire.CursorHeader)]);
                            const ts = opened.header.send_ts_us;
                            if (wl != null and (last_cursor_ts == null or @as(i32, @bitCast(ts -% last_cursor_ts.?)) >= 0)) {
                                last_cursor_ts = ts;
                                const p = wl.?;
                                c.qr_wl_set_remote_cursor_pos(p, ch.x, ch.y, server_resp.width, server_resp.height, (ch.flags & 1) != 0);
                                c.qr_wl_set_remote_rel_lock(p, (ch.flags & 4) != 0);
                            }
                            if ((ch.flags & 2) != 0 and ch.width > 0 and ch.height > 0 and ch.width <= 128 and ch.height <= 128) {
                                if (cur_shape_ts) |prev| if (now_us -| cur_shape_time < 2_000_000 and @as(i32, @bitCast(ts -% prev)) <= 0) continue;
                                cur_shape_time = now_us;
                                cur_shape_ts = ts;
                                cur_shape_mask = 0;
                                cur_shape_w = ch.width;
                                cur_shape_h = ch.height;
                                cur_shape_hx = ch.hotspot_x;
                                cur_shape_hy = ch.hotspot_y;
                                cur_shape_expected = @as(u32, ch.width) * @as(u32, ch.height) * 4;
                                cur_shape_got = 0;
                            }
                        } else if (csub == 1 and opened.plaintext.len > 2 and cur_shape_expected > 0) {
                            const off = std.mem.bytesToValue(u16, opened.plaintext[0..2]);
                            const chunk = opened.plaintext[2..];
                            // A shape and all of its 1024-byte chunks share the
                            // same server timestamp. Reject duplicates and old chunks.
                            if (cur_shape_ts == opened.header.send_ts_us and off % 1024 == 0 and
                                off < cur_shape_expected and chunk.len == @min(1024, cur_shape_expected - off))
                            {
                                const bit = @as(u64, 1) << @intCast(off / 1024);
                                if (cur_shape_mask & bit != 0) continue;
                                cur_shape_mask |= bit;
                                @memcpy(cur_shape_buf[off .. off + chunk.len], chunk);
                                cur_shape_got += @intCast(chunk.len);
                                if (cur_shape_got >= cur_shape_expected) {
                                    if (wl) |p| {
                                        c.qr_wl_set_remote_cursor_shape(p, cur_shape_w, cur_shape_h, cur_shape_hx, cur_shape_hy, &cur_shape_buf, cur_shape_expected);
                                    }
                                    cur_shape_expected = 0;
                                }
                            }
                        }
                    } else if (opened.header.packetType() == .usb_stream) {
                        if (usb_stream) |us| {
                            us.onPacket(opened.plaintext, now_us);
                            if (us.takeRemoteReset()) {
                                if (usb_exp) |u| c.qr_usb_on_reset(u);
                            }
                            if (usb_exp) |u| {
                                while (us.readableLen() > 0) {
                                    const rn = us.readBytes(&usb_io_buf);
                                    if (rn == 0) break;
                                    c.qr_usb_feed_rx(u, &usb_io_buf, @intCast(rn));
                                }
                            }
                        }
                    } else if (opened.header.packetType() == .video and opened.plaintext.len > proto.wire.VIDEO_HEADER_SIZE) {
                        video_active_tick = true;
                        const vh = proto.wire.VideoHeader.decode(opened.plaintext[0..proto.wire.VIDEO_HEADER_SIZE]);
                        // Sample the first arrival even if shard zero was lost.
                        if (sampled_fid == null or @as(i32, @bitCast(vh.frame_id -% sampled_fid.?)) > 0) {
                            sampled_fid = vh.frame_id;
                            last_server_ts_us = opened.header.send_ts_us;
                            last_owd_us = owd.onPacket(last_server_ts_us, live.recv_us);
                            // Under severe shared Wi-Fi airtime contention (>45ms OWD), relax mouse TX
                            // from 250Hz (4ms) to 166Hz (6ms, 0us first edge) to cut half-duplex collisions!
                            live.mouse_interval_us = if (last_owd_us > 45_000) 6_000 else 4_000;
                        }
                        const chunk = opened.plaintext[proto.wire.VIDEO_HEADER_SIZE..];
                        const nack_cd_us: u64 = if (cfg.ultra_low_latency) 30_000 else 45_000;
                        var pr = assembler.pushShard(vh, chunk);
                        while (true) : (pr = assembler.popReady()) {
                            if (pr.dropped_prev_frame and !pr.flags.idr and now_us -| last_nack_us >= nack_cd_us) {
                                last_nack_us = now_us;
                                sendFeedback(udp_fd, &cipher, &tx_buf, last_good_fid, vh.frame_id | 1, owd.feedbackDelay(), assembler.loss, last_server_ts_us);
                                sendFeedback(udp_fd, &cipher, &tx_buf, last_good_fid, vh.frame_id | 1, owd.feedbackDelay(), assembler.loss, last_server_ts_us);
                            }
                            const annexb = pr.frame orelse break;
                            if (!pr.flags.idr and (need_idr or pr.frame_id != last_good_fid +% 1)) {
                                need_idr = true;
                                if (now_us -| last_nack_us >= nack_cd_us) {
                                    last_nack_us = now_us;
                                    sendFeedback(udp_fd, &cipher, &tx_buf, last_good_fid, pr.frame_id | 1, owd.feedbackDelay(), assembler.loss, last_server_ts_us);
                                    sendFeedback(udp_fd, &cipher, &tx_buf, last_good_fid, pr.frame_id | 1, owd.feedbackDelay(), assembler.loss, last_server_ts_us);
                                }
                                continue;
                            }
                            var df: c.QrDecodedFrame = undefined;
                            // A new SPS in an IDR may recreate the surface pool: flush stale in-flight fences first.
                            if (pr.flags.idr) in_flight.clear();
                            // Pre-submit fence gate: reap or wait briefly BEFORE submitting a 4th GPU frame
                            // so InFlightRing NEVER evicts an unsignaled fence or drops its busy slot bit!
                            while (in_flight.count >= 3) {
                                switch (in_flight.popSignaled()) {
                                    .ready => |item| {
                                        const gw = c.qr_posix_now_us() -| item.submit_us;
                                        total_dec_us += gw;
                                        total_sync_us += gw;
                                        if (latest_df) |old_df| c.qr_posix_close_fd(old_df.fence_fd);
                                        latest_df = item.frame;
                                        continue;
                                    },
                                    .failed => continue,
                                    .pending => {
                                        var rf_gate = false;
                                        var r_ui_gate = false;
                                        var w_ui_gate = false;
                                        var gate_ui_fd: c_int = -1;
                                        if (wl) |p| {
                                            const prep = c.qr_wl_prepare_poll(p, &w_ui_gate);
                                            if (prep < 0) {
                                                live.stopped = true;
                                                break;
                                            }
                                            if (prep > 0) {
                                                if (!c.qr_wl_dispatch_pending(p, false)) {
                                                    live.stopped = true;
                                                    break;
                                                }
                                                const t_g = c.qr_posix_now_us();
                                                c.qr_wl_tick_repeat(p, t_g);
                                                if (!live.events(t_g)) return;
                                                continue;
                                            }
                                            gate_ui_fd = ui_fd;
                                        }
                                        _ = c.qr_posix_ppoll4_us(-1, gate_ui_fd, -1, in_flight.headFenceFd(), w_ui_gate, 4_000, null, &r_ui_gate, null, &rf_gate);
                                        if (gate_ui_fd >= 0) {
                                            if (wl) |p| {
                                                if (!c.qr_wl_dispatch_pending(p, r_ui_gate)) {
                                                    live.stopped = true;
                                                    break;
                                                }
                                                const t_g = c.qr_posix_now_us();
                                                c.qr_wl_tick_repeat(p, t_g);
                                                if (!live.events(t_g)) return;
                                            }
                                        }
                                        if (!rf_gate and !r_ui_gate) break;
                                    },
                                }
                            }
                            const comp_busy = if (wl) |p| c.qr_wl_busy_slots(p) else if (drm) |d| c.qr_drm_busy_slots(d) else 0;
                            const busy = comp_busy | in_flight.busyMask();
                            // A new SPS may destroy the entire pool, even when
                            // decoding subsequently fails. Never retain its old fds.
                            if (pending_frame) |old_pf| c.qr_posix_close_fd(old_pf.fence_fd);
                            pending_frame = null;
                            if (latest_df) |old_df| c.qr_posix_close_fd(old_df.fence_fd);
                            latest_df = null;
                            if (c.qr_dec_decode_frame(dec, annexb.ptr, @intCast(annexb.len), busy, &df)) {
                                frames_decoded += 1;
                                // df.decode_us already spans parse + submit (+ vpp submit when enabled)
                                total_dec_us += df.decode_us;
                                total_sync_us += df.sync_us;
                                live.current_chroma_444 = pr.flags.chroma_444;
                                need_idr = false;
                                last_good_fid = pr.frame_id;
                                if (df.fence_fd >= 0 and !(wl != null and explicit_sync)) {
                                    // Tier 2 (e.g. Niri): non-blocking GPU fence watched in ppoll4!
                                    in_flight.push(df, c.qr_posix_now_us());
                                } else {
                                    // Tier 1 (Explicit Sync compositor) or already-synced frame: present immediately!
                                    latest_df = df;
                                }
                                if (cfg.headless_frames > 0 and frames_decoded >= cfg.headless_frames) {
                                    // Wait for last in-flight fence in headless E2E benchmark so timing is honest
                                    while (in_flight.headFenceFd() >= 0) {
                                        var rf = false;
                                        _ = c.qr_posix_ppoll4_us(-1, -1, -1, in_flight.headFenceFd(), false, 50_000, null, null, null, &rf);
                                        switch (in_flight.popSignaled()) {
                                            .ready => |item| {
                                                const gw = c.qr_posix_now_us() -| item.submit_us;
                                                total_dec_us += gw;
                                                total_sync_us += gw;
                                            },
                                            .failed => {},
                                            .pending => break,
                                        }
                                    }
                                    const dur_s = @as(f64, @floatFromInt(c.qr_posix_now_us() - t_stream_start)) / 1_000_000.0;
                                    const avg_dec = @as(f64, @floatFromInt(total_dec_us)) / @as(f64, @floatFromInt(frames_decoded));
                                    const mbps = (@as(f64, @floatFromInt(live.total_bytes_rx)) * 8.0) / dur_s / 1_000_000.0;
                                    std.debug.print("[headless E2E] mean VA sync {d:.1} us (fence_mode={})\n", .{ @as(f64, @floatFromInt(total_sync_us)) / @as(f64, @floatFromInt(frames_decoded)), use_fence_sync });
                                    std.debug.print("[headless E2E] SUCCESS {d} frames in {d:.2}s ({d:.1} fps), rx={d:.1} Mbps, decode avg={d:.1} us, fec_recovered={d}, dropped={d}, audio_pkts={d}, OWD={d} us\n", .{
                                        frames_decoded, dur_s, @as(f64, @floatFromInt(frames_decoded)) / dur_s, mbps, avg_dec, assembler.fec_recovered_frames, assembler.dropped_frames, live.audio_pkts_rx, last_owd_us,
                                    });
                                    return;
                                }
                            } else {
                                in_flight.clear();
                                need_idr = true;
                                if (now_us -| last_nack_us >= 45_000) {
                                    last_nack_us = now_us;
                                    sendFeedback(udp_fd, &cipher, &tx_buf, last_good_fid, pr.frame_id | 1, owd.feedbackDelay(), assembler.loss, last_server_ts_us);
                                    sendFeedback(udp_fd, &cipher, &tx_buf, last_good_fid, pr.frame_id | 1, owd.feedbackDelay(), assembler.loss, last_server_ts_us);
                                }
                            }
                        }
                    }
                    if (in_flight.count >= 2) break;
                }
                if (in_flight.count >= 2 or live.batch_count < c.QR_RX_BATCH) break;
            }
            // Fast-path reap: if GPU already completed a queued frame during UDP drain, present newest immediately!
            if (latest_df == null and in_flight.count > 0) {
                const t_reap = c.qr_posix_now_us();
                while (true) {
                    switch (in_flight.popSignaled()) {
                        .pending => break,
                        .failed => continue,
                        .ready => |item| {
                            const gpu_wait = t_reap -| item.submit_us;
                            total_dec_us += gpu_wait;
                            total_sync_us += gpu_wait;
                            latest_df = item.frame;
                        },
                    }
                }
            }
            if (latest_df) |df_in| {
                var df = df_in;
                if (wl) |p| {
                    const busy = c.qr_wl_busy_slots(p);
                    if (@as(u32, @popCount(busy)) + 3 < c.qr_dec_pool_size(dec)) {
                        _ = c.qr_wl_present_dmabuf(p, &df);
                        c.qr_posix_close_fd(df.fence_fd);
                        df.fence_fd = -1;
                        pending_frame = null;
                    } else {
                        if (pending_frame) |old_pf| c.qr_posix_close_fd(old_pf.fence_fd);
                        pending_frame = df;
                    }
                    // Immediately drain & transmit any keyboard/mouse events
                    var post_writable = false;
                    if (c.qr_wl_prepare_poll(p, &post_writable) >= 0) {
                        var post_wl = false;
                        _ = c.qr_posix_ppoll3_us(-1, ui_fd, -1, post_writable, 0, null, &post_wl, null);
                        if (!c.qr_wl_dispatch_pending(p, post_wl)) break;
                        const t_post = c.qr_posix_now_us();
                        c.qr_wl_tick_repeat(p, t_post);
                        if (!live.events(t_post)) return;
                    }
                } else if (drm) |d| {
                    _ = c.qr_drm_present_dmabuf(d, &df);
                    c.qr_posix_close_fd(df.fence_fd);
                } else {
                    c.qr_posix_close_fd(df.fence_fd);
                }
            }
        }

        // 2.5. QoS Tier-3 USB forwarding pump (reap completed async URBs + pace TX so video/input stay 0-jitter!)
        if (usb_exp) |u| {
            if (r_usb) c.qr_usb_reap_urbs(u);
            if (usb_stream) |us| {
                while (c.qr_usb_tx_pending(u) > 0 and us.writableLen() > 0) {
                    const take = @min(usb_io_buf.len, us.writableLen());
                    const pn = c.qr_usb_pop_tx(u, &usb_io_buf, @intCast(take));
                    if (pn == 0) break;
                    _ = us.writeBytes(usb_io_buf[0..pn]);
                }
                const max_burst: usize = if (video_active_tick) 2 else 8;
                for (0..max_burst) |_| {
                    const plen = us.popTxPacket(&usb_pkt_buf, now_us) orelse break;
                    const wlen = cipher.sealPacket(&tx_buf, .usb_stream, 0, @truncate(now_us), usb_pkt_buf[0..plen]) catch break;
                    _ = c.qr_posix_udp_send(udp_fd, &tx_buf, @intCast(wlen));
                }
            }
        }

        // 2.6. Static-frame stall recovery: bound incomplete predecessor waits when video stops right after a loss!
        {
            const st = assembler.stallInfo();
            if (st.incomplete_fid) |ifid| {
                if (incomplete_fid != ifid) {
                    incomplete_fid = ifid;
                    incomplete_since_us = now_us;
                } else {
                    const limit_us: u64 = owd.stallLimit(st.has_ready_successor);
                    if (now_us -| incomplete_since_us >= limit_us) {
                        if (assembler.expireIncomplete()) |dropped_fid| {
                            need_idr = true;
                            incomplete_fid = null;
                            const nack_cd_us: u64 = if (cfg.ultra_low_latency) 30_000 else 45_000;
                            if (now_us -| last_nack_us >= nack_cd_us) {
                                last_nack_us = now_us;
                                sendFeedback(udp_fd, &cipher, &tx_buf, last_good_fid, dropped_fid | 1, owd.feedbackDelay(), assembler.loss, last_server_ts_us);
                                sendFeedback(udp_fd, &cipher, &tx_buf, last_good_fid, dropped_fid | 1, owd.feedbackDelay(), assembler.loss, last_server_ts_us);
                            }
                        }
                    }
                }
            } else {
                incomplete_fid = null;
            }
        }

        // 3. Periodic Feedback + Keepalive (every 50ms) + 2Hz Performance HUD (when Ctrl+Alt+O is ON)
        if (now_us - last_fb_us >= 50_000) {
            last_fb_us = now_us;
            // A lost NACK on a static desktop or after a Wi-Fi blackout has no subsequent video packet
            // to retrigger recovery. Retry at 250ms cadence to escalate server into Storm-Proof IDR FEC.
            if (need_idr and now_us -| @max(last_nack_us, t_stream_start) >= 250_000) {
                last_nack_us = now_us;
                sendControl(udp_fd, &cipher, &tx_buf, .force_idr, 0, 0);
            }
            sendFeedback(udp_fd, &cipher, &tx_buf, last_good_fid, 0, owd.feedbackDelay(), assembler.loss, last_server_ts_us);
            assembler.loss = .{};

            if (wl) |p| {
                const vis = c.qr_wl_hud_visible(p);
                if (vis and (!hud_was_visible or (now_us - hud_last_us >= 500_000))) {
                    const dt_us = @max(@as(u64, 1), now_us - hud_last_us);
                    const df = frames_decoded - hud_prev_frames;
                    const db = live.total_bytes_rx - hud_prev_bytes;
                    const ddec = total_dec_us - hud_prev_dec_us;
                    const daud = live.audio_pkts_rx - hud_prev_audio;
                    const fps: u32 = @intFromFloat(@min(999.0, (@as(f64, @floatFromInt(df)) * 1_000_000.0) / @as(f64, @floatFromInt(dt_us)) + 0.5));
                    const mbps_10: u32 = @intFromFloat(@min(9999.0, (@as(f64, @floatFromInt(db)) * 8.0 * 10.0) / @as(f64, @floatFromInt(dt_us))));
                    const dec_10: u32 = if (df > 0) @intCast(@min(@as(u64, 999), (ddec / df + 50) / 100)) else 0;
                    const owd_10: u32 = @intCast(@min(@as(u64, 9999), (@as(u64, @intCast(@max(@as(i32, 0), last_owd_us))) + 50) / 100));
                    const cap_s: []const u8 = if (c.qr_wl_is_rel_locked(p)) "FPS" else if (c.qr_wl_is_captured(p)) "CAP" else "FREE";
                    const aud_s: []const u8 = if (!cfg.audio) "MUTE" else if (daud > 0) "AUD" else "IDLE";
                    const sb_lv = c.qr_dec_get_shadow_boost(dec);
                    const mode_s: []const u8 = if (cfg.ultra_low_latency)
                        (if (sb_lv == 2) "ULL+SB2" else if (sb_lv == 1) "ULL+SB1" else "ULL")
                    else if (live.current_chroma_444)
                        (if (sb_lv == 2) "444+SB2" else if (sb_lv == 1) "444+SB1" else "4:4:4")
                    else
                        (if (sb_lv == 2) "420+SB2" else if (sb_lv == 1) "420+SB1" else "4:2:0");
                    var hud_txt: [96]u8 = @splat(0);
                    _ = std.fmt.bufPrint(&hud_txt, "{d}FPS | {s} | DEC {d}.{d}MS | OWD {d}.{d}MS | {d}.{d}MBPS | FEC {d} | {s} | {s}", .{
                        fps,
                        mode_s,
                        dec_10 / 10,
                        dec_10 % 10,
                        owd_10 / 10,
                        owd_10 % 10,
                        mbps_10 / 10,
                        mbps_10 % 10,
                        assembler.fec_recovered_frames,
                        aud_s,
                        cap_s,
                    }) catch {};
                    c.qr_wl_update_hud(p, @ptrCast(&hud_txt));
                    hud_last_us = now_us;
                    hud_prev_frames = frames_decoded;
                    hud_prev_bytes = live.total_bytes_rx;
                    hud_prev_dec_us = total_dec_us;
                    hud_prev_audio = live.audio_pkts_rx;
                }
                hud_was_visible = vis;
            }

            if (cfg.headless_frames > 0 and (now_us - t_stream_start) > 5_000_000) {
                const dur_s = @as(f64, @floatFromInt(now_us - t_stream_start)) / 1_000_000.0;
                const avg_dec = if (frames_decoded > 0) @as(f64, @floatFromInt(total_dec_us)) / @as(f64, @floatFromInt(frames_decoded)) else 0.0;
                std.debug.print("[headless E2E] Static desktop check: {d} frames in {d:.2}s, decode avg={d:.1} us, fec_recovered={d}, dropped={d}, audio_pkts={d}, OWD={d} us\n", .{
                    frames_decoded, dur_s, avg_dec, assembler.fec_recovered_frames, assembler.dropped_frames, live.audio_pkts_rx, last_owd_us,
                });
                return;
            }
        }
    }
}
