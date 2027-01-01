const std = @import("std");
const wire = @import("wire.zig");

const X25519 = std.crypto.dh.X25519;
const Blake2s256 = std.crypto.hash.blake2.Blake2s256;
const HmacBlake2s = std.crypto.auth.hmac.Hmac(Blake2s256);
const Aes256Gcm = std.crypto.aead.aes_gcm.Aes256Gcm;
const Aegis256X2 = std.crypto.aead.aegis.Aegis256X2;

pub const PROTOCOL_NAME = "Noise_IK_25519_AEGIS256X2_BLAKE2s_QuickRemote_v1";

pub const KeyPair = X25519.KeyPair;
pub const PublicKey = [X25519.public_length]u8;
pub const SecretKey = [X25519.secret_length]u8;
pub const SymmetricKey = [32]u8;

pub const Direction = enum(u8) {
    client_to_server = 0x01,
    server_to_client = 0x02,
};

pub const CipherMode = enum(u8) {
    aegis_256_x2 = 0,
    plaintext_vpn = 1,
};

pub const HandshakeClientMsg = extern struct {
    ephemeral_pub: PublicKey,
    encrypted_static_pub: PublicKey,
    static_tag: [16]u8,
    encrypted_caps: [8]u8,
    caps_tag: [16]u8,

    comptime {
        if (@sizeOf(HandshakeClientMsg) != 104) @compileError("Unexpected HandshakeClientMsg size");
    }
};

pub const HandshakeServerMsg = extern struct {
    ephemeral_pub: PublicKey,
    encrypted_resp: [12]u8,
    resp_tag: [16]u8,

    comptime {
        if (@sizeOf(HandshakeServerMsg) != 60) @compileError("Unexpected HandshakeServerMsg size");
    }
};

pub const ClientCaps = extern struct {
    version: u16 = 1,
    requested_mode: CipherMode = .aegis_256_x2,
    flags: u8 = 0,
    mtu: u16 = wire.DEFAULT_MTU_WAN,
    _pad: u16 = 0,
};

pub const ServerResp = extern struct {
    conn_id: u32,
    width: u16,
    height: u16,
    negotiated_mode: CipherMode,
    _pad: [3]u8 = .{ 0, 0, 0 },
};

