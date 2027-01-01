const std = @import("std");
const wire = @import("wire.zig");
const fec = @import("fec.zig");

/// Zero-Alloc Multi-Block GFNI/AVX2 RS-FEC Frame Assembler with 2-slot out-of-order tolerance.
/// - Handles single-block frames (<= 96 shards, <= 107.9 KB) with zero copy.
/// - Handles multi-block large frames (up to 8 blocks x 96 shards = 863 KB) with full RS-FEC per block!
/// - Tolerates WAN packet reordering across adjacent frame boundaries without evicting the older frame.
pub const FecFrameAssembler = struct {
    pub const SHARD_PAYLOAD_BYTES: usize = 1124;
    pub const MAX_BLOCKS: usize = 8;
    pub const MAX_STORM_SHARDS: usize = 48;
    pub const MAX_SHARDS_PER_BLOCK: usize = fec.MAX_TOTAL_SHARDS; // 96 + 16 = 112
    pub const NUM_SLOTS: usize = 2;

    /// Recovery IDRs use smaller blocks so every data shard has parity.
    pub fn blockCount(shards: usize, storm_idr: bool) usize {
        const limit = if (storm_idr) fec.MAX_PARITY_SHARDS else fec.MAX_DATA_SHARDS;
        return (shards + limit - 1) / limit;
    }

    const BlockState = struct {
        data_pkts: u8 = 0,
        parity_pkts: u8 = 0,
        received_total: u16 = 0,
        received_data: u16 = 0,
        final_len: usize = SHARD_PAYLOAD_BYTES,
        done: bool = false,
        present: [MAX_SHARDS_PER_BLOCK]bool = @splat(false),

        fn reset(self: *BlockState) void {
            self.data_pkts = 0;
            self.parity_pkts = 0;
            self.received_total = 0;
            self.received_data = 0;
            self.final_len = SHARD_PAYLOAD_BYTES;
            self.done = false;
            @memset(&self.present, false);
        }
    };

    const FrameSlot = struct {
        active: bool = false,
        completed: bool = false,
        flags: wire.VideoFrameFlags = .{},
        recovered: bool = false,
        frame_id: u32 = 0,
        num_blocks: u8 = 1,
        blocks_done: u8 = 0,
        blocks: [MAX_BLOCKS]BlockState = @splat(.{}),

        fn reset(self: *FrameSlot, fid: u32, num_blocks: u8) void {
            self.active = true;
            self.completed = false;
            self.recovered = false;
            self.frame_id = fid;
            self.num_blocks = num_blocks;
            self.blocks_done = 0;
            for (0..num_blocks) |b| self.blocks[b].reset();
        }
    };

    pub const Loss = struct {
        expected: u32 = 0,
        missing: u32 = 0,
        burst: u8 = 0,

        pub fn permille(self: Loss) u16 {
            if (self.missing == 0) return 0;
            return @intCast(@max(1, (@as(u64, self.missing) * 1000 + self.expected / 2) / self.expected));
        }

        // Only advertised data shards count. Late parity is optional and
        // wholly unseen blocks have no observable shard count.
        fn record(self: *Loss, b: *const BlockState) void {
            self.expected +|= b.data_pkts;
            if (b.received_data == b.data_pkts) return;
            self.missing +|= b.data_pkts - b.received_data;
            var run: u8 = 0;
            for (b.present[0..b.data_pkts]) |seen| {
                run = if (seen) 0 else run + 1;
                self.burst = @max(self.burst, run);
            }
        }
    };

    fn retire(self: *FecFrameAssembler, slot: *FrameSlot) void {
        for (slot.blocks[0..slot.num_blocks]) |*b| {
            if (!b.done) self.loss.record(b);
        }
        slot.active = false;
    }

    pub fn shardLength(total: usize, index: usize, parity: usize) usize {
        if (parity != 0) return SHARD_PAYLOAD_BYTES;
        return @min(SHARD_PAYLOAD_BYTES, total - index * SHARD_PAYLOAD_BYTES);
    }

    loss: Loss = .{},
    slots: [NUM_SLOTS]FrameSlot = @splat(.{}),
    has_completed: bool = false,
    last_completed_fid: u32 = 0,
    fec_recovered_frames: u32 = 0,
    dropped_frames: u32 = 0,

    // Pre-allocated flat backing stores (Zero-Alloc on hot path)
    // Layout: slot_idx -> block_idx -> shard_idx -> SHARD_PAYLOAD_BYTES
    scratch: []u8,
    // Multi-block contiguous output buffer (used only when num_blocks > 1)
    reasm_buf: []u8,

    const SLOT_STRIDE: usize = MAX_BLOCKS * MAX_SHARDS_PER_BLOCK * SHARD_PAYLOAD_BYTES;
    const BLOCK_STRIDE: usize = MAX_SHARDS_PER_BLOCK * SHARD_PAYLOAD_BYTES;

    pub const PushResult = struct {
        frame: ?[]const u8 = null,
        frame_id: u32 = 0,
        flags: wire.VideoFrameFlags = .{},
        dropped_prev_frame: bool = false,
        fec_recovered: bool = false,
    };

    pub fn init(allocator: std.mem.Allocator) !FecFrameAssembler {
        const scratch = try allocator.alloc(u8, NUM_SLOTS * SLOT_STRIDE);
        errdefer allocator.free(scratch);
        const reasm_buf = try allocator.alloc(u8, MAX_BLOCKS * fec.MAX_DATA_SHARDS * SHARD_PAYLOAD_BYTES);
        return .{
            .scratch = scratch,
            .reasm_buf = reasm_buf,
        };
    }

    pub fn deinit(self: *FecFrameAssembler, allocator: std.mem.Allocator) void {
        allocator.free(self.reasm_buf);
        allocator.free(self.scratch);
    }

    fn blockMem(self: *FecFrameAssembler, slot_idx: usize, block_idx: usize) []u8 {
        const base = slot_idx * SLOT_STRIDE + block_idx * BLOCK_STRIDE;
        return self.scratch[base .. base + BLOCK_STRIDE];
    }

    pub inline fn encodeBlockMeta(block_idx: usize, num_blocks: usize) u16 {
        return @as(u16, @intCast(block_idx & 0xFF)) | (@as(u16, @intCast(num_blocks & 0xFF)) << 8);
    }

    pub fn pushShard(self: *FecFrameAssembler, vh: wire.VideoHeader, chunk: []const u8) PushResult {
        var res: PushResult = .{};

        const raw_nb: u8 = @truncate((vh.slice_offset >> 8) & 0xFF);
        const num_blocks: u8 = if (raw_nb == 0) 1 else raw_nb;
        const block_idx: u8 = @truncate(vh.slice_offset & 0xFF);

        const total_pkts = @as(usize, vh.data_pkts) + @as(usize, vh.parity_pkts);
        if (num_blocks == 0 or num_blocks > MAX_BLOCKS or block_idx >= num_blocks) return res;
        if (vh.data_pkts == 0 or vh.data_pkts > fec.MAX_DATA_SHARDS or vh.parity_pkts > fec.MAX_PARITY_SHARDS) return res;
        if (total_pkts > MAX_SHARDS_PER_BLOCK or vh.pkt_idx >= total_pkts or chunk.len > SHARD_PAYLOAD_BYTES) return res;

        // Only the last unprotected data packet of a block may be short
        if (chunk.len != SHARD_PAYLOAD_BYTES and (vh.parity_pkts != 0 or vh.pkt_idx != vh.data_pkts - 1 or chunk.len == 0)) {
            return res;
        }

        // Reject packets for frames already completed (or older than last completed by > 0)
        if (self.has_completed and @as(i32, @bitCast(vh.frame_id -% self.last_completed_fid)) <= 0) {
            return res;
        }

        // Locate existing slot or allocate/evict oldest slot
        var slot_idx: ?usize = null;
        for (0..NUM_SLOTS) |si| {
            if (self.slots[si].active and self.slots[si].frame_id == vh.frame_id) {
                slot_idx = si;
                break;
            }
        }
        if (slot_idx == null) {
            // Prefer inactive or already-completed slot first
            for (0..NUM_SLOTS) |si| {
                if (!self.slots[si].active or self.slots[si].completed) {
                    slot_idx = si;
                    break;
                }
            }
        }
        if (slot_idx == null) {
            // Both slots hold active incomplete frames: evict the older frame if incoming is newer
            var oldest_si: usize = 0;
            for (1..NUM_SLOTS) |si| {
                if (@as(i32, @bitCast(self.slots[si].frame_id -% self.slots[oldest_si].frame_id)) < 0) {
                    oldest_si = si;
                }
            }
            if (@as(i32, @bitCast(vh.frame_id -% self.slots[oldest_si].frame_id)) < 0) {
                return res; // Late shard older than both active slots
            }
            self.dropped_frames += 1;
            res.dropped_prev_frame = true;
            self.retire(&self.slots[oldest_si]);
            slot_idx = oldest_si;
        }

        const si = slot_idx.?;
        var slot = &self.slots[si];
        if (!slot.active or slot.frame_id != vh.frame_id) {
            slot.reset(vh.frame_id, num_blocks);
            slot.flags = vh.frame_flags;
        }
        if (slot.completed or slot.num_blocks != num_blocks or
            @as(u8, @bitCast(slot.flags)) != @as(u8, @bitCast(vh.frame_flags))) return res;

        var blk = &slot.blocks[block_idx];
        if (blk.done) return res;
        if (blk.data_pkts == 0) {
            blk.data_pkts = vh.data_pkts;
            blk.parity_pkts = vh.parity_pkts;
            blk.final_len = SHARD_PAYLOAD_BYTES;
        } else if (blk.data_pkts != vh.data_pkts or blk.parity_pkts != vh.parity_pkts) {
            return res;
        }
        if (blk.present[vh.pkt_idx]) return res;

        const bmem = self.blockMem(si, block_idx);
        const off = @as(usize, vh.pkt_idx) * SHARD_PAYLOAD_BYTES;
        @memcpy(bmem[off .. off + chunk.len], chunk);
        if (chunk.len < SHARD_PAYLOAD_BYTES) blk.final_len = chunk.len;
        blk.present[vh.pkt_idx] = true;
        blk.received_total += 1;
        if (vh.pkt_idx < vh.data_pkts) blk.received_data += 1;

        const k: usize = blk.data_pkts;
        const p: usize = blk.parity_pkts;

        if (blk.received_data < k) {
            if (p == 0 or blk.received_total < k) return res;
            var slices: [fec.MAX_TOTAL_SHARDS][]u8 = undefined;
            for (0..k + p) |idx| {
                const s_off = idx * SHARD_PAYLOAD_BYTES;
                slices[idx] = bmem[s_off .. s_off + SHARD_PAYLOAD_BYTES];
            }
            fec.decodeMissing(k, p, slices[0 .. k + p], blk.present[0 .. k + p]) catch return res;
            slot.recovered = true;
        }

        self.loss.record(blk);
        blk.done = true;
        slot.blocks_done += 1;
        if (slot.blocks_done < slot.num_blocks) return res;

        // A complete P picture cannot bypass an incomplete predecessor.
        // Hold it only while the other slot still contains that predecessor.
        if (!slot.flags.idr) {
            for (&self.slots) |*other| {
                if (other.active and !other.completed and other.blocks_done < other.num_blocks and other.frame_id +% 1 == slot.frame_id)
                    return res;
            }
        }
        return self.finish(si, res);
    }

    /// Call after consuming a returned frame, before pushing the next shard.
    /// The returned slice borrows the same storage as pushShard.
    pub fn popReady(self: *FecFrameAssembler) PushResult {
        if (!self.has_completed) return .{};
        for (&self.slots, 0..) |*slot, si| {
            if (slot.active and !slot.completed and slot.blocks_done == slot.num_blocks and
                slot.frame_id == self.last_completed_fid +% 1) return self.finish(si, .{});
        }
        return .{};
    }

    pub const StallInfo = struct {
        incomplete_fid: ?u32 = null,
        has_ready_successor: bool = false,
    };

    /// Reports the oldest incomplete active frame (and whether a completed successor
    /// is already waiting behind it) so the client can bound static-frame stalls.
    pub fn stallInfo(self: *const FecFrameAssembler) StallInfo {
        var oldest_fid: ?u32 = null;
        for (&self.slots) |*slot| {
            if (slot.active and !slot.completed and slot.blocks_done < slot.num_blocks) {
                if (oldest_fid == null or @as(i32, @bitCast(slot.frame_id -% oldest_fid.?)) < 0) {
                    oldest_fid = slot.frame_id;
                }
            }
        }
        const inc = oldest_fid orelse return .{};
        var has_succ = false;
        for (&self.slots) |*slot| {
            if (slot.active and !slot.completed and slot.blocks_done == slot.num_blocks and
                @as(i32, @bitCast(slot.frame_id -% inc)) > 0)
            {
                has_succ = true;
                break;
            }
        }
        return .{ .incomplete_fid = inc, .has_ready_successor = has_succ };
    }

    /// Evicts the oldest incomplete frame (and any P-frame successor waiting behind it)
    /// once its reorder deadline expires, returning the dropped frame_id for NACK/IDR.
    pub fn expireIncomplete(self: *FecFrameAssembler) ?u32 {
        var oldest_si: ?usize = null;
        for (&self.slots, 0..) |*slot, si| {
            if (slot.active and !slot.completed and slot.blocks_done < slot.num_blocks) {
                if (oldest_si == null or @as(i32, @bitCast(slot.frame_id -% self.slots[oldest_si.?].frame_id)) < 0) {
                    oldest_si = si;
                }
            }
        }
        const si = oldest_si orelse return null;
        const dropped_fid = self.slots[si].frame_id;
        self.retire(&self.slots[si]);
        self.dropped_frames += 1;
        // Also clear non-IDR successors held behind this dropped predecessor since their
        // reference chain is now broken; the caller requests a fresh IDR immediately.
        for (&self.slots) |*slot| {
            if (slot.active and !slot.completed and !slot.flags.idr and
                @as(i32, @bitCast(slot.frame_id -% dropped_fid)) > 0)
            {
                self.retire(slot);
            }
        }
        return dropped_fid;
    }

    fn finish(self: *FecFrameAssembler, si: usize, initial: PushResult) PushResult {
        var res = initial;
        const slot = &self.slots[si];
        const first = self.blockMem(si, 0);
        if (slot.blocks[0].data_pkts == 1 and slot.blocks[0].final_len < 4) {
            slot.active = false;
            self.dropped_frames +%= 1;
            res.dropped_prev_frame = true;
            return res;
        }
        const size: usize = std.mem.bytesToValue(u32, first[0..4]);
        const raw = size + 4;
        const shards = (raw + SHARD_PAYLOAD_BYTES - 1) / SHARD_PAYLOAD_BYTES;
        const normal = blockCount(shards, false) == slot.num_blocks;
        const storm = !normal and slot.flags.idr and shards <= MAX_STORM_SHARDS and
            blockCount(shards, true) == slot.num_blocks;
        var valid = size >= 4 and (normal or storm);
        var remaining = shards;
        var offset: usize = 0;
        for (0..slot.num_blocks) |bi| {
            const blk = &slot.blocks[bi];
            const left = slot.num_blocks - bi;
            const expected = (remaining + left - 1) / left;
            if (!valid or blk.data_pkts != expected or (storm and blk.parity_pkts != expected) or
                (blk.final_len != SHARD_PAYLOAD_BYTES and
                    (left != 1 or blk.final_len != (raw - 1) % SHARD_PAYLOAD_BYTES + 1)))
            {
                valid = false;
                break;
            }
            remaining -= expected;
            const bytes = @min(expected * SHARD_PAYLOAD_BYTES, raw - offset);
            if (slot.num_blocks > 1)
                @memcpy(self.reasm_buf[offset..][0..bytes], self.blockMem(si, bi)[0..bytes]);
            offset += bytes;
        }
        if (!valid or remaining != 0 or offset != raw) {
            slot.active = false;
            self.dropped_frames +%= 1;
            res.dropped_prev_frame = true;
            return res;
        }

        slot.completed = true;
        self.has_completed = true;
        self.last_completed_fid = slot.frame_id;
        for (&self.slots) |*old| {
            if (old.active and @as(i32, @bitCast(old.frame_id -% slot.frame_id)) < 0) self.retire(old);
        }
        res.frame_id = slot.frame_id;
        res.flags = slot.flags;
        res.fec_recovered = slot.recovered;
        if (slot.recovered) self.fec_recovered_frames +%= 1;
        res.frame = if (slot.num_blocks == 1) first[4..raw] else self.reasm_buf[4..raw];
        return res;
    }
};

