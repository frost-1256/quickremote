const std = @import("std");
const proto = @import("proto");
const c = @import("c_win");

// Deterministic dev keys for Phase 1/2 MVP
const DEV_SERVER_SEED: [32]u8 = @splat(0x11);
const DEV_CLIENT_SEED: [32]u8 = @splat(0x33);

/// Safe payload length that NEVER fragments over Tailscale (MTU 1280) or WAN (MTU 1200):
/// 1124(shard) + 12(VideoHdr) + 16(CommonHdr) + 16(AEAD tag) + 28(IP+UDP) = 1196 B < 1280 B!
const SHARD_PAYLOAD_BYTES: usize = 1124;

const Config = struct {
    port: u16 = 47990,
    show_help: bool = false,
    fps: u32 = 60,
    bitrate_bps: u32 = 10_000_000, // 10 Mbps WAN-friendly start (auto-ramps up on clean LAN/WAN)
    chroma_444: bool = true,
    num_slices: u32 = 1,
    self_test: bool = false,
    self_test_frames: u32 = 60,
    dump_hevc_path: ?[]const u8 = null,
    allow_plaintext_vpn: bool = true,
    fec_permille: u16 = 200, // 20% RS-FEC parity default for 0-RTT WAN recovery
    keygen_prefix: ?[]const u8 = null,
    key_arg: ?[]const u8 = null,
    client_key_arg: ?[]const u8 = null,
    rendezvous_host: ?[:0]const u8 = null,
    rendezvous_port: u16 = 47991,
    room: ?[]const u8 = null,
    usb_port: u16 = 3240,
};

fn parseArgs(args: []const [:0]const u8) Config {
    var cfg: Config = .{};
    var i: usize = 1;
    while (i < args.len) : (i += 1) {
        const a = args[i];
        if (std.mem.eql(u8, a, "--help") or std.mem.eql(u8, a, "-h")) {
            cfg.show_help = true;
        } else if (std.mem.eql(u8, a, "--self-test")) {
            cfg.self_test = true;
        } else if (std.mem.eql(u8, a, "--420")) {
            cfg.chroma_444 = false;
        } else if (std.mem.eql(u8, a, "--444")) {
            cfg.chroma_444 = true;
        } else if (std.mem.eql(u8, a, "--slices") and i + 1 < args.len) {
            i += 1;
            cfg.num_slices = std.math.clamp(std.fmt.parseInt(u32, args[i], 10) catch 1, 1, 16);
        } else if (std.mem.eql(u8, a, "--port") and i + 1 < args.len) {
            i += 1;
            cfg.port = std.fmt.parseInt(u16, args[i], 10) catch 47990;
        } else if (std.mem.eql(u8, a, "--bitrate") and i + 1 < args.len) {
            i += 1;
            const mbps = std.fmt.parseInt(u32, args[i], 10) catch 10;
            cfg.bitrate_bps = std.math.clamp(mbps, 1, 100) * 1_000_000;
        } else if (std.mem.eql(u8, a, "--fec") and i + 1 < args.len) {
            i += 1;
            const pct = std.fmt.parseInt(u16, args[i], 10) catch 20;
            const clamped: u16 = @min(pct, 30);
            cfg.fec_permille = clamped * 10;
        } else if (std.mem.eql(u8, a, "--fps") and i + 1 < args.len) {
            i += 1;
            cfg.fps = std.fmt.parseInt(u32, args[i], 10) catch 60;
        } else if (std.mem.eql(u8, a, "--frames") and i + 1 < args.len) {
            i += 1;
            cfg.self_test_frames = std.fmt.parseInt(u32, args[i], 10) catch 60;
        } else if (std.mem.eql(u8, a, "--dump-hevc") and i + 1 < args.len) {
            i += 1;
            cfg.dump_hevc_path = args[i];
        } else if (std.mem.eql(u8, a, "--keygen") and i + 1 < args.len) {
            i += 1;
            cfg.keygen_prefix = args[i];
        } else if (std.mem.eql(u8, a, "--key") and i + 1 < args.len) {
            i += 1;
            cfg.key_arg = args[i];
        } else if (std.mem.eql(u8, a, "--client-key") and i + 1 < args.len) {
            i += 1;
            cfg.client_key_arg = args[i];
        } else if (std.mem.eql(u8, a, "--rendezvous") and i + 1 < args.len) {
            i += 1;
            cfg.rendezvous_host = args[i];
        } else if (std.mem.eql(u8, a, "--rendezvous-port") and i + 1 < args.len) {
            i += 1;
            cfg.rendezvous_port = std.fmt.parseInt(u16, args[i], 10) catch 47991;
        } else if (std.mem.eql(u8, a, "--room") and i + 1 < args.len) {
            i += 1;
            cfg.room = args[i];
        } else if (std.mem.eql(u8, a, "--usb-port") and i + 1 < args.len) {
            i += 1;
            cfg.usb_port = std.fmt.parseInt(u16, args[i], 10) catch 3240;
        }
    }
    return cfg;
}

/// Self-test: Frame #0 = IDR, Frame #1..N-1 = real P-frames (validates true NVENC P1 speed + P-frame bitstream!)
fn runSelfTest(io: std.Io, cfg: Config) !void {
    _ = c.qr_win_switch_input_desktop();
    c.qr_win_set_low_latency_priority();

    var enc_cfg: c.QrEncoderConfig = .{
        .width = 0,
        .height = 0,
        .fps = cfg.fps,
        .bitrate_bps = cfg.bitrate_bps,
        .chroma_444 = cfg.chroma_444,
        .num_slices = cfg.num_slices,
    };
    var w: u32 = 0;
    var h: u32 = 0;
    const eng = c.qr_engine_create(&enc_cfg, &w, &h) orelse return error.EngineInitFailed;
    defer c.qr_engine_destroy(eng);

    std.debug.print("[self-test] RTX 3080 NVENC P1 Async: {d}x{d} @{d}fps 4:4:4={} bitrate={d}Mbps\n", .{
        w, h, cfg.fps, cfg.chroma_444, cfg.bitrate_bps / 1_000_000,
    });

    var dump_file: ?std.Io.File = null;
    if (cfg.dump_hevc_path) |path| {
        dump_file = try std.Io.Dir.cwd().createFile(io, path, .{});
    }
    defer if (dump_file) |f| f.close(io);

    // Grab initial desktop texture once into staging
    var frame: c.QrEncodedFrame = undefined;
    var cur: c.QrCursorState = undefined;
    var got_first = false;
    for (0..30) |_| {
        const st = c.qr_engine_capture_and_encode(eng, 16, true, &frame, &cur);
        if (st == c.QR_CAP_OK_FRAME) {
            got_first = true;
            break;
        }
    }
    if (!got_first) return error.CaptureFailed;

    var total_p_us: u64 = 0;
    var min_p_us: u32 = std.math.maxInt(u32);
    var max_p_us: u32 = 0;
    var total_p_bytes: u64 = 0;
    var p_count: u32 = 0;

    std.debug.print("[self-test] Frame #0 (IDR={}): {d} bytes, encode={d} us\n", .{
        frame.is_idr, frame.bitstream_len, frame.encode_us,
    });
    if (dump_file) |f| try f.writeStreamingAll(io, frame.bitstream[0..frame.bitstream_len]);
    c.qr_engine_unlock_bitstream(eng);

    // Encode N-1 real P-frames (force_idr = false!)
    var idx: u32 = 1;
    while (idx < cfg.self_test_frames) : (idx += 1) {
        const st = c.qr_engine_capture_and_encode(eng, 16, false, &frame, &cur);
        const ok = if (st == c.QR_CAP_OK_FRAME)
            true
        else
            (c.qr_engine_encode_current_staging(eng, false, &frame) == c.QR_CAP_OK_FRAME);
        if (!ok) return error.CaptureFailed;

        total_p_us += frame.encode_us;
        min_p_us = @min(min_p_us, frame.encode_us);
        max_p_us = @max(max_p_us, frame.encode_us);
        total_p_bytes += frame.bitstream_len;
        p_count += 1;
        if (dump_file) |f| try f.writeStreamingAll(io, frame.bitstream[0..frame.bitstream_len]);
        c.qr_engine_unlock_bitstream(eng);
    }

    const avg_us = @as(f64, @floatFromInt(total_p_us)) / @as(f64, @floatFromInt(p_count));
    const avg_kb = @as(f64, @floatFromInt(total_p_bytes)) / @as(f64, @floatFromInt(p_count)) / 1024.0;
    std.debug.print("[self-test] DONE {d} P-frames: encode avg={d:.1} us (min={d} us, max={d} us), avg_size={d:.1} KB\n", .{
        p_count, avg_us, min_p_us, max_p_us, avg_kb,
    });
}