/// Active transport crypto session (Zero-Alloc, safe for streaming hot path).
pub const SessionCipher = struct {
    tx_key: SymmetricKey,
    rx_key: SymmetricKey,
    tx_dir: Direction,
    rx_dir: Direction,
    tx_epoch: u56 = 0,
    rx_epoch: u56 = 0,
    tx_seq: u32 = 0,
    mode: CipherMode,
    conn_id: u32,

    inline fn buildNonce(dir: Direction, epoch: u56, seq: u32) [Aegis256X2.nonce_length]u8 {
        var nonce: [Aegis256X2.nonce_length]u8 = @splat(0);
        nonce[0] = @intFromEnum(dir);
        const ep_bytes: [7]u8 = @bitCast(epoch);
        @memcpy(nonce[1..8], &ep_bytes);
        const seq_bytes: [4]u8 = @bitCast(seq);
        @memcpy(nonce[8..12], &seq_bytes);
        return nonce;
    }

    /// Seals a packet in-place or into `out_buf`. Returns total wire length.
    /// Uses VAES-native AEGIS-256X2 (~139 ns / 8.4 GB/s on Lunar Lake). Zero heap allocations.
    pub fn sealPacket(
        self: *SessionCipher,
        out_buf: []u8,
        pkt_type: wire.PacketType,
        sub_flags: u8,
        send_ts_us: u32,
        plaintext: []const u8,
    ) error{BufferTooSmall}!usize {
        const encrypted = (self.mode == .aegis_256_x2);
        const tag_len: usize = if (encrypted) wire.AEAD_TAG_SIZE else 0;
        const total_len = wire.COMMON_HEADER_SIZE + plaintext.len + tag_len;
        if (out_buf.len < total_len) return error.BufferTooSmall;

        const seq = self.tx_seq;
        self.tx_seq +%= 1;
        if (self.tx_seq == 0) self.tx_epoch += 1;

        const hdr = wire.CommonHeader.init(
            pkt_type,
            encrypted,
            false,
            sub_flags,
            @intCast(plaintext.len),
            self.conn_id,
            seq,
            send_ts_us,
        );
        hdr.encode(out_buf[0..wire.COMMON_HEADER_SIZE]);

        const dst_payload = out_buf[wire.COMMON_HEADER_SIZE .. wire.COMMON_HEADER_SIZE + plaintext.len];
        if (encrypted) {
            const nonce = buildNonce(self.tx_dir, self.tx_epoch, seq);
            var tag: [wire.AEAD_TAG_SIZE]u8 = undefined;
            Aegis256X2.encrypt(
                dst_payload,
                &tag,
                plaintext,
                out_buf[0..wire.COMMON_HEADER_SIZE],
                nonce,
                self.tx_key,
            );
            @memcpy(out_buf[wire.COMMON_HEADER_SIZE + plaintext.len .. total_len], &tag);
        } else {
            @memcpy(dst_payload, plaintext);
        }
        return total_len;
    }

    /// Zero-copy in-place seal: plaintext is already located at
    /// `pkt_buf[COMMON_HEADER_SIZE .. COMMON_HEADER_SIZE + payload_len]`.
    /// Plaintext VPN mode writes only the 16-byte header (~3 ns, 0 bytes copied!).
    /// AEGIS-256X2 mode encrypts in-place with zero intermediate copy.
    pub fn sealPacketInPlace(
        self: *SessionCipher,
        pkt_buf: []u8,
        pkt_type: wire.PacketType,
        sub_flags: u8,
        send_ts_us: u32,
        payload_len: usize,
    ) error{BufferTooSmall}!usize {
        const encrypted = (self.mode == .aegis_256_x2);
        const tag_len: usize = if (encrypted) wire.AEAD_TAG_SIZE else 0;
        const total_len = wire.COMMON_HEADER_SIZE + payload_len + tag_len;
        if (pkt_buf.len < total_len) return error.BufferTooSmall;

        const seq = self.tx_seq;
        self.tx_seq +%= 1;
        if (self.tx_seq == 0) self.tx_epoch += 1;

        const hdr = wire.CommonHeader.init(
            pkt_type,
            encrypted,
            false,
            sub_flags,
            @intCast(payload_len),
            self.conn_id,
            seq,
            send_ts_us,
        );
        hdr.encode(pkt_buf[0..wire.COMMON_HEADER_SIZE]);

        if (encrypted) {
            const payload = pkt_buf[wire.COMMON_HEADER_SIZE .. wire.COMMON_HEADER_SIZE + payload_len];
            const nonce = buildNonce(self.tx_dir, self.tx_epoch, seq);
            var tag: [wire.AEAD_TAG_SIZE]u8 = undefined;
            Aegis256X2.encrypt(
                payload,
                &tag,
                payload,
                pkt_buf[0..wire.COMMON_HEADER_SIZE],
                nonce,
                self.tx_key,
            );
            @memcpy(pkt_buf[wire.COMMON_HEADER_SIZE + payload_len .. total_len], &tag);
        }
        return total_len;
    }

    pub const OpenResult = struct {
        header: wire.CommonHeader,
        plaintext: []const u8,
    };

    /// Opens and authenticates a wire packet into `plain_buf`. Zero heap allocations.
    pub fn openPacket(
        self: *const SessionCipher,
        wire_pkt: []const u8,
        plain_buf: []u8,
    ) error{ PacketTooShort, LengthMismatch, BufferTooSmall, ModeMismatch, AuthenticationFailed }!OpenResult {
        if (wire_pkt.len < wire.COMMON_HEADER_SIZE) return error.PacketTooShort;
        const hdr = wire.CommonHeader.decode(wire_pkt[0..wire.COMMON_HEADER_SIZE]);
        const encrypted = hdr.isEncrypted();
        if (encrypted != (self.mode == .aegis_256_x2)) return error.ModeMismatch;

        const tag_len: usize = if (encrypted) wire.AEAD_TAG_SIZE else 0;
        const expected_len = wire.COMMON_HEADER_SIZE + @as(usize, hdr.payload_len) + tag_len;
        if (wire_pkt.len != expected_len) return error.LengthMismatch;
        if (plain_buf.len < hdr.payload_len) return error.BufferTooSmall;

        const out_slice = plain_buf[0..hdr.payload_len];
        const cipher_slice = wire_pkt[wire.COMMON_HEADER_SIZE .. wire.COMMON_HEADER_SIZE + hdr.payload_len];

        if (encrypted) {
            // Support disjoint TX epochs for lock-free multi-thread server TX:
            //   bit 7 (0x80): epoch 1 (async cursor + USB TX thread)
            //   bit 6 (0x40): epoch 2 (dedicated WASAPI audio TX thread)
            //   neither:      self.rx_epoch (epoch 0: main video TX thread)
            const eff_epoch: u56 = if ((hdr.sub_flags & 0x80) != 0)
                1
            else if ((hdr.sub_flags & 0x40) != 0)
                2
            else
                self.rx_epoch;
            const nonce = buildNonce(self.rx_dir, eff_epoch, hdr.packet_seq);
            const tag: [wire.AEAD_TAG_SIZE]u8 = wire_pkt[wire.COMMON_HEADER_SIZE + hdr.payload_len .. expected_len][0..16].*;
            Aegis256X2.decrypt(
                out_slice,
                cipher_slice,
                tag,
                wire_pkt[0..wire.COMMON_HEADER_SIZE],
                nonce,
                self.rx_key,
            ) catch return error.AuthenticationFailed;
        } else {
            @memcpy(out_slice, cipher_slice);
        }

        return .{
            .header = hdr,
            .plaintext = out_slice,
        };
    }

    /// Zero-copy in-place open: decrypts `wire_pkt` directly in its receive buffer.
    /// Plaintext VPN mode returns a direct slice (~2 ns, 0 bytes copied!).
    pub fn openPacketInPlace(
        self: *const SessionCipher,
        wire_pkt: []u8,
    ) error{ PacketTooShort, LengthMismatch, ModeMismatch, AuthenticationFailed }!OpenResult {
        if (wire_pkt.len < wire.COMMON_HEADER_SIZE) return error.PacketTooShort;
        const hdr = wire.CommonHeader.decode(wire_pkt[0..wire.COMMON_HEADER_SIZE]);
        const encrypted = hdr.isEncrypted();
        if (encrypted != (self.mode == .aegis_256_x2)) return error.ModeMismatch;

        const tag_len: usize = if (encrypted) wire.AEAD_TAG_SIZE else 0;
        const expected_len = wire.COMMON_HEADER_SIZE + @as(usize, hdr.payload_len) + tag_len;
        if (wire_pkt.len != expected_len) return error.LengthMismatch;

        const payload = wire_pkt[wire.COMMON_HEADER_SIZE .. wire.COMMON_HEADER_SIZE + hdr.payload_len];
        if (encrypted) {
            const eff_epoch: u56 = if ((hdr.sub_flags & 0x80) != 0)
                1
            else if ((hdr.sub_flags & 0x40) != 0)
                2
            else
                self.rx_epoch;
            const nonce = buildNonce(self.rx_dir, eff_epoch, hdr.packet_seq);
            const tag: [wire.AEAD_TAG_SIZE]u8 = wire_pkt[wire.COMMON_HEADER_SIZE + hdr.payload_len .. expected_len][0..16].*;
            Aegis256X2.decrypt(
                payload,
                payload,
                tag,
                wire_pkt[0..wire.COMMON_HEADER_SIZE],
                nonce,
                self.rx_key,
            ) catch return error.AuthenticationFailed;
        }
        return .{
            .header = hdr,
            .plaintext = payload,
        };
    }
};