test "FecFrameAssembler multi-block RS-FEC recovery and out-of-order frame tolerance" {
    const allocator = std.testing.allocator;
    var asm_inst = try FecFrameAssembler.init(allocator);
    defer asm_inst.deinit(allocator);

    // Build a 140 KB synthetic IDR frame (> 96 shards -> 2 FEC blocks!)
    const big_len: usize = 140_000;
    const big_bs = try allocator.alloc(u8, big_len);
    defer allocator.free(big_bs);
    for (big_bs, 0..) |*b, idx| b.* = @truncate((idx *% 37) ^ 0xA5);

    const shard_sz = FecFrameAssembler.SHARD_PAYLOAD_BYTES;
    const total_raw = 4 + big_len;
    const total_data = (total_raw + shard_sz - 1) / shard_sz; // 125 shards -> 2 blocks (63 + 62)
    const num_blocks: usize = (total_data + fec.MAX_DATA_SHARDS - 1) / fec.MAX_DATA_SHARDS;
    try std.testing.expectEqual(@as(usize, 2), num_blocks);

    // Prepare frame 10 (multi-block) and frame 11 (small single-block)
    var parity_mem: [4][shard_sz]u8 = undefined;
    var data_mem: [fec.MAX_DATA_SHARDS][shard_sz]u8 = undefined;
    var data_ptrs: [fec.MAX_DATA_SHARDS][]const u8 = undefined;
    var parity_ptrs: [4][]u8 = undefined;

    // Push first packet of frame 11 BEFORE frame 10 completes (simulates WAN reordering!)
    var f11_shard0: [shard_sz]u8 = @splat(0);
    const f11_len: u32 = 2000;
    @memcpy(f11_shard0[0..4], std.mem.asBytes(&f11_len));
    @memset(f11_shard0[4..], 0x55);
    const r_early = asm_inst.pushShard(.{
        .frame_id = 11,
        .pkt_idx = 0,
        .data_pkts = 2,
        .parity_pkts = 0,
        .frame_flags = .{},
        .ltr_slot = 0,
        .slice_offset = FecFrameAssembler.encodeBlockMeta(0, 1),
    }, &f11_shard0);
    try std.testing.expect(r_early.frame == null);
    try std.testing.expect(!r_early.dropped_prev_frame);

    // Now send frame 10 across 2 blocks, DROPPING 2 data shards in EVERY block!
    const len_bytes: [4]u8 = @bitCast(@as(u32, @intCast(big_len)));
    var global_shard_idx: usize = 0;
    var got_frame10: ?[]const u8 = null;

    for (0..num_blocks) |bi| {
        const rem = total_data - global_shard_idx;
        const blocks_left = num_blocks - bi;
        const k = (rem + blocks_left - 1) / blocks_left;
        const p: usize = 4;

        for (0..k) |di| {
            @memset(&data_mem[di], 0);
            const g_off = (global_shard_idx + di) * shard_sz;
            if (g_off == 0) {
                @memcpy(data_mem[di][0..4], &len_bytes);
                const take = @min(shard_sz - 4, big_len);
                @memcpy(data_mem[di][4 .. 4 + take], big_bs[0..take]);
            } else {
                const bs_off = g_off - 4;
                if (bs_off < big_len) {
                    const take = @min(shard_sz, big_len - bs_off);
                    @memcpy(data_mem[di][0..take], big_bs[bs_off .. bs_off + take]);
                }
            }
            data_ptrs[di] = &data_mem[di];
        }
        for (0..p) |pi| parity_ptrs[pi] = &parity_mem[pi];
        try fec.encodeParity(data_ptrs[0..k], parity_ptrs[0..p]);

        // Transmit all shards EXCEPT data shard 0 and data shard 5 (dropped!)
        for (0..k + p) |idx| {
            if (idx == 0 or idx == 5) continue;
            const payload: []const u8 = if (idx < k) data_ptrs[idx] else parity_ptrs[idx - k];
            const pr = asm_inst.pushShard(.{
                .frame_id = 10,
                .pkt_idx = @intCast(idx),
                .data_pkts = @intCast(k),
                .parity_pkts = @intCast(p),
                .frame_flags = .{ .idr = true },
                .ltr_slot = 0,
                .slice_offset = FecFrameAssembler.encodeBlockMeta(bi, num_blocks),
            }, payload);
            try std.testing.expect(!pr.dropped_prev_frame);
            if (pr.frame) |f| got_frame10 = f;
        }
        global_shard_idx += k;
    }

    try std.testing.expect(got_frame10 != null);
    try std.testing.expectEqual(4, asm_inst.loss.missing);
    try std.testing.expectEqual(1, asm_inst.loss.burst);
    try std.testing.expectEqualSlices(u8, big_bs, got_frame10.?);
    try std.testing.expectEqual(@as(u32, 0), asm_inst.dropped_frames);

    // Now finish frame 11 -> must STILL complete cleanly!
    var f11_shard1: [shard_sz]u8 = @splat(0x55);
    const r_f11 = asm_inst.pushShard(.{
        .frame_id = 11,
        .pkt_idx = 1,
        .data_pkts = 2,
        .parity_pkts = 0,
        .frame_flags = .{},
        .ltr_slot = 0,
        .slice_offset = FecFrameAssembler.encodeBlockMeta(0, 1),
    }, f11_shard1[0 .. 2004 - shard_sz]);
    try std.testing.expect(r_f11.frame != null);
    try std.testing.expectEqual(@as(usize, 2000), r_f11.frame.?.len);
    try std.testing.expectEqual(@as(u32, 0), asm_inst.dropped_frames);
}

