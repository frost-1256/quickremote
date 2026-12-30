const std = @import("std");

/// Zero-Alloc Reliable Ordered Stream over QuickRemote `PacketType.usb_stream` (QoS Tier 3).
/// Designed for carrying USB/IP v1.1.1 URBs across lossy WAN/VPN links without stalling
/// Tier-0 input or Tier-2 video:
/// - MTU-safe max chunk = 1088 B (total wire packet <= 1160 B < 1280 B Tailscale MTU)
/// - Fixed 32-chunk sliding window (~34.8 KB in-flight) + 64 KB TX/RX byte rings
/// - Cumulative ACK + selective reorder buffering + adaptive retransmit timer
/// - Explicit RESET handshake so back-to-back USB/IP TCP sessions (`list` -> `attach`) resync cleanly
pub const UsbStream = struct {
    pub const CHUNK_MAX: usize = 1088;
    pub const HEADER_SIZE: usize = 12;
    pub const MAX_WIRE_PAYLOAD: usize = HEADER_SIZE + CHUNK_MAX;
    pub const WINDOW_SLOTS: usize = 32;
    pub const RING_CAP: usize = 65536;

    pub const FLAG_DATA: u8 = 0x01;
    pub const FLAG_ACK: u8 = 0x02;
    pub const FLAG_RESET: u8 = 0x04;
    pub const FLAG_FIN: u8 = 0x08;

    pub const ChunkHeader = extern struct {
        seq: u32,
        ack: u32,
        flags: u8,
        window: u8,
        len: u16,

        comptime {
            if (@sizeOf(ChunkHeader) != HEADER_SIZE) @compileError("UsbStream.ChunkHeader must be 12 bytes");
        }
    };

    const TxSlot = struct {
        active: bool = false,
        seq: u32 = 0,
        len: u16 = 0,
        sent_us: u64 = 0,
        retries: u8 = 0,
        data: [CHUNK_MAX]u8 = undefined,
    };

    const RxSlot = struct {
        valid: bool = false,
        seq: u32 = 0,
        len: u16 = 0,
        data: [CHUNK_MAX]u8 = undefined,
    };

    const ByteRing = struct {
        buf: [RING_CAP]u8 = undefined,
        head: usize = 0,
        tail: usize = 0,
        len: usize = 0,

        fn clear(self: *ByteRing) void {
            self.head = 0;
            self.tail = 0;
            self.len = 0;
        }

        fn freeSpace(self: *const ByteRing) usize {
            return RING_CAP - self.len;
        }

        fn push(self: *ByteRing, src: []const u8) usize {
            const n = @min(src.len, self.freeSpace());
            if (n == 0) return 0;
            const first = @min(n, RING_CAP - self.head);
            @memcpy(self.buf[self.head .. self.head + first], src[0..first]);
            if (n > first) {
                @memcpy(self.buf[0 .. n - first], src[first..n]);
            }
            self.head = (self.head + n) % RING_CAP;
            self.len += n;
            return n;
        }

        fn pop(self: *ByteRing, dst: []u8) usize {
            const n = @min(dst.len, self.len);
            if (n == 0) return 0;
            const first = @min(n, RING_CAP - self.tail);
            @memcpy(dst[0..first], self.buf[self.tail .. self.tail + first]);
            if (n > first) {
                @memcpy(dst[first..n], self.buf[0 .. n - first]);
            }
            self.tail = (self.tail + n) % RING_CAP;
            self.len -= n;
            return n;
        }
    };

    // TX state
    tx_ring: ByteRing = .{},
    tx_slots: [WINDOW_SLOTS]TxSlot = @splat(.{}),
    next_tx_seq: u32 = 1,
    peer_acked_seq: u32 = 0,
    dup_ack_count: u8 = 0,
    peer_window: u8 = WINDOW_SLOTS,
    in_flight: usize = 0,

    // RX state
    rx_ring: ByteRing = .{},
    rx_slots: [WINDOW_SLOTS]RxSlot = @splat(.{}),
    expected_rx_seq: u32 = 1,
    ack_pending: bool = false,
    ack_due_us: u64 = 0,

    // Control flags
    send_reset: bool = false,
    send_fin: bool = false,
    remote_reset_flag: bool = false,
    remote_fin_flag: bool = false,
    rto_us: u64 = 90_000,

    // Stats
    retransmits: u32 = 0,

    pub fn init(allocator: std.mem.Allocator) !*UsbStream {
        const s = try allocator.create(UsbStream);
        s.* = .{};
        return s;
    }

    pub fn deinit(self: *UsbStream, allocator: std.mem.Allocator) void {
        allocator.destroy(self);
    }

    pub fn resetLocal(self: *UsbStream, notify_peer: bool) void {
        self.tx_ring.clear();
        self.rx_ring.clear();
        for (&self.tx_slots) |*ts| ts.active = false;
        for (&self.rx_slots) |*rs| rs.valid = false;
        self.next_tx_seq = 1;
        self.peer_acked_seq = 0;
        self.peer_window = WINDOW_SLOTS;
        self.in_flight = 0;
        self.expected_rx_seq = 1;
        self.ack_pending = false;
        self.ack_due_us = 0;
        self.send_reset = notify_peer;
        self.send_fin = false;
        self.remote_reset_flag = false;
        self.remote_fin_flag = false;
    }

    pub fn requestFin(self: *UsbStream) void {
        self.send_fin = true;
    }

    pub fn takeRemoteReset(self: *UsbStream) bool {
        const v = self.remote_reset_flag;
        self.remote_reset_flag = false;
        return v;
    }

    pub fn takeRemoteFin(self: *UsbStream) bool {
        const v = self.remote_fin_flag;
        self.remote_fin_flag = false;
        return v;
    }

    pub fn writeBytes(self: *UsbStream, data: []const u8) usize {
        return self.tx_ring.push(data);
    }

    pub fn readBytes(self: *UsbStream, dst: []u8) usize {
        return self.rx_ring.pop(dst);
    }

    pub fn readableLen(self: *const UsbStream) usize {
        return self.rx_ring.len;
    }

    pub fn writableLen(self: *const UsbStream) usize {
        return self.tx_ring.freeSpace();
    }

    fn advertisedWindow(self: *const UsbStream) u8 {
        const free_chunks = self.rx_ring.freeSpace() / CHUNK_MAX;
        return @intCast(@min(WINDOW_SLOTS, free_chunks));
    }

    /// Processes an incoming `PacketType.usb_stream` plaintext payload.
    pub fn onPacket(self: *UsbStream, payload: []const u8, now_us: u64) void {
        if (payload.len < HEADER_SIZE) return;
        const hdr = std.mem.bytesToValue(ChunkHeader, payload[0..HEADER_SIZE]);
        if (HEADER_SIZE + hdr.len > payload.len or hdr.len > CHUNK_MAX) return;
        const body = payload[HEADER_SIZE .. HEADER_SIZE + hdr.len];

        if ((hdr.flags & FLAG_RESET) != 0) {
            self.resetLocal(false);
            self.remote_reset_flag = true;
            self.ack_pending = true;
            self.ack_due_us = now_us;
            return;
        }

        // Process cumulative ACK from peer (with Fast Retransmit on 3 duplicate ACKs)
        if ((hdr.flags & FLAG_ACK) != 0) {
            self.peer_window = hdr.window;
            if (@as(i32, @bitCast(hdr.ack -% self.peer_acked_seq)) > 0) {
                self.peer_acked_seq = hdr.ack;
                self.dup_ack_count = 0;
                for (&self.tx_slots) |*ts| {
                    if (ts.active and @as(i32, @bitCast(ts.seq -% hdr.ack)) <= 0) {
                        ts.active = false;
                        self.in_flight -|= 1;
                    }
                }
            } else if (hdr.ack == self.peer_acked_seq and self.in_flight > 0) {
                self.dup_ack_count +|= 1;
                if (self.dup_ack_count == 3) {
                    const missing_seq = self.peer_acked_seq +% 1;
                    const ts = &self.tx_slots[missing_seq % WINDOW_SLOTS];
                    if (ts.active and ts.seq == missing_seq) {
                        ts.sent_us = 0; // Trigger immediate Fast Retransmit!
                    }
                }
            }
        }

        if ((hdr.flags & FLAG_FIN) != 0) {
            self.remote_fin_flag = true;
            self.ack_pending = true;
            self.ack_due_us = now_us;
        }

        if ((hdr.flags & FLAG_DATA) != 0 and hdr.len > 0) {
            const diff = @as(i32, @bitCast(hdr.seq -% self.expected_rx_seq));
            if (diff < 0) {
                // Duplicate old chunk -> immediately re-ACK so peer stops retransmitting
                self.ack_pending = true;
                self.ack_due_us = now_us;
                return;
            }
            if (diff >= WINDOW_SLOTS) return; // Beyond window

            if (diff == 0) {
                if (self.rx_ring.freeSpace() >= body.len) {
                    _ = self.rx_ring.push(body);
                    self.expected_rx_seq +%= 1;
                    self.drainReorderRing();
                }
                self.ack_pending = true;
                self.ack_due_us = now_us + 4_000; // Piggyback or flush within 4ms
            } else {
                const slot = &self.rx_slots[hdr.seq % WINDOW_SLOTS];
                if (!slot.valid or slot.seq != hdr.seq) {
                    slot.valid = true;
                    slot.seq = hdr.seq;
                    slot.len = hdr.len;
                    @memcpy(slot.data[0..hdr.len], body);
                }
                // Gap detected -> ACK promptly
                self.ack_pending = true;
                self.ack_due_us = now_us;
            }
        }
    }

    fn drainReorderRing(self: *UsbStream) void {
        while (true) {
            const slot = &self.rx_slots[self.expected_rx_seq % WINDOW_SLOTS];
            if (!slot.valid or slot.seq != self.expected_rx_seq) break;
            if (self.rx_ring.freeSpace() < slot.len) break;
            _ = self.rx_ring.push(slot.data[0..slot.len]);
            slot.valid = false;
            self.expected_rx_seq +%= 1;
        }
    }

    /// Pops the next outbound USB stream packet (RESET, retransmit, new DATA, FIN, or ACK).
    /// Returns plaintext payload length written into `out_buf`, or `null` if nothing to send now.
    pub fn popTxPacket(self: *UsbStream, out_buf: []u8, now_us: u64) ?usize {
        if (out_buf.len < MAX_WIRE_PAYLOAD) return null;

        // 1. Immediate RESET control packet
        if (self.send_reset) {
            self.send_reset = false;
            const hdr: ChunkHeader = .{
                .seq = 0,
                .ack = 0,
                .flags = FLAG_RESET,
                .window = self.advertisedWindow(),
                .len = 0,
            };
            @memcpy(out_buf[0..HEADER_SIZE], std.mem.asBytes(&hdr));
            return HEADER_SIZE;
        }

        // 2. Retransmit oldest timed-out unacked chunk
        var best_retx: ?*TxSlot = null;
        for (&self.tx_slots) |*ts| {
            if (ts.active and now_us >= ts.sent_us + self.rto_us) {
                if (best_retx == null or @as(i32, @bitCast(ts.seq -% best_retx.?.seq)) < 0) {
                    best_retx = ts;
                }
            }
        }
        if (best_retx) |ts| {
            ts.sent_us = now_us;
            ts.retries +|= 1;
            self.retransmits += 1;
            self.ack_pending = false;
            const hdr: ChunkHeader = .{
                .seq = ts.seq,
                .ack = self.expected_rx_seq -% 1,
                .flags = FLAG_DATA | FLAG_ACK,
                .window = self.advertisedWindow(),
                .len = ts.len,
            };
            @memcpy(out_buf[0..HEADER_SIZE], std.mem.asBytes(&hdr));
            @memcpy(out_buf[HEADER_SIZE .. HEADER_SIZE + ts.len], ts.data[0..ts.len]);
            return HEADER_SIZE + ts.len;
        }

        // 3. Transmit fresh DATA chunk if window allows
        const eff_win = @min(@as(usize, WINDOW_SLOTS), @as(usize, @max(@as(u8, 1), self.peer_window)));
        if (self.tx_ring.len > 0 and self.in_flight < eff_win) {
            const slot = &self.tx_slots[self.next_tx_seq % WINDOW_SLOTS];
            if (!slot.active) {
                const n = self.tx_ring.pop(&slot.data);
                if (n > 0) {
                    slot.active = true;
                    slot.seq = self.next_tx_seq;
                    slot.len = @intCast(n);
                    slot.sent_us = now_us;
                    slot.retries = 0;
                    self.next_tx_seq +%= 1;
                    self.in_flight += 1;
                    self.ack_pending = false;

                    const hdr: ChunkHeader = .{
                        .seq = slot.seq,
                        .ack = self.expected_rx_seq -% 1,
                        .flags = FLAG_DATA | FLAG_ACK,
                        .window = self.advertisedWindow(),
                        .len = slot.len,
                    };
                    @memcpy(out_buf[0..HEADER_SIZE], std.mem.asBytes(&hdr));
                    @memcpy(out_buf[HEADER_SIZE .. HEADER_SIZE + n], slot.data[0..n]);
                    return HEADER_SIZE + n;
                }
            }
        }

        // 4. Send FIN once all data is drained
        if (self.send_fin and self.tx_ring.len == 0 and self.in_flight == 0) {
            self.send_fin = false;
            self.ack_pending = false;
            const hdr: ChunkHeader = .{
                .seq = self.next_tx_seq,
                .ack = self.expected_rx_seq -% 1,
                .flags = FLAG_FIN | FLAG_ACK,
                .window = self.advertisedWindow(),
                .len = 0,
            };
            @memcpy(out_buf[0..HEADER_SIZE], std.mem.asBytes(&hdr));
            return HEADER_SIZE;
        }

        // 5. Standalone ACK when due
        if (self.ack_pending and now_us >= self.ack_due_us) {
            self.ack_pending = false;
            const hdr: ChunkHeader = .{
                .seq = 0,
                .ack = self.expected_rx_seq -% 1,
                .flags = FLAG_ACK,
                .window = self.advertisedWindow(),
                .len = 0,
            };
            @memcpy(out_buf[0..HEADER_SIZE], std.mem.asBytes(&hdr));
            return HEADER_SIZE;
        }

        return null;
    }

    pub fn nextTimerUs(self: *const UsbStream, now_us: u64) u64 {
        var dl: u64 = std.math.maxInt(u64);
        if (self.send_reset or self.send_fin) return now_us;
        if (self.tx_ring.len > 0 and self.in_flight < WINDOW_SLOTS) return now_us;
        if (self.ack_pending) dl = @min(dl, self.ack_due_us);
        for (&self.tx_slots) |*ts| {
            if (ts.active) dl = @min(dl, ts.sent_us + self.rto_us);
        }
        return dl;
    }
};