// ---------------------------------------------------------------------------
// Noise_IK 1-RTT Handshake (X25519 + BLAKE2s + AES-256-GCM)
// ---------------------------------------------------------------------------

const NoiseState = struct {
    ck: [32]u8,
    h: [32]u8,
    k: [32]u8 = @splat(0),
    has_key: bool = false,
    n: u64 = 0,

    fn init(server_static_pub: PublicKey) NoiseState {
        var h: [32]u8 = undefined;
        Blake2s256.hash(PROTOCOL_NAME, &h, .{});
        var st: NoiseState = .{ .ck = h, .h = h };
        st.mixHash(&server_static_pub);
        return st;
    }

    fn mixHash(self: *NoiseState, data: []const u8) void {
        var hasher = Blake2s256.init(.{});
        hasher.update(&self.h);
        hasher.update(data);
        hasher.final(&self.h);
    }

    fn hkdf2(chaining_key: [32]u8, ikm: []const u8) struct { [32]u8, [32]u8 } {
        var temp_key: [32]u8 = undefined;
        HmacBlake2s.create(&temp_key, ikm, &chaining_key);

        var out1: [32]u8 = undefined;
        HmacBlake2s.create(&out1, &[_]u8{0x01}, &temp_key);

        var in2: [33]u8 = undefined;
        @memcpy(in2[0..32], &out1);
        in2[32] = 0x02;
        var out2: [32]u8 = undefined;
        HmacBlake2s.create(&out2, &in2, &temp_key);

        return .{ out1, out2 };
    }

    fn mixKey(self: *NoiseState, ikm: []const u8) void {
        const res = hkdf2(self.ck, ikm);
        self.ck = res[0];
        self.k = res[1];
        self.has_key = true;
        self.n = 0;
    }

    fn noiseNonce(n: u64) [12]u8 {
        var nonce: [12]u8 = @splat(0);
        const nb: [8]u8 = @bitCast(n);
        @memcpy(nonce[4..12], &nb);
        return nonce;
    }

    fn encryptAndHash(self: *NoiseState, dst: []u8, tag: *[16]u8, pt: []const u8) void {
        const nonce = noiseNonce(self.n);
        self.n += 1;
        Aes256Gcm.encrypt(dst, tag, pt, &self.h, nonce, self.k);
        self.mixHash(dst);
        self.mixHash(tag);
    }

    fn decryptAndHash(self: *NoiseState, dst: []u8, ct: []const u8, tag: [16]u8) error{AuthenticationFailed}!void {
        const nonce = noiseNonce(self.n);
        self.n += 1;
        Aes256Gcm.decrypt(dst, ct, tag, &self.h, nonce, self.k) catch return error.AuthenticationFailed;
        self.mixHash(ct);
        self.mixHash(&tag);
    }
};