fn handleInputPayload(payload: []const u8) void {
    const ev_sz = @sizeOf(proto.wire.InputEvent);
    var off: usize = 0;
    while (off + ev_sz <= payload.len) : (off += ev_sz) {
        const ev = std.mem.bytesToValue(proto.wire.InputEvent, payload[off .. off + ev_sz]);
        switch (ev.kind) {
            .mouse_abs => c.qr_win_inject_mouse_abs(ev.x, ev.y),
            .mouse_rel => c.qr_win_inject_mouse_rel(ev.x, ev.y),
            .mouse_button => c.qr_win_inject_mouse_button(ev.code, ev.flags != 0),
            .mouse_wheel => c.qr_win_inject_mouse_wheel(ev.y, ev.x),
            .key_down => c.qr_win_inject_key_scancode(ev.code, (ev.flags & 1) != 0, true),
            .key_up => c.qr_win_inject_key_scancode(ev.code, (ev.flags & 1) != 0, false),
        }
    }
}

/// Shared state between dedicated Input/RX thread and Capture/Encode/TX thread.
/// Atomic hot flags avoid lock contention on every frame.
const SharedSession = struct {
    io: std.Io,
    sock: *c.QrUdpSocket,
    cfg: Config,
    width: u32,
    height: u32,
    server_static: proto.crypto.KeyPair,
    allowed_client_pub: proto.crypto.PublicKey,

    // Lock-free hot control flags
    has_client: std.atomic.Value(bool) = .init(false),
    low_latency: std.atomic.Value(bool) = .init(false),
    audio_red: std.atomic.Value(bool) = .init(false),
    audio_pcm: std.atomic.Value(bool) = .init(false),
    audio_enabled: std.atomic.Value(bool) = .init(true),
    last_rx_us: std.atomic.Value(u64) = .init(0),
    cursor_locked: std.atomic.Value(bool) = .init(false),
    force_idr: std.atomic.Value(bool) = .init(false),
    nack_streak: std.atomic.Value(u8) = .init(0),
    last_owd_us: std.atomic.Value(i32) = .init(0),
    last_loss_permille: std.atomic.Value(u16) = .init(0),
    desired_chroma_444: std.atomic.Value(bool) = .init(true),
    desired_bitrate_bps: std.atomic.Value(u32) = .init(10_000_000),
    desired_fec_permille: std.atomic.Value(u16) = .init(200),
    session_gen: std.atomic.Value(u32) = .init(0),
    desktop_gen: std.atomic.Value(u32) = .init(0),
    running: std.atomic.Value(bool) = .init(true),

    // Optional UDP hole-punching rendezvous target
    has_rendezvous: bool = false,
    rvz_peer: c.QrPeerAddr = .{ .ipv4_be = 0, .port_be = 0 },
    rvz_room_hash: [24]u8 = @splat(0),

    // Lock-free atomic peer address (eliminates cross-priority spinlock contention on every video/audio frame!)
    peer_packed: std.atomic.Value(u64) = .init(0),

    // Protected by spinlock only when handshake updates full tx_cipher
    lock: std.atomic.Value(bool) = .init(false),
    tx_cipher: proto.crypto.SessionCipher = undefined,

    inline fn packPeer(p: c.QrPeerAddr) u64 {
        return (@as(u64, p.ipv4_be)) | (@as(u64, p.port_be) << 32);
    }
    inline fn unpackPeer(v: u64) c.QrPeerAddr {
        return .{
            .ipv4_be = @truncate(v),
            .port_be = @truncate(v >> 32),
        };
    }
    inline fn loadPeer(self: *const SharedSession) c.QrPeerAddr {
        return unpackPeer(self.peer_packed.load(.acquire));
    }
    inline fn storePeer(self: *SharedSession, p: c.QrPeerAddr) void {
        self.peer_packed.store(packPeer(p), .release);
    }

    fn acquire(self: *SharedSession) void {
        while (self.lock.cmpxchgWeak(false, true, .acquire, .monotonic) != null) {
            std.atomic.spinLoopHint();
        }
    }
    fn release(self: *SharedSession) void {
        self.lock.store(false, .release);
    }
};