test "malformed length does not poison watermark and completed P waits for predecessor" {
    const alloc = std.testing.allocator;
    var a = try FecFrameAssembler.init(alloc);
    defer a.deinit(alloc);
    var h: wire.VideoHeader = .{ .frame_id = 99, .pkt_idx = 0, .data_pkts = 1, .parity_pkts = 0, .frame_flags = .{}, .ltr_slot = 0, .slice_offset = 0 };
    var buf: [1124]u8 = @splat(0);
    const size: u32 = 1200;
    @memcpy(buf[0..4], std.mem.asBytes(&size));
    try std.testing.expect(a.pushShard(h, &buf).dropped_prev_frame);
    try std.testing.expect(!a.has_completed);
    h.frame_id = 0xffffffff;
    h.data_pkts = 2;
    try std.testing.expect(a.pushShard(h, &buf).frame == null);
    h.frame_id = 0;
    h.data_pkts = 1;
    try std.testing.expect(a.pushShard(h, &.{ 4, 0, 0, 0, 1, 2, 3, 4 }).frame == null);
    h.frame_id = 0xffffffff;
    h.data_pkts = 2;
    h.pkt_idx = 1;
    h.frame_flags.chroma_444 = true;
    try std.testing.expect(a.pushShard(h, buf[0..80]).frame == null);
    h.frame_flags.chroma_444 = false;
    const older = a.pushShard(h, buf[0..80]);
    try std.testing.expectEqual(@as(usize, 1200), older.frame.?.len);
    const newer = a.popReady();
    try std.testing.expectEqual(@as(u32, 0), newer.frame_id);
    try std.testing.expectEqualSlices(u8, &.{ 1, 2, 3, 4 }, newer.frame.?);
    try std.testing.expect(a.popReady().frame == null);
}