pub const ClientHandshake = struct {
    state: NoiseState,
    ephemeral: KeyPair,
    static_kp: KeyPair,

    pub fn initiate(
        client_static: KeyPair,
        client_ephemeral: KeyPair,
        server_static_pub: PublicKey,
        caps: ClientCaps,
    ) !struct { hs: ClientHandshake, msg: HandshakeClientMsg } {
        var st = NoiseState.init(server_static_pub);

        // -> e
        st.mixHash(&client_ephemeral.public_key);
        // es
        const es = try X25519.scalarmult(client_ephemeral.secret_key, server_static_pub);
        st.mixKey(&es);

        // s (encrypted)
        var msg: HandshakeClientMsg = undefined;
        msg.ephemeral_pub = client_ephemeral.public_key;
        st.encryptAndHash(&msg.encrypted_static_pub, &msg.static_tag, &client_static.public_key);

        // ss
        const ss = try X25519.scalarmult(client_static.secret_key, server_static_pub);
        st.mixKey(&ss);

        // payload (caps)
        const caps_bytes: [8]u8 = std.mem.asBytes(&caps).*;
        st.encryptAndHash(&msg.encrypted_caps, &msg.caps_tag, &caps_bytes);

        return .{
            .hs = .{
                .state = st,
                .ephemeral = client_ephemeral,
                .static_kp = client_static,
            },
            .msg = msg,
        };
    }

    pub fn finalize(
        self: *ClientHandshake,
        msg: HandshakeServerMsg,
    ) !struct { cipher: SessionCipher, resp: ServerResp } {
        // <- e
        self.state.mixHash(&msg.ephemeral_pub);
        // ee
        const ee = try X25519.scalarmult(self.ephemeral.secret_key, msg.ephemeral_pub);
        self.state.mixKey(&ee);
        // se
        const se = try X25519.scalarmult(self.static_kp.secret_key, msg.ephemeral_pub);
        self.state.mixKey(&se);

        // payload (ServerResp)
        var resp_bytes: [12]u8 = undefined;
        try self.state.decryptAndHash(&resp_bytes, &msg.encrypted_resp, msg.resp_tag);
        const resp = std.mem.bytesToValue(ServerResp, &resp_bytes);

        const keys = NoiseState.hkdf2(self.state.ck, &.{});
        return .{
            .cipher = .{
                .tx_key = keys[0], // c -> s
                .rx_key = keys[1], // s -> c
                .tx_dir = .client_to_server,
                .rx_dir = .server_to_client,
                .mode = resp.negotiated_mode,
                .conn_id = resp.conn_id,
            },
            .resp = resp,
        };
    }
};