/// Dedicated ultra-low-latency Input & Feedback RX thread.
/// Runs completely independently of DXGI capture / NVENC encode -> <0.1ms input injection!
fn rxInputThread(sh: *SharedSession) void {
    _ = c.qr_win_switch_input_desktop();
    c.qr_win_set_low_latency_priority();

    var rx_buf: [proto.wire.MAX_UDP_PACKET_BYTES]u8 = undefined;
    var plain_buf: [proto.wire.MAX_UDP_PACKET_BYTES]u8 = undefined;
    var hs_tx_buf: [proto.wire.MAX_UDP_PACKET_BYTES]u8 = undefined;

    _ = c.qr_win_switch_input_desktop();
    c.qr_win_boost_input_thread();
    var rx_cipher: proto.crypto.SessionCipher = undefined;
    var rx_cursor_cipher: proto.crypto.SessionCipher = undefined;
    var has_rx_cipher = false;
    var cur_peer: c.QrPeerAddr = .{ .ipv4_be = 0, .port_be = 0 };
    var bc: proto.congestion.BitrateController = .{
        .min_bitrate_bps = 1_000_000, // 1.0 Mbps emergency floor for heavily congested shared Wi-Fi / WAN
        .max_bitrate_bps = 25_000_000, // 25 Mbps cap: visually lossless at 1680x1050 HEVC without overflowing Wi-Fi/WAN AP queues
        .target_bitrate_bps = sh.cfg.bitrate_bps,
        .ceiling_bps = 25_000_000,
        .fec_permille = sh.cfg.fec_permille,
    };
    var last_discrete_seq: u32 = 0;
    var has_discrete_seq = false;
    var last_motion_seq: u32 = 0;
    var has_motion_seq = false;
    var motion: proto.input.MotionWindow = .{};
    var cursor_lock: proto.input.CursorLock = .{};
    var last_lock_sample: u64 = 0;
    var last_cursor_sent: u64 = 0;
    var last_nack_us: u64 = 0;
    var last_feedback_echo: ?u32 = null;
    var last_desktop_gen: u32 = 0;
    var last_rvz_reg_us: u64 = 0;

    // Localhost-only USB/IP TCP bridge (127.0.0.1:3240) <-> QoS Tier-3 reliable UsbStream
    const usb_bridge: ?*c.QrWinUsbBridge = if (sh.cfg.usb_port > 0) c.qr_win_usb_bridge_create(sh.cfg.usb_port) else null;
    defer if (usb_bridge) |ub| c.qr_win_usb_bridge_destroy(ub);
    const usb_stream: ?*proto.usb_stream.UsbStream = if (usb_bridge != null)
        proto.usb_stream.UsbStream.init(std.heap.c_allocator) catch null
    else
        null;
    defer if (usb_stream) |us| us.deinit(std.heap.c_allocator);
    var usb_io_buf: [4096]u8 = undefined;
    var usb_pkt_buf: [proto.usb_stream.UsbStream.MAX_WIRE_PAYLOAD]u8 = undefined;

    while (sh.running.load(.monotonic)) {
        // Re-attach input thread to active desktop (Default / Winlogon / UAC) after DXGI desktop switch
        const dgen = sh.desktop_gen.load(.acquire);
        if (dgen != last_desktop_gen) {
            _ = c.qr_win_switch_input_desktop();
            last_desktop_gen = dgen;
        }

        // Optional UDP Hole-Punching Rendezvous registration (every 15s keeps NAT mapping warm)
        if (sh.has_rendezvous) {
            const now_rvz = c.qr_win_now_us();
            if (last_rvz_reg_us == 0 or now_rvz - last_rvz_reg_us >= 15_000_000) {
                last_rvz_reg_us = now_rvz;
                const reg: proto.wire.RendezvousPacket = .{
                    .kind = .register,
                    .role = .host,
                    .room_hash = sh.rvz_room_hash,
                };
                _ = c.qr_udp_send_to(sh.sock, std.mem.asBytes(&reg).ptr, @sizeOf(proto.wire.RendezvousPacket), &sh.rvz_peer);
            }
        }

        // Drain all queued packets in one go; coalesce consecutive mouse_abs to ONLY the latest coordinate
        // so Windows DWM window-dragging never lags behind stale intermediate positions.
        const usb_active = (usb_bridge != null and c.qr_win_usb_bridge_has_client(usb_bridge));
        var latest_mouse_abs: ?proto.wire.InputEvent = null;
        var acc_rel_x: i32 = 0;
        var acc_rel_y: i32 = 0;
        var batch: usize = 0;
        while (batch < 32) : (batch += 1) {
            var from: c.QrPeerAddr = undefined;
            // select wakes immediately for a new handshake. Keep the active
            // desktop and USB polling intervals unchanged.
            const timeout_ms: u32 = if (batch != 0) 0 else if (usb_active) 2 else if (sh.has_client.load(.acquire)) 25 else 100;
            const n = c.qr_udp_recv_from(sh.sock, &rx_buf, rx_buf.len, timeout_ms, &from);
            if (n <= 0) break;

            const pkt = rx_buf[0..@intCast(n)];
            // Handle Rendezvous peer_info -> punch UDP NAT pinhole directly toward client
            if (sh.has_rendezvous and pkt.len == @sizeOf(proto.wire.RendezvousPacket) and std.mem.eql(u8, pkt[0..4], "QRVZ")) {
                const rp = std.mem.bytesToValue(proto.wire.RendezvousPacket, pkt[0..@sizeOf(proto.wire.RendezvousPacket)]);
                if (rp.kind == .peer_info and rp.peer_ipv4_be != 0 and rp.peer_port_be != 0) {
                    const punch_peer: c.QrPeerAddr = .{ .ipv4_be = rp.peer_ipv4_be, .port_be = rp.peer_port_be };
                    const punch: proto.wire.RendezvousPacket = .{
                        .kind = .punch,
                        .role = .host,
                        .room_hash = sh.rvz_room_hash,
                    };
                    for (0..3) |_| {
                        _ = c.qr_udp_send_to(sh.sock, std.mem.asBytes(&punch).ptr, @sizeOf(proto.wire.RendezvousPacket), &punch_peer);
                    }
                    std.debug.print("[server] Rendezvous NAT punch sent to client endpoint\n", .{});
                }
                continue;
            }
            if (pkt.len < proto.wire.COMMON_HEADER_SIZE) continue;
            const hdr = proto.wire.CommonHeader.decode(pkt[0..proto.wire.COMMON_HEADER_SIZE]);

            if (hdr.packetType() == .handshake and pkt.len == proto.wire.COMMON_HEADER_SIZE + @sizeOf(proto.crypto.HandshakeClientMsg)) {
                const cmsg = std.mem.bytesToValue(
                    proto.crypto.HandshakeClientMsg,
                    pkt[proto.wire.COMMON_HEADER_SIZE..][0..@sizeOf(proto.crypto.HandshakeClientMsg)],
                );
                const eph = proto.crypto.KeyPair.generate(sh.io);
                const cid: u32 = @truncate(c.qr_win_now_us() ^ 0x51C0_FFEE);
                const res = proto.crypto.ServerHandshake.respond(
                    sh.server_static,
                    eph,
                    &.{sh.allowed_client_pub},
                    cmsg,
                    cid,
                    @intCast(sh.width),
                    @intCast(sh.height),
                    sh.cfg.allow_plaintext_vpn,
                ) catch continue;

                rx_cipher = res.cipher;
                rx_cursor_cipher = res.cipher;
                rx_cursor_cipher.tx_epoch = 1; // Disjoint nonce space from main TX thread (epoch 0)
                has_rx_cipher = true;
                cur_peer = from;
                has_discrete_seq = false;
                has_motion_seq = false;
                motion = .{};
                latest_mouse_abs = null;
                acc_rel_x = 0;
                acc_rel_y = 0;
                cursor_lock = .{};
                sh.cursor_locked.store(false, .release);
                last_lock_sample = 0;
                last_cursor_sent = 0;
                last_nack_us = 0;
                last_feedback_echo = null;
                // Ensure input thread is attached to the active desktop (Winlogon / UAC / Default) on connect
                // and wake the monitor immediately if Windows turned off the display after idle (VIDEOIDLE)!
                c.qr_win_wake_display();
                // Release any potentially stuck modifiers from a previous abruptly closed session
                c.qr_win_inject_key_scancode(0x1D, false, false); // LCtrl
                c.qr_win_inject_key_scancode(0x1D, true, false); // RCtrl
                c.qr_win_inject_key_scancode(0x38, false, false); // LAlt
                c.qr_win_inject_key_scancode(0x38, true, false); // RAlt
                c.qr_win_inject_key_scancode(0x2A, false, false); // LShift
                c.qr_win_inject_key_scancode(0x36, false, false); // RShift
                c.qr_win_inject_key_scancode(0x5B, true, false); // LWin
                bc.high_samples = 0;
                bc.severe_samples = 0;
                bc.clean_samples = 0;
                bc.hold_samples = 0;
                bc.backoff_cooldown = 0;
                bc.has_ceiling = false;
                bc.low_latency = false;
                bc.max_bitrate_bps = 25_000_000;
                bc.ceiling_bps = bc.max_bitrate_bps;
                bc.target_bitrate_bps = sh.cfg.bitrate_bps;
                bc.fec_permille = sh.cfg.fec_permille;

                sh.acquire();
                sh.low_latency.store(false, .release);
                sh.audio_red.store(false, .release);
                sh.audio_pcm.store(false, .release);
                sh.tx_cipher = res.cipher;
                sh.release();
                sh.storePeer(from);
                _ = sh.session_gen.fetchAdd(1, .release);
                sh.desired_bitrate_bps.store(sh.cfg.bitrate_bps, .release);
                sh.desired_fec_permille.store(sh.cfg.fec_permille, .release);
                sh.audio_enabled.store(true, .release);
                sh.last_rx_us.store(c.qr_win_now_us(), .release);
                sh.nack_streak.store(0, .release);
                sh.last_owd_us.store(0, .release);
                sh.last_loss_permille.store(0, .release);
                sh.force_idr.store(true, .release);
                sh.has_client.store(true, .release);

                const resp_hdr = proto.wire.CommonHeader.init(
                    .handshake,
                    false,
                    false,
                    0,
                    @sizeOf(proto.crypto.HandshakeServerMsg),
                    cid,
                    0,
                    @truncate(c.qr_win_now_us()),
                );
                resp_hdr.encode(hs_tx_buf[0..proto.wire.COMMON_HEADER_SIZE]);
                @memcpy(
                    hs_tx_buf[proto.wire.COMMON_HEADER_SIZE .. proto.wire.COMMON_HEADER_SIZE + @sizeOf(proto.crypto.HandshakeServerMsg)],
                    std.mem.asBytes(&res.msg),
                );
                _ = c.qr_udp_send_to(sh.sock, &hs_tx_buf, proto.wire.COMMON_HEADER_SIZE + @sizeOf(proto.crypto.HandshakeServerMsg), &from);
                std.debug.print("[server] Client authenticated! cid=0x{x:0>8}, mode={s}\n", .{
                    cid, @tagName(rx_cipher.mode),
                });
                continue;
            }

            if (!has_rx_cipher or hdr.conn_id != rx_cipher.conn_id) continue;
            const opened = rx_cipher.openPacket(pkt, &plain_buf) catch continue;
            sh.last_rx_us.store(c.qr_win_now_us(), .release);

            // 0-RTT Connection Migration (lock-free atomic update!)
            if (from.ipv4_be != cur_peer.ipv4_be or from.port_be != cur_peer.port_be) {
                cur_peer = from;
                sh.storePeer(from);
            }

            switch (opened.header.packetType()) {
                .input => {
                    // Process discrete (keys/clicks) and motion events with COMPLETELY SEPARATE seq spaces
                    // so WAN jitter on mouse_abs NEVER poisons/drops redundant keystrokes or clicks!
                    const ev_sz = @sizeOf(proto.wire.InputEvent);
                    var off: usize = 0;
                    while (off + ev_sz <= opened.plaintext.len) : (off += ev_sz) {
                        const ev = std.mem.bytesToValue(proto.wire.InputEvent, opened.plaintext[off .. off + ev_sz]);
                        if (ev.kind == .mouse_rel) {
                            if (!motion.relative(opened.header.packet_seq, ev.seq)) continue;
                            latest_mouse_abs = null;
                            acc_rel_x +|= ev.x;
                            acc_rel_y +|= ev.y;
                            c.qr_win_note_mouse_motion();
                            continue;
                        }
                        const is_motion = (ev.kind == .mouse_abs or ev.kind == .mouse_wheel);
                        if (is_motion) {
                            if (has_motion_seq and @as(i32, @bitCast(ev.seq -% last_motion_seq)) <= 0) continue;
                            last_motion_seq = ev.seq;
                            has_motion_seq = true;
                        } else {
                            if (has_discrete_seq and @as(i32, @bitCast(ev.seq -% last_discrete_seq)) <= 0) continue;
                            last_discrete_seq = ev.seq;
                            has_discrete_seq = true;
                        }

                        if (ev.kind == .mouse_abs) {
                            if (!motion.absolute(opened.header.packet_seq)) continue;
                            acc_rel_x = 0;
                            acc_rel_y = 0;
                            latest_mouse_abs = ev;
                            c.qr_win_note_mouse_motion();
                        } else {
                            if (acc_rel_x != 0 or acc_rel_y != 0) {
                                c.qr_win_inject_mouse_rel(acc_rel_x, acc_rel_y);
                                acc_rel_x = 0;
                                acc_rel_y = 0;
                            }
                            if (latest_mouse_abs) |ma| {
                                if (ev.kind != .mouse_button or (ev.flags & 2) == 0) {
                                    c.qr_win_inject_mouse_abs(ma.x, ma.y);
                                }
                                latest_mouse_abs = null;
                            }
                            switch (ev.kind) {
                                .mouse_button => c.qr_win_inject_mouse_button_at(ev.code, (ev.flags & 1) != 0, (ev.flags & 2) != 0, ev.x, ev.y),
                                .mouse_wheel => c.qr_win_inject_mouse_wheel(ev.y, ev.x),
                                .key_down => c.qr_win_inject_key_scancode(ev.code, (ev.flags & 1) != 0, true),
                                .key_up => c.qr_win_inject_key_scancode(ev.code, (ev.flags & 1) != 0, false),
                                else => {},
                            }
                        }
                    }
                },
                .feedback => {
                    if (opened.plaintext.len == @sizeOf(proto.wire.FeedbackPayload)) {
                        const fb = std.mem.bytesToValue(proto.wire.FeedbackPayload, opened.plaintext[0..@sizeOf(proto.wire.FeedbackPayload)]);
                        const has_nack = (fb.nack_frame_id != 0);
                        const nack_dedup_us: u64 = if (bc.low_latency) 30_000 else 50_000;
                        // A broken prediction chain can generate redundant NACKs
                        // before the replacement IDR crosses the WAN; dedup within 30/50 ms.
                        if (has_nack and c.qr_win_now_us() -| last_nack_us < nack_dedup_us) continue;
                        // Keepalive reports during idle repeat the same video
                        // timestamp. They are not independent queue samples.
                        if (!has_nack and fb.loss_permille == 0 and last_feedback_echo == fb.echo_send_ts_us) continue;
                        last_feedback_echo = fb.echo_send_ts_us;
                        const act = bc.onFeedback(fb.queuing_delay_us, fb.loss_permille, fb.max_burst_loss, has_nack);
                        sh.last_owd_us.store(fb.queuing_delay_us, .release);
                        sh.last_loss_permille.store(fb.loss_permille, .release);
                        if (act.bitrate_changed) {
                            sh.desired_bitrate_bps.store(act.new_bitrate_bps, .release);
                        }
                        // Under standing bufferbloat (>35ms OWD) with 0% loss, drop FEC floor to 0%
                        // to slash Wi-Fi airtime PPS by ~35% and drain the router queue immediately!
                        const bloated = (fb.queuing_delay_us > 35_000 and fb.loss_permille == 0 and !has_nack);
                        const min_fec: u16 = if (bloated)
                            0
                        else if (bc.low_latency)
                            @max(sh.cfg.fec_permille, @as(u16, 250))
                        else
                            sh.cfg.fec_permille;
                        sh.desired_fec_permille.store(if (bloated) 0 else @max(min_fec, act.fec_permille), .release);
                        if (has_nack) {
                            const now = c.qr_win_now_us();
                            if (now -| last_nack_us >= nack_dedup_us) {
                                last_nack_us = now;
                                const prev_ns = sh.nack_streak.load(.acquire);
                                sh.nack_streak.store(@min(@as(u8, 8), prev_ns +| 1), .release);
                                sh.force_idr.store(true, .release);
                            }
                        } else if (fb.loss_permille == 0) {
                            sh.nack_streak.store(0, .release);
                        }
                    }
                },
                .control => {
                    if (opened.plaintext.len == @sizeOf(proto.wire.ControlPayload)) {
                        const ctrl = std.mem.bytesToValue(proto.wire.ControlPayload, opened.plaintext[0..@sizeOf(proto.wire.ControlPayload)]);
                        switch (ctrl.cmd) {
                            .set_chroma_444 => {
                                sh.desired_chroma_444.store(ctrl.arg0 != 0, .release);
                                sh.force_idr.store(true, .release);
                            },
                            .send_sas => {
                                _ = c.qr_win_send_sas();
                                std.debug.print("[server] Control: SendSAS (Ctrl+Alt+Del)\n", .{});
                            },
                            .force_idr => {
                                const prev_ns = sh.nack_streak.load(.acquire);
                                sh.nack_streak.store(@min(@as(u8, 8), prev_ns +| 1), .release);
                                sh.force_idr.store(true, .release);
                            },
                            .set_bitrate_kbps => {
                                if (ctrl.arg1 >= 1000 and ctrl.arg1 <= 100_000) {
                                    bc.target_bitrate_bps = ctrl.arg1 * 1000;
                                    sh.desired_bitrate_bps.store(bc.target_bitrate_bps, .release);
                                }
                            },
                            .set_audio => {
                                sh.audio_red.store(ctrl.arg1 & proto.wire.AUDIO_RED != 0, .release);
                                sh.audio_pcm.store(ctrl.arg1 & proto.wire.AUDIO_PCM16 != 0, .release);
                                sh.audio_enabled.store(ctrl.arg0 != 0, .release);
                                std.debug.print("[server] Control: Audio {s} ({s})\n", .{
                                    if (ctrl.arg0 != 0) "ON" else "OFF",
                                    if (ctrl.arg1 & proto.wire.AUDIO_PCM16 != 0) "PCM16 0-ns" else "Opus 5ms",
                                });
                            },
                            .set_low_latency => {
                                const on = (ctrl.arg0 != 0);
                                sh.low_latency.store(on, .release);
                                bc.low_latency = on;
                                if (on) {
                                    const cap_bps: u32 = if (ctrl.arg1 >= 2_000 and ctrl.arg1 <= 25_000) ctrl.arg1 * 1000 else 9_000_000;
                                    bc.max_bitrate_bps = cap_bps;
                                    bc.ceiling_bps = cap_bps;
                                    bc.has_ceiling = false;
                                    bc.target_bitrate_bps = @min(bc.target_bitrate_bps, @min(cap_bps, @as(u32, 7_000_000)));
                                    sh.desired_bitrate_bps.store(bc.target_bitrate_bps, .release);
                                    sh.desired_chroma_444.store(false, .release);
                                    sh.desired_fec_permille.store(@max(sh.cfg.fec_permille, @as(u16, 250)), .release);
                                    sh.force_idr.store(true, .release);
                                    std.debug.print("[server] Control: Ultra-Low-Latency ON (4:2:0, cap={d}Mbps, fec=25%, pace<=0.8ms)\n", .{cap_bps / 1_000_000});
                                } else {
                                    bc.max_bitrate_bps = 25_000_000;
                                    bc.ceiling_bps = 25_000_000;
                                    bc.has_ceiling = false;
                                    std.debug.print("[server] Control: Ultra-Low-Latency OFF\n", .{});
                                }
                            },
                            else => {},
                        }
                    }
                },
                .usb_stream => {
                    if (usb_stream) |us| {
                        const now_usb = c.qr_win_now_us();
                        us.onPacket(opened.plaintext, now_usb);
                        if (us.takeRemoteFin()) {
                            if (usb_bridge) |ub| c.qr_win_usb_bridge_close_client(ub);
                        }
                        if (usb_bridge) |ub| {
                            while (us.readableLen() > 0 and c.qr_win_usb_bridge_has_client(ub)) {
                                const rn = us.readBytes(&usb_io_buf);
                                if (rn == 0) break;
                                const wn = c.qr_win_usb_bridge_send(ub, &usb_io_buf, @intCast(rn));
                                if (wn < 0) break;
                            }
                        }
                    }
                },
                else => {},
            }
        }
        if (acc_rel_x != 0 or acc_rel_y != 0) {
            c.qr_win_inject_mouse_rel(acc_rel_x, acc_rel_y);
        }
        if (latest_mouse_abs) |ma| {
            c.qr_win_inject_mouse_abs(ma.x, ma.y);
        }
        // Immediately notify client of authoritative cursor pos & game rel-lock state (bypasses DXGI wait!)
        if (has_rx_cipher and sh.has_client.load(.acquire)) {
            const now_cursor = c.qr_win_now_us();
            const previous = cursor_lock.active;
            if (now_cursor -| last_lock_sample >= 4_000) {
                last_lock_sample = now_cursor;
                const state = cursor_lock.observe(c.qr_win_is_cursor_locked(), now_cursor);
                sh.cursor_locked.store(state, .release);
            }
            const rel_lock = cursor_lock.active;
            // The local pointer tracks movement. Repeat mode state for loss
            // recovery without echoing every 1 kHz mouse packet.
            if (previous != rel_lock or now_cursor -| last_cursor_sent >= 100_000) {
                last_cursor_sent = now_cursor;
                var cx: i16 = 0;
                var cy: i16 = 0;
                var cvis: bool = true;
                if (c.qr_win_get_cursor_info(&cx, &cy, &cvis)) {
                    const ch: proto.wire.CursorHeader = .{
                        .x = cx,
                        .y = cy,
                        .hotspot_x = 0,
                        .hotspot_y = 0,
                        .width = 0,
                        .height = 0,
                        .flags = (@as(u8, @intFromBool(cvis))) | (@as(u8, @intFromBool(rel_lock)) << 2),
                    };
                    // sub_flags bit 7 (0x80) selects disjoint epoch 1 in SessionCipher
                    const wlen = rx_cursor_cipher.sealPacket(&hs_tx_buf, .cursor, 0x80, @truncate(c.qr_win_now_us()), std.mem.asBytes(&ch)) catch 0;
                    if (wlen > 0) _ = c.qr_udp_send_to(sh.sock, &hs_tx_buf, @intCast(wlen), &cur_peer);
                }
            }
        }
        // QoS Tier-3 Localhost USB/IP TCP bridge <-> UsbStream (disjoint epoch 1, zero interference with video)
        if (has_rx_cipher and usb_bridge != null and usb_stream != null) {
            const ub = usb_bridge.?;
            const us = usb_stream.?;
            var new_conn = false;
            var closed = false;
            c.qr_win_usb_bridge_poll(ub, &new_conn, &closed);
            if (new_conn) {
                us.resetLocal(true);
                std.debug.print("[usb-bridge] Local usbip-win2 client connected -> UsbStream RESET\n", .{});
            }
            if (c.qr_win_usb_bridge_has_client(ub)) {
                while (us.writableLen() > 0) {
                    const take = @min(usb_io_buf.len, us.writableLen());
                    const rn = c.qr_win_usb_bridge_recv(ub, &usb_io_buf, @intCast(take));
                    if (rn > 0) {
                        _ = us.writeBytes(usb_io_buf[0..@intCast(rn)]);
                    } else if (rn < 0) {
                        us.requestFin();
                        break;
                    } else {
                        break;
                    }
                }
            }
            const now_usb = c.qr_win_now_us();
            for (0..4) |_| {
                const plen = us.popTxPacket(&usb_pkt_buf, now_usb) orelse break;
                const wlen = rx_cursor_cipher.sealPacket(&hs_tx_buf, .usb_stream, 0x80, @truncate(now_usb), usb_pkt_buf[0..plen]) catch break;
                _ = c.qr_udp_send_to(sh.sock, &hs_tx_buf, @intCast(wlen), &cur_peer);
            }
        }
    }
}

