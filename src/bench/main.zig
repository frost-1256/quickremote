const std = @import("std");
const proto = @import("proto");

pub fn main(init: std.process.Init) !void {
    const io = init.io;

    std.debug.print("\n=== QuickRemote Phase 0 Protocol & Hardware SIMD Benchmark ===\n", .{});
    std.debug.print("GFNI + AVX2 (vgf2p8mulb) enabled: {}\n\n", .{proto.fec.has_avx2_gfni});

    // 1. Noise_IK 1-RTT Handshake benchmark
    {
        const server_s = proto.crypto.KeyPair.generateDeterministic(@splat(0x11));
        const server_e = proto.crypto.KeyPair.generateDeterministic(@splat(0x22));
        const client_s = proto.crypto.KeyPair.generateDeterministic(@splat(0x33));
        const client_e = proto.crypto.KeyPair.generateDeterministic(@splat(0x44));

        const iters: usize = 500;
        const t0 = std.Io.Clock.awake.now(io);
        var sink: u32 = 0;
        for (0..iters) |_| {
            const init_res = try proto.crypto.ClientHandshake.initiate(client_s, client_e, server_s.public_key, .{});
            var hs = init_res.hs;
            const srv_res = try proto.crypto.ServerHandshake.respond(
                server_s,
                server_e,
                &.{client_s.public_key},
                init_res.msg,
                0x12345678,
                1680,
                1050,
                false,
            );
            const cli_res = try hs.finalize(srv_res.msg);
            sink ^= cli_res.resp.conn_id;
        }
        const elapsed_ns: f64 = @floatFromInt(t0.durationTo(std.Io.Clock.awake.now(io)).toNanoseconds());
        std.debug.print("[Noise_IK 1-RTT] full client+server handshake: {d:.1} us/handshake (sink={x})\n", .{
            elapsed_ns / @as(f64, @floatFromInt(iters)) / 1000.0,
            sink,
        });
    }

    // 2. AES-256-GCM Packet Seal + Open (1200B WAN packet) vs Plaintext VPN mode
    {
        var srv_cipher: proto.crypto.SessionCipher = .{
            .tx_key = @splat(0x5A),
            .rx_key = @splat(0xA5),
            .tx_dir = .server_to_client,
            .rx_dir = .client_to_server,
            .mode = .aegis_256_x2,
            .conn_id = 0xCAFEBABE,
        };
        var cli_cipher: proto.crypto.SessionCipher = .{
            .tx_key = @splat(0xA5),
            .rx_key = @splat(0x5A),
            .tx_dir = .client_to_server,
            .rx_dir = .server_to_client,
            .mode = .aegis_256_x2,
            .conn_id = 0xCAFEBABE,
        };

        var payload: [1168]u8 = @splat(0x42);
        var wire_buf: [proto.wire.MAX_UDP_PACKET_BYTES]u8 = undefined;
        var plain_buf: [proto.wire.MAX_UDP_PACKET_BYTES]u8 = undefined;

        const iters: usize = 200_000;
        const t0 = std.Io.Clock.awake.now(io);
        var sink: u8 = 0;
        for (0..iters) |i| {
            payload[0] = @truncate(i);
            const wlen = try srv_cipher.sealPacket(&wire_buf, .video, 0, @truncate(i), &payload);
            const res = try cli_cipher.openPacket(wire_buf[0..wlen], &plain_buf);
            sink ^= res.plaintext[0];
        }
        const elapsed_ns: f64 = @floatFromInt(t0.durationTo(std.Io.Clock.awake.now(io)).toNanoseconds());
        const ns_per_roundtrip = elapsed_ns / @as(f64, @floatFromInt(iters));
        const total_bytes: f64 = @as(f64, @floatFromInt(iters * payload.len * 2));
        const gbps = (total_bytes / elapsed_ns);
        std.debug.print("[SessionCipher AEGIS-256X2] seal+open (1168B): {d:.1} ns/pkt (~{d:.0} ns one-way), {d:.2} GB/s (sink={x})\n", .{
            ns_per_roundtrip,
            ns_per_roundtrip / 2.0,
            gbps,
            sink,
        });

        // In-place zero-copy AEGIS-256X2 & Plaintext VPN benchmarks
        {
            var ip_buf: [proto.wire.MAX_UDP_PACKET_BYTES]u8 = @splat(0x42);
            const t_ip0 = std.Io.Clock.awake.now(io);
            var ip_sink: u8 = 0;
            for (0..iters) |i| {
                ip_buf[proto.wire.COMMON_HEADER_SIZE] = @truncate(i);
                const wlen = try srv_cipher.sealPacketInPlace(&ip_buf, .video, 0, @truncate(i), payload.len);
                const res = try cli_cipher.openPacketInPlace(ip_buf[0..wlen]);
                ip_sink ^= res.plaintext[0];
            }
            const el_ns: f64 = @floatFromInt(t_ip0.durationTo(std.Io.Clock.awake.now(io)).toNanoseconds());
            const ns_rt = el_ns / @as(f64, @floatFromInt(iters));
            std.debug.print("[InPlace AEGIS-256X2]   seal+open (1168B): {d:.1} ns/pkt (~{d:.0} ns one-way), {d:.2} GB/s (sink={x})\n", .{
                ns_rt,
                ns_rt / 2.0,
                (@as(f64, @floatFromInt(iters * payload.len * 2)) / el_ns),
                ip_sink,
            });

            var pt_srv = srv_cipher;
            var pt_cli = cli_cipher;
            pt_srv.mode = .plaintext_vpn;
            pt_cli.mode = .plaintext_vpn;
            const t_pt0 = std.Io.Clock.awake.now(io);
            var pt_sink: u8 = 0;
            for (0..iters) |i| {
                ip_buf[proto.wire.COMMON_HEADER_SIZE] = @truncate(i);
                const wlen = try pt_srv.sealPacketInPlace(&ip_buf, .video, 0, @truncate(i), payload.len);
                const res = try pt_cli.openPacketInPlace(ip_buf[0..wlen]);
                pt_sink ^= res.plaintext[0];
            }
            const pt_ns: f64 = @floatFromInt(t_pt0.durationTo(std.Io.Clock.awake.now(io)).toNanoseconds());
            std.debug.print("[InPlace Plaintext VPN] seal+open (1168B): {d:.2} ns/pkt (~{d:.2} ns one-way, 0-copy!) (sink={x})\n", .{
                pt_ns / @as(f64, @floatFromInt(iters)),
                pt_ns / @as(f64, @floatFromInt(iters)) / 2.0,
                pt_sink,
            });
        }
    }

    // 3. Reference comparison: AEGIS-256X2 (VAES native AEAD in Zig std)
    {
        const Aegis = std.crypto.aead.aegis.Aegis256X2;
        const key: [Aegis.key_length]u8 = @splat(0x5A);
        const nonce: [Aegis.nonce_length]u8 = @splat(0x11);
        const ad: [16]u8 = @splat(0xEE);
        var pt: [1168]u8 = @splat(0x42);
        var ct: [1168]u8 = undefined;
        var out: [1168]u8 = undefined;
        var tag: [Aegis.tag_length]u8 = undefined;

        const iters: usize = 200_000;
        const t0 = std.Io.Clock.awake.now(io);
        var sink: u8 = 0;
        for (0..iters) |i| {
            pt[0] = @truncate(i);
            Aegis.encrypt(&ct, &tag, &pt, &ad, nonce, key);
            try Aegis.decrypt(&out, &ct, tag, &ad, nonce, key);
            sink ^= out[0];
        }
        const elapsed_ns: f64 = @floatFromInt(t0.durationTo(std.Io.Clock.awake.now(io)).toNanoseconds());
        const ns_per_roundtrip = elapsed_ns / @as(f64, @floatFromInt(iters));
        const total_bytes: f64 = @as(f64, @floatFromInt(iters * pt.len * 2));
        std.debug.print("[AEGIS-256X2]    enc+dec   (1168B): {d:.1} ns/pkt (~{d:.0} ns one-way), {d:.2} GB/s (sink={x})\n", .{
            ns_per_roundtrip,
            ns_per_roundtrip / 2.0,
            total_bytes / elapsed_ns,
            sink,
        });
    }

    // 4. GFNI Reed-Solomon FEC Benchmark (K=16, P=4, shard=1168B => ~18.7 KB typical frame)
    {
        const k = 16;
        const p = 4;
        const shard_len = 1168;

        var storage: [k + p][shard_len]u8 = undefined;
        for (0..k) |di| {
            for (0..shard_len) |j| storage[di][j] = @truncate(di * 31 +% j);
        }

        var data_slices: [k][]const u8 = undefined;
        var parity_slices: [p][]u8 = undefined;
        var all_slices: [k + p][]u8 = undefined;
        for (0..k) |di| {
            data_slices[di] = &storage[di];
            all_slices[di] = &storage[di];
        }
        for (0..p) |pi| {
            parity_slices[pi] = &storage[k + pi];
            all_slices[k + pi] = &storage[k + pi];
        }

        const iters: usize = 50_000;
        const t0 = std.Io.Clock.awake.now(io);
        var sink: u8 = 0;
        for (0..iters) |i| {
            storage[0][0] = @truncate(i);
            try proto.fec.encodeParity(&data_slices, &parity_slices);
            sink ^= storage[k][0];
        }
        const enc_ns: f64 = @floatFromInt(t0.durationTo(std.Io.Clock.awake.now(io)).toNanoseconds());
        const enc_us = enc_ns / @as(f64, @floatFromInt(iters)) / 1000.0;
        // Total GF mul-add bytes processed per encode = K * P * shard_len
        const enc_gbps = @as(f64, @floatFromInt(iters * k * p * shard_len)) / enc_ns;

        // Decode 4-shard burst loss (worst case)
        var present: [k + p]bool = @splat(true);
        present[2] = false;
        present[3] = false;
        present[4] = false;
        present[15] = false;

        const t1 = std.Io.Clock.awake.now(io);
        for (0..iters) |_| {
            try proto.fec.decodeMissing(k, p, &all_slices, &present);
            sink ^= storage[2][0];
        }
        const dec_ns: f64 = @floatFromInt(t1.durationTo(std.Io.Clock.awake.now(io)).toNanoseconds());
        const dec_us = dec_ns / @as(f64, @floatFromInt(iters)) / 1000.0;

        std.debug.print("[RS-FEC K=16,P=4] encode 18.7KB frame: {d:.2} us/frame (GF core {d:.2} GB/s)\n", .{ enc_us, enc_gbps });
        std.debug.print("[RS-FEC K=16,P=4] recover 4-pkt burst: {d:.2} us/frame (sink={x})\n", .{ dec_us, sink });
    }

    // 5. Lock-free SPSC RingBuffer Benchmark
    {
        var q = proto.ring.SpscRing(u64, 1024).init();
        const iters: usize = 5_000_000;
        const t0 = std.Io.Clock.awake.now(io);
        var sink: u64 = 0;
        for (0..iters) |i| {
            _ = q.tryPush(i);
            sink +%= q.tryPop() orelse 0;
        }
        const elapsed_ns: f64 = @floatFromInt(t0.durationTo(std.Io.Clock.awake.now(io)).toNanoseconds());
        std.debug.print("[SPSC RingBuf]   push+pop: {d:.2} ns/op (sink={x})\n\n", .{
            elapsed_ns / @as(f64, @floatFromInt(iters)),
            sink,
        });
    }
}