test "maximum eight-block frame in reverse block order" {
    const alloc = std.testing.allocator;
    var a = try FecFrameAssembler.init(alloc);
    defer a.deinit(alloc);
    const n = FecFrameAssembler.MAX_BLOCKS;
    const k = fec.MAX_DATA_SHARDS;
    const bytes = FecFrameAssembler.SHARD_PAYLOAD_BYTES;
    const len: u32 = n * k * bytes - 4;
    var got: ?[]const u8 = null;
    for (0..n) |i| {
        const block = n - 1 - i;
        for (0..k) |j| {
            var payload: [bytes]u8 = @splat(@truncate(block * k + j));
            if (block == 0 and j == 0) @memcpy(payload[0..4], std.mem.asBytes(&len));
            const res = a.pushShard(.{
                .frame_id = 42,
                .pkt_idx = @intCast(j),
                .data_pkts = k,
                .parity_pkts = 0,
                .frame_flags = .{ .idr = true },
                .ltr_slot = 0,
                .slice_offset = FecFrameAssembler.encodeBlockMeta(block, n),
            }, &payload);
            if (res.frame) |f| got = f;
        }
    }
    try std.testing.expectEqual(@as(usize, len), got.?.len);
    for (0..n * k) |j| try std.testing.expectEqual(@as(u8, @truncate(j)), got.?[(j + 1) * bytes - 5]);
}