/// Dedicated WASAPI Loopback + Opus (RESTRICTED_LOWDELAY, 5ms, 160kbps) Audio TX thread.
/// Uses disjoint TX epoch 2 (sub_flags=0x40) so audio never blocks or contends with video or input.
fn audioTxThread(sh: *SharedSession) void {
    c.qr_win_audio_boost_thread();
    const audio = c.qr_win_audio_create() orelse {
        std.debug.print("[audio] WASAPI loopback init failed; audio streaming disabled\n", .{});
        return;
    };
    defer c.qr_win_audio_destroy(audio);

    var tx_buf: [proto.wire.MAX_UDP_PACKET_BYTES]u8 = undefined;
    var previous: [c.QR_AUDIO_MAX_PACKET]u8 = undefined;
    var previous_len: usize = 0;
    var previous_reset = false;
    var payload_buf: [@sizeOf(proto.wire.AudioHeader) + 2 * c.QR_AUDIO_MAX_PACKET + 2]u8 = undefined;
    var local_gen: u32 = 0;
    var audio_cipher: proto.crypto.SessionCipher = undefined;
    var audio_peer: c.QrPeerAddr = .{ .ipv4_be = 0, .port_be = 0 };
    var audio_seq: u32 = 1;
    var force_reset: bool = true;
    var capturing = false;

    while (sh.running.load(.monotonic)) {
        const now = c.qr_win_now_us();
        const last_rx = sh.last_rx_us.load(.acquire);
        const active = sh.has_client.load(.acquire) and
            sh.audio_enabled.load(.acquire) and
            (last_rx != 0 and (now -| last_rx) < 5_000_000);

        if (!active) {
            if (capturing) c.qr_win_audio_suspend(audio);
            capturing = false;
            force_reset = true;
            c.qr_win_sleep_us(25_000);
            continue;
        }

        const gen = sh.session_gen.load(.acquire);
        if (gen != local_gen) {
            sh.acquire();
            audio_cipher = sh.tx_cipher;
            audio_cipher.tx_epoch = 2; // Disjoint nonce space (video=0, cursor/usb=1, audio=2)
            sh.release();
            audio_peer = sh.loadPeer();
            local_gen = gen;
            audio_seq = 1;
            if (capturing) c.qr_win_audio_suspend(audio);
            force_reset = true;
        } else {
            audio_peer = sh.loadPeer();
        }

        capturing = true;
        // Drain all ready 5ms Opus frames immediately
        var sent_any = false;
        var iter: usize = 0;
        const use_pcm = sh.audio_pcm.load(.acquire);
        while (iter < 8) : (iter += 1) {
            var stream_reset = false;
            const frame_len = c.qr_win_audio_poll_frame(
                audio,
                use_pcm,
                payload_buf[@sizeOf(proto.wire.AudioHeader)..].ptr,
                c.QR_AUDIO_MAX_PACKET,
                &stream_reset,
            );
            if (frame_len <= 0) break;

            const is_reset = stream_reset or force_reset;
            force_reset = false;
            const audio_bloated = (sh.last_owd_us.load(.acquire) > 45_000 and sh.last_loss_permille.load(.acquire) == 0);
            const redundant = !use_pcm and !is_reset and !audio_bloated and previous_len != 0 and sh.audio_red.load(.acquire);
            const ah: proto.wire.AudioHeader = .{
                .seq = audio_seq,
                .flags = if (use_pcm)
                    (if (is_reset) @as(u8, 2) else 0)
                else if (is_reset)
                    3
                else if (redundant)
                    (if (previous_reset) @as(u8, 13) else 5)
                else
                    1,
                .channels = c.QR_AUDIO_CHANNELS,
                .frame_samples = c.QR_AUDIO_FRAME_SAMPLES,
            };
            audio_seq +%= 1;

            @memcpy(payload_buf[0..@sizeOf(proto.wire.AudioHeader)], std.mem.asBytes(&ah));
            const n: usize = @intCast(frame_len);
            var total_plain = @sizeOf(proto.wire.AudioHeader) + n;
            if (redundant) {
                @memcpy(payload_buf[total_plain..][0..previous_len], previous[0..previous_len]);
                total_plain += previous_len;
                std.mem.writeInt(u16, payload_buf[total_plain..][0..2], @intCast(n), .little);
                total_plain += 2;
            }
            if (!use_pcm) {
                @memcpy(previous[0..n], payload_buf[@sizeOf(proto.wire.AudioHeader)..][0..n]);
                previous_len = n;
                previous_reset = is_reset;
            } else {
                previous_len = 0;
            }
            const ts: u32 = @truncate(c.qr_win_now_us());
            const wlen = audio_cipher.sealPacket(&tx_buf, .audio, 0x40, ts, payload_buf[0..total_plain]) catch break;
            _ = c.qr_udp_send_to(sh.sock, &tx_buf, @intCast(wlen), &audio_peer);
            sent_any = true;
        }

        // Event-driven on Win11, retain the timer fallback for older endpoints.
        if (iter < 8 and !c.qr_win_audio_wait(audio))
            c.qr_win_sleep_us(if (sent_any) 3_500 else 5_000);
    }
}