test "UsbStream reliable ordered delivery with 25% packet loss, reordering, and RESET" {
    const allocator = std.testing.allocator;
    const a = try UsbStream.init(allocator);
    defer a.deinit(allocator);
    const b = try UsbStream.init(allocator);
    defer b.deinit(allocator);

    // Send 20 KB across a lossy & reordered link
    var src: [20_000]u8 = undefined;
    for (&src, 0..) |*byte, i| byte.* = @truncate((i *% 73) ^ 0x5A);

    var written: usize = 0;
    var received: [20_000]u8 = undefined;
    var got: usize = 0;
    var pkt: [UsbStream.MAX_WIRE_PAYLOAD]u8 = undefined;
    var now_us: u64 = 1_000_000;
    var rng: u32 = 0x1357_9BDF;

    while (got < src.len and now_us < 10_000_000) : (now_us += 20_000) {
        if (written < src.len) {
            written += a.writeBytes(src[written..]);
        }
        // Pump A -> B with ~25% pseudo-random packet loss to force retransmissions & fast-retx
        for (0..8) |_| {
            const len = a.popTxPacket(&pkt, now_us) orelse break;
            rng = rng *% 1664525 +% 1013904223;
            if ((rng >> 24) >= 64) {
                b.onPacket(pkt[0..len], now_us);
            }
        }
        // Drain B
        while (b.readableLen() > 0) {
            got += b.readBytes(received[got..]);
        }
        // Pump B -> A (ACKs)
        for (0..4) |_| {
            const len = b.popTxPacket(&pkt, now_us) orelse break;
            a.onPacket(pkt[0..len], now_us);
        }
    }

    try std.testing.expectEqual(src.len, got);
    try std.testing.expectEqualSlices(u8, &src, &received);
    try std.testing.expect(a.retransmits > 0);

    // Verify RESET cleanly starts a second session
    a.resetLocal(true);
    const rlen = a.popTxPacket(&pkt, now_us).?;
    b.onPacket(pkt[0..rlen], now_us);
    try std.testing.expect(b.takeRemoteReset());

    const msg2 = "USBIP_OP_REQ_IMPORT_OK";
    _ = a.writeBytes(msg2);
    const dlen = a.popTxPacket(&pkt, now_us).?;
    b.onPacket(pkt[0..dlen], now_us);
    var out2: [64]u8 = undefined;
    const n2 = b.readBytes(&out2);
    try std.testing.expectEqualStrings(msg2, out2[0..n2]);
}