test "static freeze stallInfo and expireIncomplete unblock stalled successor" {
    const alloc = std.testing.allocator;
    var a = try FecFrameAssembler.init(alloc);
    defer a.deinit(alloc);
    var p1: [8]u8 = .{ 4, 0, 0, 0, 10, 20, 30, 40 };
    const r1 = a.pushShard(.{ .frame_id = 1, .pkt_idx = 0, .data_pkts = 1, .parity_pkts = 0, .frame_flags = .{ .idr = true }, .ltr_slot = 0, .slice_offset = 0 }, &p1);
    try std.testing.expect(r1.frame != null);

    // Frame 2 arrives partially (1 of 2 data shards), then Frame 3 (P) arrives completely before static desktop
    var p2: [FecFrameAssembler.SHARD_PAYLOAD_BYTES]u8 = @splat(0x22);
    const r2 = a.pushShard(.{ .frame_id = 2, .pkt_idx = 0, .data_pkts = 2, .parity_pkts = 0, .frame_flags = .{}, .ltr_slot = 0, .slice_offset = 0 }, &p2);
    try std.testing.expect(r2.frame == null);

    var p3: [8]u8 = .{ 4, 0, 0, 0, 1, 2, 3, 4 };
    const r3 = a.pushShard(.{ .frame_id = 3, .pkt_idx = 0, .data_pkts = 1, .parity_pkts = 0, .frame_flags = .{}, .ltr_slot = 0, .slice_offset = 0 }, &p3);
    try std.testing.expect(r3.frame == null);
    try std.testing.expect(!r3.dropped_prev_frame);

    const st = a.stallInfo();
    try std.testing.expectEqual(@as(?u32, 2), st.incomplete_fid);
    try std.testing.expect(st.has_ready_successor);

    const dropped = a.expireIncomplete();
    try std.testing.expectEqual(@as(?u32, 2), dropped);
    try std.testing.expectEqual(@as(?u32, null), a.stallInfo().incomplete_fid);
    try std.testing.expectEqual(@as(u64, 1), a.dropped_frames);

    // Recovery IDR frame 4 completes immediately
    const r4 = a.pushShard(.{ .frame_id = 4, .pkt_idx = 0, .data_pkts = 1, .parity_pkts = 0, .frame_flags = .{ .idr = true }, .ltr_slot = 0, .slice_offset = 0 }, &p1);
    try std.testing.expect(r4.frame != null);
    try std.testing.expectEqual(@as(u32, 4), r4.frame_id);
}