pub fn main(init: std.process.Init) !void {
    const io = init.io;
    const arena = init.arena.allocator();
    const args = try init.minimal.args.toSlice(arena);
    const cfg = parseArgs(args);

    if (cfg.show_help) {
        std.debug.print(
            \\QuickRemote Ultra-Low-Latency Windows Host (DXGI + NVENC + WASAPI/Opus)
            \\
            \\Usage: quickremote-host.exe [options]
            \\
            \\Options:
            \\  --port <n>            UDP listen port (default: 47990)
            \\  --bitrate <mbps>      Initial target bitrate in Mbps (default: 10)
            \\  --fec <pct>           RS-FEC parity percentage 0..30 (default: 20)
            \\  --fps <n>             Target capture/encode FPS (default: 60)
            \\  --444 / --420         Initial HEVC chroma mode (default: --444)
            \\  --slices <n>          NVENC slices per frame 1..16 (default: 1)
            \\  --keygen <prefix>     Generate X25519 keypair (<prefix>.key / <prefix>.pub)
            \\  --key <path>          Server private key path
            \\  --client-key <path>   Authorized client public key path
            \\  --rendezvous <ip>     Optional UDP hole-punching rendezvous server IPv4
            \\  --rendezvous-port <n> Rendezvous UDP port (default: 47991)
            \\  --room <id>           Shared rendezvous room ID
            \\  --usb-port <n>        Localhost USB/IP bridge TCP port (default: 3240, 0=off)
            \\  --self-test           Run local DXGI+NVENC encode self-test
            \\  -h, --help            Show this help message
            \\
        , .{});
        return;
    }

    if (cfg.keygen_prefix) |prefix| {
        const kp = try proto.keyfile.generateAndSaveKeyPair(io, arena, prefix);
        const pub_hex = proto.keyfile.encodeHex(kp.public_key);
        std.debug.print("[keygen] Saved {s}.key and {s}.pub\n[keygen] Public key: {s}\n", .{ prefix, prefix, pub_hex });
        return;
    }

    if (cfg.self_test) {
        try runSelfTest(io, cfg);
        return;
    }

    const server_static = if (cfg.key_arg) |k|
        try proto.keyfile.loadKeyPair(io, k)
    else
        proto.crypto.KeyPair.generateDeterministic(DEV_SERVER_SEED);
    const allowed_client_pub = if (cfg.client_key_arg) |k|
        try proto.keyfile.loadKey32(io, k)
    else
        proto.crypto.KeyPair.generateDeterministic(DEV_CLIENT_SEED).public_key;

    _ = c.qr_win_switch_input_desktop();
    c.qr_win_set_low_latency_priority();

    var enc_cfg: c.QrEncoderConfig = .{
        .width = 0,
        .height = 0,
        .fps = cfg.fps,
        .bitrate_bps = cfg.bitrate_bps,
        .chroma_444 = cfg.chroma_444,
        .num_slices = cfg.num_slices,
    };
    var width: u32 = 0;
    var height: u32 = 0;
    const eng = c.qr_engine_create(&enc_cfg, &width, &height) orelse return error.EngineInitFailed;
    defer c.qr_engine_destroy(eng);

    const sock = c.qr_udp_bind(cfg.port) orelse return error.UdpBindFailed;
    defer c.qr_udp_close(sock);

    var shared: SharedSession = .{
        .io = io,
        .sock = sock,
        .cfg = cfg,
        .width = width,
        .height = height,
        .server_static = server_static,
        .allowed_client_pub = allowed_client_pub,
    };
    if (cfg.rendezvous_host) |rvz_h| {
        if (cfg.room) |room| {
            var rvz_peer: c.QrPeerAddr = undefined;
            if (c.qr_udp_parse_ipv4(rvz_h.ptr, cfg.rendezvous_port, &rvz_peer)) {
                shared.has_rendezvous = true;
                shared.rvz_peer = rvz_peer;
                shared.rvz_room_hash = proto.keyfile.hashRoomId(room);
            }
        }
    }
    shared.desired_chroma_444.store(cfg.chroma_444, .monotonic);
    shared.desired_bitrate_bps.store(cfg.bitrate_bps, .monotonic);
    shared.desired_fec_permille.store(cfg.fec_permille, .monotonic);

    // Spawn dedicated low-latency Input/RX thread and WASAPI Audio/Opus TX thread
    const rx_thread = try std.Thread.spawn(.{}, rxInputThread, .{&shared});
    const audio_thread = try std.Thread.spawn(.{}, audioTxThread, .{&shared});
    defer {
        shared.running.store(false, .release);
        audio_thread.join();
        rx_thread.join();
    }

    const pub_hex = proto.keyfile.encodeHex(server_static.public_key);
    std.debug.print("[server] Listening on UDP :{d} | RTX 3080 {d}x{d} @{d}fps P1 4:4:4={} bitrate={d}Mbps fec={d}% keys={s} pub={s}...\n", .{
        cfg.port,
        width,
        height,
        cfg.fps,
        cfg.chroma_444,
        cfg.bitrate_bps / 1_000_000,
        cfg.fec_permille / 10,
        if (cfg.key_arg != null) "custom" else "dev",
        pub_hex[0..12],
    });

    // Zero-Alloc steady-state TX, USO burst & FEC buffers
    var tx_buf: [proto.wire.MAX_UDP_PACKET_BYTES]u8 = undefined;
    var shard_pkt_buf: [proto.wire.MAX_UDP_PACKET_BYTES]u8 = undefined;
    var uso_buf: [16 * proto.wire.MAX_UDP_PACKET_BYTES]u8 = undefined;
    var data_shards_mem: [2][SHARD_PAYLOAD_BYTES]u8 = undefined;
    var parity_shards_mem: [proto.fec.MAX_PARITY_SHARDS][SHARD_PAYLOAD_BYTES]u8 = undefined;
    var data_ptrs: [proto.fec.MAX_DATA_SHARDS][]const u8 = undefined;
    var parity_ptrs: [proto.fec.MAX_PARITY_SHARDS][]u8 = undefined;

    var local_gen: u32 = 0;
    var local_cipher: proto.crypto.SessionCipher = undefined;
    var local_peer: c.QrPeerAddr = .{ .ipv4_be = 0, .port_be = 0 };
    var applied_bitrate: u32 = cfg.bitrate_bps;
    var last_br_reconfig_us: u64 = 0;
    var applied_chroma_444: bool = cfg.chroma_444;
    var applied_low_latency: bool = false;
    var last_sent_cur_vis: bool = true;
    var frame_id: u32 = 0;
    var refine_remaining: u8 = 0;
    var stat_start_us: u64 = c.qr_win_now_us();
    var stat_frames: u32 = 0;
    var stat_enc_sum_us: u64 = 0;
    var stat_enc_max_us: u32 = 0;
    var stat_pace_sum_us: u64 = 0;
    var stat_bytes_sum: u64 = 0;

    var display_awake: bool = false;
    var access_lost_streak: u32 = 0;
    var cap_err_streak: u32 = 0;
    var idr_wait_start_us: u64 = 0;
    var idr_reacquired: bool = false;
    var last_wake_us: u64 = 0;
    var last_video_tx_us: u64 = 0;

    while (true) {
        const now_loop = c.qr_win_now_us();
        const last_rx = shared.last_rx_us.load(.acquire);
        const client_timed_out = (last_rx != 0 and (now_loop -| last_rx) >= 15_000_000);
        if (!shared.has_client.load(.acquire) or client_timed_out) {
            if (client_timed_out and shared.has_client.swap(false, .acq_rel)) {
                std.debug.print("[server] Client idle timeout (15s) -> pausing capture & releasing display wake lock\n", .{});
            }
            if (display_awake) {
                c.qr_win_set_display_awake(false);
                display_awake = false;
            }
            access_lost_streak = 0;
            cap_err_streak = 0;
            idr_wait_start_us = 0;
            idr_reacquired = false;
            c.qr_win_sleep_us(20_000);
            continue;
        }
        if (!display_awake) {
            c.qr_win_set_display_awake(true);
            display_awake = true;
            last_wake_us = now_loop;
        }

        // Refresh local cipher only on handshake; peer refresh is 1-ns lock-free atomic!
        const gen = shared.session_gen.load(.acquire);
        if (gen != local_gen) {
            shared.acquire();
            local_cipher = shared.tx_cipher;
            shared.release();
            local_peer = shared.loadPeer();
            local_gen = gen;
            frame_id = 0;
        } else {
            local_peer = shared.loadPeer();
        }

        // Apply dynamic 4:4:4 <-> 4:2:0 chroma & ULL CBR/VBR switches (avoid double NVENC reinit when both flip)
        var want_idr = shared.force_idr.swap(false, .acq_rel);
        const want_444 = shared.desired_chroma_444.load(.acquire);
        const want_ull = shared.low_latency.load(.acquire);
        if (want_444 != applied_chroma_444) {
            // Update RC mode before chroma reinit so NVENC initializes once with target RC + chroma!
            if (want_ull != applied_low_latency) {
                if (c.qr_engine_set_low_latency(eng, want_ull)) applied_low_latency = want_ull;
            }
            if (c.qr_engine_set_chroma_444(eng, want_444)) {
                applied_chroma_444 = want_444;
                want_idr = true;
            }
        } else if (want_ull != applied_low_latency) {
            if (c.qr_engine_set_low_latency(eng, want_ull)) {
                applied_low_latency = want_ull;
                want_idr = true;
            }
        }

        // Apply dynamic OWD congestion control bitrate updates:
        // Fast downward reaction (250ms, >=10% or >=300kbps) to drain queues, calm upward probes
        // (1500ms, >=15% or >=1.2Mbps) so nvEncReconfigureEncoder never stalls 3D camera panning!
        const want_br = shared.desired_bitrate_bps.load(.acquire);
        if (want_br != applied_bitrate) {
            const diff_br = if (want_br > applied_bitrate) want_br - applied_bitrate else applied_bitrate - want_br;
            const is_drop = want_br < applied_bitrate;
            const threshold = if (is_drop)
                @max(@as(u32, 300_000), applied_bitrate / 10)
            else
                @max(@as(u32, 1_200_000), (applied_bitrate * 3) / 20);
            const min_interval_us: u64 = if (is_drop) 250_000 else 1_500_000;
            const now_br = c.qr_win_now_us();
            if (diff_br >= threshold and (now_br - last_br_reconfig_us >= min_interval_us)) {
                if (c.qr_engine_set_bitrate(eng, want_br)) {
                    applied_bitrate = want_br;
                    last_br_reconfig_us = now_br;
                }
            }
        }

        // Under extreme shared Wi-Fi congestion (OWD > 75ms even at <= 1.6 Mbps), gently cap video cadence
        // to ~30 fps to cut airtime PPS in half so router queues drain instead of ballooning to 200-300ms!
        if (!want_idr and applied_bitrate <= 1_600_000 and shared.last_owd_us.load(.acquire) > 75_000) {
            const since_tx = c.qr_win_now_us() -| last_video_tx_us;
            if (since_tx < 33_000) {
                c.qr_win_sleep_us(@intCast(@min(@as(u64, 8_000), 33_000 - since_tx)));
                continue;
            }
        }

        // Event-driven DXGI capture + NVENC P1 Async encode (zero busy-wait)
        var frame: c.QrEncodedFrame = undefined;
        var cur = std.mem.zeroes(c.QrCursorState);
        // A 16 ms timeout is shorter than a 60 Hz frame. Do not refine
        // between normal frames or during a game with a locked pointer.
        const capture_wait: u32 = if (want_idr or shared.cursor_locked.load(.acquire)) 16 else 35;
        var cap_st = c.qr_engine_capture_and_encode(eng, capture_wait, want_idr, &frame, &cur);

        if (cap_st == c.QR_CAP_ACCESS_LOST) {
            cap_err_streak = 0;
            const now_al = c.qr_win_now_us();
            if (now_al -| last_wake_us >= 800_000) {
                c.qr_win_wake_display();
                last_wake_us = now_al;
            }
            if (!c.qr_engine_reacquire_duplication(eng)) {
                access_lost_streak += 1;
                if (access_lost_streak >= 30) {
                    std.debug.print("[server] DXGI duplication lost for 3s -> exiting for clean service respawn\n", .{});
                    return error.DuplicationLost;
                }
                c.qr_win_sleep_us(100_000);
            } else {
                access_lost_streak = 0;
            }
            _ = shared.desktop_gen.fetchAdd(1, .release);
            shared.force_idr.store(true, .release);
            continue;
        }
        access_lost_streak = 0;
        if (cap_st == c.QR_CAP_TIMEOUT) {
            cap_err_streak = 0;
            // Progressive VFR Refinement: send 2 crisp P-frames after motion stops, then 0 bps idle
            if (want_idr) {
                // If monitor just woke or desktop is static with staging_valid=false, nudge DWM for a frame!
                const now_to = c.qr_win_now_us();
                if (idr_wait_start_us == 0) idr_wait_start_us = now_to;
                if (now_to -| last_wake_us >= 500_000) {
                    c.qr_win_wake_display();
                    last_wake_us = now_to;
                }
                if (!idr_reacquired and now_to -| idr_wait_start_us >= 2_000_000) {
                    idr_reacquired = true;
                    std.debug.print("[server] Initial IDR stalled >2s -> reacquiring DXGI duplication\n", .{});
                    _ = c.qr_engine_reacquire_duplication(eng);
                    _ = shared.desktop_gen.fetchAdd(1, .release);
                }
                if (now_to -| idr_wait_start_us >= 4_500_000) {
                    std.debug.print("[server] Initial IDR stalled >4.5s -> exiting for clean service respawn\n", .{});
                    return error.CaptureStalled;
                }
                shared.force_idr.store(true, .release);
                continue;
            }
            if (refine_remaining > 0 and !shared.cursor_locked.load(.acquire)) {
                refine_remaining -= 1;
                cur = std.mem.zeroes(c.QrCursorState);
                cap_st = c.qr_engine_encode_current_staging(eng, false, &frame);
                if (cap_st != c.QR_CAP_OK_FRAME) {
                    shared.force_idr.store(true, .release);
                    continue;
                }
            } else {
                continue;
            }
        } else if (cap_st == c.QR_CAP_OK_FRAME) {
            cap_err_streak = 0;
            idr_wait_start_us = 0;
            idr_reacquired = false;
            // Skip static VFR refinement frames when GPU encode is already contended (>4ms)
            refine_remaining = if (shared.low_latency.load(.acquire) or frame.encode_us >= 4_000) 0 else 2;
        }
        if (cap_st == c.QR_CAP_ERROR) {
            cap_err_streak += 1;
            if (cap_err_streak == 1 or (cap_err_streak % 25) == 0) {
                std.debug.print("[server] Capture/encode error (streak={d})\n", .{cap_err_streak});
            }
            if (cap_err_streak >= 100) {
                std.debug.print("[server] Capture/encode error streak={d} -> exiting for clean service respawn\n", .{cap_err_streak});
                return error.CaptureEngineError;
            }
            shared.force_idr.store(true, .release);
            c.qr_win_sleep_us(10_000);
            continue;
        }

        // Priority Tier 0: Cursor visibility & chunked BGRA shape bypass pacing.
        // Skip pure position-only packets because the client tracks its 0ms HW cursor locally!
        const cur_vis_changed = (cur.pos_changed and cur.visible != last_sent_cur_vis);
        if (cur.shape_changed or cur_vis_changed) {
            last_sent_cur_vis = cur.visible;
            const now_us: u32 = @truncate(c.qr_win_now_us());
            const ch: proto.wire.CursorHeader = .{
                .x = cur.x,
                .y = cur.y,
                .hotspot_x = cur.hotspot_x,
                .hotspot_y = cur.hotspot_y,
                .width = cur.width,
                .height = cur.height,
                .flags = (@as(u8, @intFromBool(cur.visible))) |
                    (@as(u8, @intFromBool(cur.shape_changed)) << 1) |
                    (@as(u8, @intFromBool(shared.cursor_locked.load(.acquire))) << 2),
            };
            // sub_flags = 0: CursorHeader (position / visibility / shape metadata)
            const wlen = local_cipher.sealPacket(&tx_buf, .cursor, 0, now_us, std.mem.asBytes(&ch)) catch 0;
            if (wlen > 0) _ = c.qr_udp_send_to(sock, &tx_buf, @intCast(wlen), &local_peer);

            // sub_flags = 1: Cursor BGRA shape chunks ([u16 chunk_offset_bytes || chunk_bytes])
            if (cur.shape_changed and cur.shape_rgba != null and cur.shape_rgba_len > 0 and cur.shape_rgba_len <= 128 * 128 * 4) {
                const shape = cur.shape_rgba[0..cur.shape_rgba_len];
                const max_c: usize = 1024;
                var off: usize = 0;
                while (off < shape.len) : (off += max_c) {
                    const take = @min(max_c, shape.len - off);
                    const off_u16: u16 = @intCast(off);
                    @memcpy(shard_pkt_buf[0..2], std.mem.asBytes(&off_u16));
                    @memcpy(shard_pkt_buf[2 .. 2 + take], shape[off .. off + take]);
                    const cwlen = local_cipher.sealPacket(&tx_buf, .cursor, 1, now_us, shard_pkt_buf[0 .. 2 + take]) catch continue;
                    _ = c.qr_udp_send_to(sock, &tx_buf, @intCast(cwlen), &local_peer);
                }
            }
        }

        if (cap_st == c.QR_CAP_OK_CURSOR_ONLY) {
            cap_err_streak = 0;
            if (want_idr) {
                const now_co = c.qr_win_now_us();
                if (idr_wait_start_us == 0) idr_wait_start_us = now_co;
                shared.force_idr.store(true, .release);
                if (now_co -| idr_wait_start_us >= 4_500_000) {
                    std.debug.print("[server] Capture stuck cursor-only waiting for IDR >4.5s -> exiting for clean service respawn\n", .{});
                    return error.CaptureStalled;
                }
            }
            continue;
        }

        defer c.qr_engine_unlock_bitstream(eng);
        const bs = frame.bitstream[0..frame.bitstream_len];

        // Prefix 4-byte exact bitstream length; split large frames (> 96 shards) into independently protected RS-FEC blocks.
        const total_payload_len = 4 + bs.len;
        const total_data_pkts = (total_payload_len + SHARD_PAYLOAD_BYTES - 1) / SHARD_PAYLOAD_BYTES;
        if (bs.len == 0 or total_data_pkts > proto.assembler.FecFrameAssembler.MAX_BLOCKS * proto.fec.MAX_DATA_SHARDS) {
            // NVENC has advanced its DPB even though the receiver never saw this frame.
            shared.force_idr.store(true, .release);
            refine_remaining = 0;
            c.qr_win_sleep_us(16_000);
            continue;
        }

        const is_ull = shared.low_latency.load(.acquire);
        const cur_owd = shared.last_owd_us.load(.acquire);
        const cur_loss = shared.last_loss_permille.load(.acquire);
        const bloat_shed = (cur_owd > 35_000 and cur_loss == 0);
        // Only engage 50%-loss Storm IDR when OWD is NOT bloated (<45ms) and IDR is compact (<=48 shards):
        // dumping 2x parity into an already-congested 200-300ms Wi-Fi queue worsens bufferbloat!
        const storm_idr = frame.is_idr and
            (shared.nack_streak.load(.acquire) >= 2) and
            (cur_owd < 45_000) and
            (total_data_pkts <= proto.assembler.FecFrameAssembler.MAX_STORM_SHARDS);
        if (storm_idr) shared.nack_streak.store(0, .release);
        // Under severe packet-loss storms (consecutive NACKs), split recovery IDR into <=16-shard
        // blocks with up to 100% parity (k<=16, p=k -> survives 50% random/alternating UDP loss!).
        const num_blocks = proto.assembler.FecFrameAssembler.blockCount(total_data_pkts, storm_idr);
        const raw_fec = shared.desired_fec_permille.load(.acquire);
        const base_fec_permille = if (bloat_shed) @as(u16, 0) else if (is_ull) @max(raw_fec, @as(u16, 250)) else raw_fec;
        // Protect recovery IDRs with extra parity; when bloated with 0% loss, skip P-frame FEC entirely (-35% PPS!)
        const fec_permille: u16 = if (storm_idr)
            1000
        else if (frame.is_idr and bloat_shed)
            150
        else if (frame.is_idr and base_fec_permille > 0)
            @min(@as(u16, 350), base_fec_permille + base_fec_permille / 2)
        else
            base_fec_permille;
        const len_bytes: [4]u8 = @bitCast(@as(u32, @intCast(bs.len)));

        const fid = frame_id;
        frame_id +%= 1;

        const video_plain_len = proto.wire.VIDEO_HEADER_SIZE + SHARD_PAYLOAD_BYTES;
        const video_wire_len = proto.wire.COMMON_HEADER_SIZE + video_plain_len +
            (if (local_cipher.mode == .aegis_256_x2) proto.wire.AEAD_TAG_SIZE else 0);
        const total_est_pkts = total_data_pkts + (if (fec_permille > 0)
            @min(num_blocks * proto.fec.MAX_PARITY_SHARDS, (total_data_pkts * fec_permille + 999) / 1000 + num_blocks * 2)
        else
            0);
        const burst = @min(@as(usize, 16), proto.congestion.burstSizeForMode(total_est_pkts, applied_bitrate, frame.is_idr, is_ull));
        const num_bursts = (total_est_pkts + burst - 1) / burst;
        const pace_gap_us = proto.congestion.pacingGapUsForMode(applied_bitrate, burst * video_wire_len, if (num_bursts > 1) num_bursts - 1 else 0, frame.is_idr, is_ull);
        // Never collapse pacing to 0 us on slow encodes or tail of IDRs: blasting an unpaced burst
        // into Wi-Fi overflows the AP queue and triggers a multi-10ms IDR recovery freeze!
        const pace_soft_budget_us: u64 = if (frame.is_idr)
            (if (is_ull) @as(u64, 4_000) else @as(u64, 7_000))
        else if (is_ull)
            800
        else
            2_200;
        const pace_floor_gap_us: u32 = if (frame.is_idr) 250 else 150;
        var uso_count: usize = 0;
        var burst_ts_us: u32 = 0;
        var global_shard_idx: usize = 0;
        const pace_t0 = c.qr_win_now_us();

        for (0..num_blocks) |bi| {
            const rem_data = total_data_pkts - global_shard_idx;
            const blocks_left = num_blocks - bi;
            const data_pkts = (rem_data + blocks_left - 1) / blocks_left;
            const use_fec = (fec_permille > 0);
            const min_parity: usize = if (storm_idr)
                @min(proto.fec.MAX_PARITY_SHARDS, data_pkts)
            else if (frame.is_idr)
                (if (bloat_shed) 2 else if (is_ull) 5 else 4)
            else
                (if (is_ull) 3 else 2);
            const parity_pkts: usize = if (use_fec)
                @min(proto.fec.MAX_PARITY_SHARDS, @max(min_parity, (data_pkts * fec_permille + 999) / 1000))
            else
                0;

            for (0..data_pkts) |di| {
                const g_idx = global_shard_idx + di;
                const start = g_idx * SHARD_PAYLOAD_BYTES;
                // Zero-copy interior shard borrow directly from locked NVENC bitstream!
                if (g_idx > 0 and start + SHARD_PAYLOAD_BYTES <= total_payload_len) {
                    data_ptrs[di] = bs[start - 4 ..][0..SHARD_PAYLOAD_BYTES];
                    continue;
                }
                var dst = &data_shards_mem[@intFromBool(g_idx != 0)];
                // Only the prefix and partial tail need staging. Zero
                // padding participates in parity, including one-shard frames.
                const prefix: usize = if (g_idx == 0) 4 else 0;
                if (prefix != 0) @memcpy(dst[0..4], &len_bytes);
                const bs_start = start -| 4;
                const take = @min(SHARD_PAYLOAD_BYTES - prefix, bs.len - bs_start);
                @memcpy(dst[prefix..][0..take], bs[bs_start..][0..take]);
                @memset(dst[prefix + take ..], 0);
                data_ptrs[di] = dst;
            }
            if (use_fec) {
                for (0..parity_pkts) |pi| parity_ptrs[pi] = &parity_shards_mem[pi];
                proto.fec.encodeParity(data_ptrs[0..data_pkts], parity_ptrs[0..parity_pkts]) catch {};
            }

            const block_meta = proto.assembler.FecFrameAssembler.encodeBlockMeta(bi, num_blocks);
            const block_total = data_pkts + parity_pkts;
            for (0..block_total) |idx| {
                const slot = uso_buf[uso_count * video_wire_len .. (uso_count + 1) * video_wire_len];
                const vh: proto.wire.VideoHeader = .{
                    .frame_id = fid,
                    .pkt_idx = @intCast(idx),
                    .data_pkts = @intCast(data_pkts),
                    .parity_pkts = @intCast(parity_pkts),
                    .frame_flags = .{
                        .chroma_444 = applied_chroma_444,
                        .idr = frame.is_idr,
                        .intra_refresh = false,
                    },
                    .ltr_slot = 0,
                    .slice_offset = block_meta,
                };
                vh.encode(slot[proto.wire.COMMON_HEADER_SIZE .. proto.wire.COMMON_HEADER_SIZE + proto.wire.VIDEO_HEADER_SIZE]);

                const src_slice: []const u8 = if (idx < data_pkts)
                    data_ptrs[idx]
                else
                    parity_ptrs[idx - data_pkts];
                const chunk_len = proto.assembler.FecFrameAssembler.shardLength(total_payload_len, global_shard_idx + idx, parity_pkts);
                @memcpy(slot[proto.wire.COMMON_HEADER_SIZE + proto.wire.VIDEO_HEADER_SIZE ..][0..chunk_len], src_slice[0..chunk_len]);

                // A USO batch shares one send time. The client samples
                // the first arrival per frame, including after shard loss.
                if (uso_count == 0) burst_ts_us = @truncate(c.qr_win_now_us());
                const sealed_len = local_cipher.sealPacketInPlace(
                    slot,
                    .video,
                    0,
                    burst_ts_us,
                    proto.wire.VIDEO_HEADER_SIZE + chunk_len,
                ) catch continue;
                if (chunk_len < SHARD_PAYLOAD_BYTES) {
                    // USO batches require equal strides. Flush the full prefix first.
                    if (uso_count != 0) _ = c.qr_udp_send_uso_batch(sock, &uso_buf, @intCast(video_wire_len), @intCast(uso_count), &local_peer);
                    _ = c.qr_udp_send_to(sock, slot.ptr, @intCast(sealed_len), &local_peer);
                    uso_count = 0;
                    continue;
                }
                uso_count += 1;

                const is_last = (bi + 1 == num_blocks and idx + 1 == block_total);
                if (uso_count == burst or is_last) {
                    const sent_bytes = c.qr_udp_send_uso_batch(sock, &uso_buf, @intCast(video_wire_len), @intCast(uso_count), &local_peer);
                    const expected_bytes: i32 = @intCast(video_wire_len * uso_count);
                    if (sent_bytes < expected_bytes) {
                        // Back off slightly on socket congestion instead of flooding further bursts
                        c.qr_win_sleep_us(200);
                    }
                    uso_count = 0;
                    if (!is_last and pace_gap_us > 0) {
                        const elapsed_pace = c.qr_win_now_us() -| pace_t0;
                        const gap = if (elapsed_pace < pace_soft_budget_us)
                            pace_gap_us
                        else
                            @min(pace_gap_us, pace_floor_gap_us);
                        if (gap > 0) c.qr_win_sleep_us(gap);
                    }
                }
            }
            global_shard_idx += data_pkts;
        }
        last_video_tx_us = c.qr_win_now_us();
        const pace_us = last_video_tx_us -| pace_t0;
        stat_frames += 1;
        stat_enc_sum_us += frame.encode_us;
        if (frame.encode_us > stat_enc_max_us) stat_enc_max_us = frame.encode_us;
        stat_pace_sum_us += pace_us;
        stat_bytes_sum += bs.len;
        const stat_now = last_video_tx_us;
        if (stat_now -| stat_start_us >= 5_000_000 and stat_frames >= 30) {
            const dur_s = @as(f64, @floatFromInt(stat_now -| stat_start_us)) / 1_000_000.0;
            const fps_f = @as(f64, @floatFromInt(stat_frames)) / dur_s;
            const enc_avg = @as(f64, @floatFromInt(stat_enc_sum_us)) / @as(f64, @floatFromInt(stat_frames)) / 1000.0;
            const enc_max = @as(f64, @floatFromInt(stat_enc_max_us)) / 1000.0;
            const pace_avg = @as(f64, @floatFromInt(stat_pace_sum_us)) / @as(f64, @floatFromInt(stat_frames)) / 1000.0;
            const kb_avg = @as(f64, @floatFromInt(stat_bytes_sum)) / @as(f64, @floatFromInt(stat_frames)) / 1024.0;
            std.debug.print("[stats] {d:.1}fps 4:4:4={} br={d}M enc={d:.2}ms(max {d:.2}ms) pace={d:.2}ms frame={d:.1}KB\n", .{
                fps_f, applied_chroma_444, applied_bitrate / 1_000_000, enc_avg, enc_max, pace_avg, kb_avg,
            });
            stat_start_us = stat_now;
            stat_frames = 0;
            stat_enc_sum_us = 0;
            stat_enc_max_us = 0;
            stat_pace_sum_us = 0;
            stat_bytes_sum = 0;
        }
    }
}