pub const ServerHandshake = struct {
    pub fn respond(
        server_static: KeyPair,
        server_ephemeral: KeyPair,
        allowed_clients: []const PublicKey,
        client_msg: HandshakeClientMsg,
        conn_id: u32,
        width: u16,
        height: u16,
        allow_plaintext_vpn: bool,
    ) !struct { cipher: SessionCipher, msg: HandshakeServerMsg, client_pub: PublicKey, caps: ClientCaps } {
        var st = NoiseState.init(server_static.public_key);

        // <- e
        st.mixHash(&client_msg.ephemeral_pub);
        // es
        const es = try X25519.scalarmult(server_static.secret_key, client_msg.ephemeral_pub);
        st.mixKey(&es);

        // s
        var client_pub: PublicKey = undefined;
        try st.decryptAndHash(&client_pub, &client_msg.encrypted_static_pub, client_msg.static_tag);

        // Verify client public key against authorized list
        var authorized = false;
        for (allowed_clients) |allowed| {
            if (std.crypto.timing_safe.eql(PublicKey, client_pub, allowed)) {
                authorized = true;
                break;
            }
        }
        if (!authorized) return error.UnauthorizedClient;

        // ss
        const ss = try X25519.scalarmult(server_static.secret_key, client_pub);
        st.mixKey(&ss);

        // payload (caps)
        var caps_bytes: [8]u8 = undefined;
        try st.decryptAndHash(&caps_bytes, &client_msg.encrypted_caps, client_msg.caps_tag);
        const caps = std.mem.bytesToValue(ClientCaps, &caps_bytes);

        const negotiated_mode: CipherMode = if (caps.requested_mode == .plaintext_vpn and allow_plaintext_vpn)
            .plaintext_vpn
        else
            .aegis_256_x2;

        // -> e
        var resp_msg: HandshakeServerMsg = undefined;
        resp_msg.ephemeral_pub = server_ephemeral.public_key;
        st.mixHash(&server_ephemeral.public_key);

        // ee
        const ee = try X25519.scalarmult(server_ephemeral.secret_key, client_msg.ephemeral_pub);
        st.mixKey(&ee);
        // se
        const se = try X25519.scalarmult(server_ephemeral.secret_key, client_pub);
        st.mixKey(&se);

        const resp: ServerResp = .{
            .conn_id = conn_id,
            .width = width,
            .height = height,
            .negotiated_mode = negotiated_mode,
        };
        const resp_bytes: [12]u8 = std.mem.asBytes(&resp).*;
        st.encryptAndHash(&resp_msg.encrypted_resp, &resp_msg.resp_tag, &resp_bytes);

        const keys = NoiseState.hkdf2(st.ck, &.{});
        return .{
            .cipher = .{
                .tx_key = keys[1], // s -> c
                .rx_key = keys[0], // c -> s
                .tx_dir = .server_to_client,
                .rx_dir = .client_to_server,
                .mode = negotiated_mode,
                .conn_id = conn_id,
            },
            .msg = resp_msg,
            .client_pub = client_pub,
            .caps = caps,
        };
    }
};