test "one-byte unprotected tail and observed data loss" {
    const A = FecFrameAssembler;
    var a = try A.init(std.testing.allocator);
    defer a.deinit(std.testing.allocator);
    var raw: [1125]u8 = @splat(17);
    std.mem.writeInt(u32, raw[0..4], 1121, .little);
    var h: wire.VideoHeader = .{ .frame_id = 1, .pkt_idx = 0, .data_pkts = 2, .parity_pkts = 0, .frame_flags = .{}, .ltr_slot = 0, .slice_offset = 0 };
    var header: [wire.VIDEO_HEADER_SIZE]u8 = undefined;
    for (0..2) |i| {
        h.pkt_idx = @intCast(i);
        h.encode(&header);
        const len = A.shardLength(raw.len, i, 0);
        const r = a.pushShard(wire.VideoHeader.decode(&header), raw[i * 1124 ..][0..len]);
        if (i == 1) try std.testing.expectEqualSlices(u8, raw[4..], r.frame.?);
    }
    try std.testing.expectEqual(1124, A.shardLength(raw.len, 1, 1));
    h.frame_id = 2;
    h.data_pkts = 4;
    h.pkt_idx = 0;
    _ = a.pushShard(h, raw[0..1124]);
    _ = a.pushShard(h, raw[0..1124]);
    _ = a.expireIncomplete();
    try std.testing.expectEqual(500, a.loss.permille());
    try std.testing.expectEqual(3, a.loss.burst);
}