test "Noise_IK 1-RTT handshake + AEGIS-256X2 packet seal/open + tamper rejection" {
    const server_s = KeyPair.generateDeterministic(@splat(0x11));
    const server_e = KeyPair.generateDeterministic(@splat(0x22));
    const client_s = KeyPair.generateDeterministic(@splat(0x33));
    const client_e = KeyPair.generateDeterministic(@splat(0x44));

    const init_res = try ClientHandshake.initiate(client_s, client_e, server_s.public_key, .{
        .requested_mode = .aegis_256_x2,
        .mtu = wire.DEFAULT_MTU_WAN,
    });
    var client_hs = init_res.hs;

    const srv_res = try ServerHandshake.respond(
        server_s,
        server_e,
        &.{client_s.public_key},
        init_res.msg,
        0xCAFE_BABE,
        1680,
        1050,
        false,
    );
    var srv_cipher = srv_res.cipher;

    const cli_fin = try client_hs.finalize(srv_res.msg);
    var cli_cipher = cli_fin.cipher;

    try std.testing.expectEqual(@as(u32, 0xCAFE_BABE), cli_fin.resp.conn_id);
    try std.testing.expectEqual(@as(u16, 1680), cli_fin.resp.width);
    try std.testing.expectEqual(@as(u16, 1050), cli_fin.resp.height);

    // Seal server -> client
    const payload = "QuickRemote HEVC 4:4:4 ultra-low-latency shard!";
    var wire_buf: [256]u8 = undefined;
    const wire_len = try srv_cipher.sealPacket(&wire_buf, .video, 0x03, 987654, payload);

    var plain_buf: [256]u8 = undefined;
    const opened = try cli_cipher.openPacket(wire_buf[0..wire_len], &plain_buf);
    try std.testing.expectEqualStrings(payload, opened.plaintext);
    try std.testing.expectEqual(@as(u32, 987654), opened.header.send_ts_us);

    // Tamper header AAD -> must fail auth
    wire_buf[12] ^= 0x01;
    try std.testing.expectError(error.AuthenticationFailed, cli_cipher.openPacket(wire_buf[0..wire_len], &plain_buf));

    // In-place zero-copy roundtrip (both AEGIS-256X2 and plaintext_vpn)
    for ([_]CipherMode{ .aegis_256_x2, .plaintext_vpn }) |mode| {
        var s = srv_cipher;
        var cl = cli_cipher;
        s.mode = mode;
        cl.mode = mode;
        var inplace_buf: [256]u8 = undefined;
        @memcpy(inplace_buf[wire.COMMON_HEADER_SIZE .. wire.COMMON_HEADER_SIZE + payload.len], payload);
        const ilen = try s.sealPacketInPlace(&inplace_buf, .video, 0x01, 123456, payload.len);
        const iopen = try cl.openPacketInPlace(inplace_buf[0..ilen]);
        try std.testing.expectEqualStrings(payload, iopen.plaintext);
        try std.testing.expectEqual(@as(u32, 123456), iopen.header.send_ts_us);

        // Exact short unprotected video tail, including the negotiated tag.
        const A = @import("assembler.zig").FecFrameAssembler;
        const tail = A.shardLength(1125, 1, 0);
        const h: wire.VideoHeader = .{ .frame_id = 1, .pkt_idx = 1, .data_pkts = 2, .parity_pkts = 0, .frame_flags = .{}, .ltr_slot = 0, .slice_offset = 0 };
        h.encode(inplace_buf[wire.COMMON_HEADER_SIZE..][0..wire.VIDEO_HEADER_SIZE]);
        inplace_buf[wire.COMMON_HEADER_SIZE + wire.VIDEO_HEADER_SIZE] = 17;
        const len = try s.sealPacketInPlace(&inplace_buf, .video, 0, 123457, wire.VIDEO_HEADER_SIZE + tail);
        const tag: usize = if (mode == .plaintext_vpn) 0 else wire.AEAD_TAG_SIZE;
        try std.testing.expectEqual(wire.COMMON_HEADER_SIZE + wire.VIDEO_HEADER_SIZE + 1 + tag, len);
        const short = try cl.openPacketInPlace(inplace_buf[0..len]);
        try std.testing.expectEqualSlices(u8, &.{17}, short.plaintext[wire.VIDEO_HEADER_SIZE..]);
    }
}

test "Noise_IK unauthorized client rejected" {
    const server_s = KeyPair.generateDeterministic(@splat(0x11));
    const server_e = KeyPair.generateDeterministic(@splat(0x22));
    const client_s = KeyPair.generateDeterministic(@splat(0x33));
    const client_e = KeyPair.generateDeterministic(@splat(0x44));
    const other_pub = KeyPair.generateDeterministic(@splat(0x99)).public_key;

    const init_res = try ClientHandshake.initiate(client_s, client_e, server_s.public_key, .{});
    try std.testing.expectError(error.UnauthorizedClient, ServerHandshake.respond(
        server_s,
        server_e,
        &.{other_pub},
        init_res.msg,
        1,
        1680,
        1050,
        true,
    ));
}