test "FIFO catch-up decodes a 250 ms burst in order with one latest picture" {
    var a = try FecFrameAssembler.init(std.testing.allocator);
    defer a.deinit(std.testing.allocator);
    var decoded: u32 = 0;
    var latest: ?u8 = null;
    for (1..16) |fid| {
        const payload = [_]u8{ 4, 0, 0, 0, @intCast(fid), 0, 0, 0 };
        var r = a.pushShard(.{
            .frame_id = @intCast(fid),
            .pkt_idx = 0,
            .data_pkts = 1,
            .parity_pkts = 0,
            .frame_flags = .{ .idr = fid == 1 },
            .ltr_slot = 0,
            .slice_offset = 0,
        }, &payload);
        while (r.frame) |frame| : (r = a.popReady()) {
            decoded += 1;
            try std.testing.expectEqual(decoded, r.frame_id);
            latest = frame[0];
        }
    }
    try std.testing.expectEqual(15, decoded);
    try std.testing.expectEqual(15, latest.?);
    try std.testing.expectEqual(0, a.dropped_frames);
}

test "compact recovery IDRs survive alternating 50 percent loss in every block" {
    const alloc = std.testing.allocator;
    var a = try FecFrameAssembler.init(alloc);
    defer a.deinit(alloc);
    const bytes = FecFrameAssembler.SHARD_PAYLOAD_BYTES;
    const limit = fec.MAX_PARITY_SHARDS;
    var data: [48][bytes]u8 = undefined;
    var parity: [limit][bytes]u8 = undefined;
    var src: [limit][]const u8 = undefined;
    var dst: [limit][]u8 = undefined;
    for (&dst, 0..) |*s, i| s.* = &parity[i];
    var rng = std.Random.DefaultPrng.init(7282);
    rng.random().bytes(std.mem.asBytes(&data));
    var completed: usize = 0;
    for (17..49) |n| {
        const len: u32 = @intCast(n * bytes - 37);
        @memcpy(data[0][0..4], std.mem.asBytes(&len));
        const blocks = (n + limit - 1) / limit;
        var start: usize = 0;
        for (0..blocks) |bi| {
            const left = blocks - bi;
            const k = (n - start + left - 1) / left;
            for (0..k) |i| src[i] = &data[start + i];
            try fec.encodeParity(src[0..k], dst[0..k]);
            for (0..k) |j| {
                const idx = 2 * j + 1; // drop shard zero, including the length prefix
                const r = a.pushShard(.{
                    .frame_id = @intCast(n),
                    .pkt_idx = @intCast(idx),
                    .data_pkts = @intCast(k),
                    .parity_pkts = @intCast(k),
                    .frame_flags = .{ .idr = true },
                    .ltr_slot = 0,
                    .slice_offset = FecFrameAssembler.encodeBlockMeta(bi, blocks),
                }, if (idx < k) src[idx] else dst[idx - k]);
                if (r.frame) |frame| {
                    try std.testing.expectEqualSlices(u8, std.mem.asBytes(&data)[4..][0..len], frame);
                    completed += 1;
                }
            }
            start += k;
        }
    }
    try std.testing.expectEqual(@as(usize, 32), completed);
}

test "compact blocks require an IDR with full parity in every block" {
    const alloc = std.testing.allocator;
    var a = try FecFrameAssembler.init(alloc);
    defer a.deinit(alloc);
    const bytes = FecFrameAssembler.SHARD_PAYLOAD_BYTES;
    const len: u32 = 18 * bytes - 4;
    var shard: [bytes]u8 = @splat(0);
    @memcpy(shard[0..4], std.mem.asBytes(&len));
    for (0..2) |case| {
        for (0..18) |i| {
            const r = a.pushShard(.{
                .frame_id = @intCast(case + 1),
                .pkt_idx = @intCast(i % 9),
                .data_pkts = 9,
                .parity_pkts = if (case == 1 and i >= 9) 8 else 9,
                .frame_flags = .{ .idr = case == 1 },
                .ltr_slot = 0,
                .slice_offset = FecFrameAssembler.encodeBlockMeta(i / 9, 2),
            }, &shard);
            try std.testing.expect(r.frame == null);
            if (i == 17) try std.testing.expect(r.dropped_prev_frame);
        }
    }
}
