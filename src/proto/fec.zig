const std = @import("std");
const builtin = @import("builtin");

/// Maximum shards per FEC block (K <= 96 data (~108 KB) + P <= 16 parity = 112 shards).
pub const MAX_DATA_SHARDS: usize = 96;
pub const MAX_PARITY_SHARDS: usize = 16;
pub const MAX_TOTAL_SHARDS: usize = MAX_DATA_SHARDS + MAX_PARITY_SHARDS;

/// GF(2^8) defined by the AES irreducible polynomial x^8 + x^4 + x^3 + x + 1 (0x11B).
/// Matching 0x11B allows direct 32-byte parallel hardware multiplication using Intel GFNI (`vgf2p8mulb`).
pub const GF_POLY: u16 = 0x11B;

pub const has_avx2_gfni: bool = blk: {
    if (builtin.cpu.arch != .x86_64) break :blk false;
    break :blk std.Target.x86.featureSetHas(builtin.cpu.features, .gfni) and
        std.Target.x86.featureSetHas(builtin.cpu.features, .avx2);
};

// ---------------------------------------------------------------------------
// Comptime GF(2^8) Tables over 0x11B (generator g = 0x03)
// ---------------------------------------------------------------------------

const GfTables = struct {
    exp: [512]u8,
    log: [256]u8,
    inv: [256]u8,
    /// 4-bit nibble lookup tables for fast SIMD/scalar fallback when GFNI is unavailable
    mul_lo: [256][16]u8,
    mul_hi: [256][16]u8,
};

fn gfMulScalarComptime(a_in: u8, b_in: u8) u8 {
    var a: u8 = a_in;
    var b: u8 = b_in;
    var p: u8 = 0;
    for (0..8) |_| {
        if ((b & 1) != 0) p ^= a;
        const hi = (a & 0x80) != 0;
        a <<= 1;
        if (hi) a ^= @truncate(GF_POLY);
        b >>= 1;
    }
    return p;
}

const gf_tables: GfTables = blk: {
    @setEvalBranchQuota(1_000_000);
    var t: GfTables = .{
        .exp = undefined,
        .log = @splat(0),
        .inv = @splat(0),
        .mul_lo = undefined,
        .mul_hi = undefined,
    };
    // 0x03 is a primitive element in GF(2^8) / 0x11B
    var x: u8 = 1;
    for (0..255) |i| {
        t.exp[i] = x;
        t.exp[i + 255] = x;
        t.log[x] = @intCast(i);
        x = gfMulScalarComptime(x, 0x03);
    }
    t.exp[510] = t.exp[0];
    t.exp[511] = t.exp[1];

    t.inv[0] = 0;
    for (1..256) |i| {
        t.inv[i] = t.exp[255 - @as(usize, t.log[i])];
    }

    for (0..256) |c| {
        for (0..16) |n| {
            t.mul_lo[c][n] = gfMulScalarComptime(@intCast(c), @intCast(n));
            t.mul_hi[c][n] = gfMulScalarComptime(@intCast(c), @intCast(n << 4));
        }
    }
    break :blk t;
};

pub inline fn gfMul(a: u8, b: u8) u8 {
    if (a == 0 or b == 0) return 0;
    return gf_tables.exp[@as(usize, gf_tables.log[a]) + @as(usize, gf_tables.log[b])];
}

pub inline fn gfInv(a: u8) u8 {
    return gf_tables.inv[a];
}

const Vec32 = @Vector(32, u8);

inline fn gfniMulVec32(a: Vec32, coeff: Vec32) Vec32 {
    return asm ("vgf2p8mulb %[b], %[a], %[out]"
        : [out] "=x" (-> Vec32),
        : [a] "x" (a),
          [b] "x" (coeff),
    );
}

const has_avx2 = builtin.cpu.arch == .x86_64 and std.Target.x86.featureSetHas(builtin.cpu.features, .avx2);

inline fn shuffle(table: anytype, idx: @TypeOf(table)) @TypeOf(table) {
    return asm ("vpshufb %[idx], %[table], %[out]"
        : [out] "=x" (-> @TypeOf(table)),
        : [table] "x" (table),
          [idx] "x" (idx),
    );
}

fn nibbleAdd(dst: []u8, src: []const u8, c: u8) void {
    const lo = gf_tables.mul_lo[c];
    const hi = gf_tables.mul_hi[c];
    var i: usize = 0;
    if (comptime has_avx2) {
        // VPSHUFB addresses each 128-bit lane independently.
        const lt: Vec32 = lo ++ lo;
        const ht: Vec32 = hi ++ hi;
        const mask: Vec32 = @splat(15);
        while (i + 32 <= src.len) : (i += 32) {
            const v: Vec32 = src[i..][0..32].*;
            const d: Vec32 = dst[i..][0..32].*;
            const words: @Vector(16, u16) = @bitCast(v);
            const upper: Vec32 = @bitCast(words >> @splat(4));
            dst[i..][0..32].* = d ^ shuffle(lt, v & mask) ^ shuffle(ht, upper & mask);
        }
        if (i + 16 <= src.len) {
            const V = @Vector(16, u8);
            const v: V = src[i..][0..16].*;
            const d: V = dst[i..][0..16].*;
            const m: V = @splat(15);
            const w: @Vector(8, u16) = @bitCast(v);
            const upper: V = @bitCast(w >> @splat(4));
            dst[i..][0..16].* = d ^ shuffle(@as(V, lo), v & m) ^ shuffle(@as(V, hi), upper & m);
            i += 16;
        }
    }
    while (i < src.len) : (i += 1) {
        const b = src[i];
        dst[i] ^= lo[b & 15] ^ hi[b >> 4];
    }
}

/// Core hot loop: `dst[i] ^= gfMul(src[i], coeff)` for all `i in 0..dst.len`.
/// Automatically uses 4x-unrolled AVX2+GFNI (`vgf2p8mulb`) on Lunar Lake / Arc 130V.
pub fn mulAddSlice(dst: []u8, src: []const u8, coeff: u8) void {
    std.debug.assert(dst.len == src.len);
    if (coeff == 0) return;
    if (coeff == 1) {
        xorSlice(dst, src);
        return;
    }

    var i: usize = 0;
    const len = dst.len;

    if (comptime has_avx2_gfni) {
        const cvec: Vec32 = @splat(coeff);
        // 4x unrolled (128 bytes per iteration) for maximum L1/L2 bandwidth
        while (i + 128 <= len) : (i += 128) {
            inline for (0..4) |u| {
                const off = i + u * 32;
                const sv: Vec32 = src[off..][0..32].*;
                const dv: Vec32 = dst[off..][0..32].*;
                const res = dv ^ gfniMulVec32(sv, cvec);
                dst[off..][0..32].* = res;
            }
        }
        while (i + 32 <= len) : (i += 32) {
            const sv: Vec32 = src[i..][0..32].*;
            const dv: Vec32 = dst[i..][0..32].*;
            dst[i..][0..32].* = dv ^ gfniMulVec32(sv, cvec);
        }
    }
    if (i < len) nibbleAdd(dst[i..], src[i..], coeff);
}

pub fn xorSlice(dst: []u8, src: []const u8) void {
    std.debug.assert(dst.len == src.len);
    var i: usize = 0;
    const len = dst.len;
    while (i + 32 <= len) : (i += 32) {
        const sv: Vec32 = src[i..][0..32].*;
        const dv: Vec32 = dst[i..][0..32].*;
        dst[i..][0..32].* = dv ^ sv;
    }
    while (i < len) : (i += 1) {
        dst[i] ^= src[i];
    }
}

// ---------------------------------------------------------------------------
// Systematic Cauchy Reed-Solomon Encoder & Decoder (Zero-Alloc)
// ---------------------------------------------------------------------------

/// Cauchy matrix entry for parity row `p` (0..MAX_PARITY_SHARDS-1) and data col `d` (0..MAX_DATA_SHARDS-1):
/// M[p][d] = 1 / ((MAX_DATA_SHARDS + p) XOR d) in GF(2^8)/0x11B.
/// Every square submatrix of a Cauchy matrix is guaranteed invertible!
inline fn cauchyEntry(p: usize, d: usize) u8 {
    const x: u8 = @intCast(MAX_DATA_SHARDS + p);
    const y: u8 = @intCast(d);
    return gfInv(x ^ y);
}

/// Generates `parity_shards.len` systematic parity shards from `data_shards`.
/// Zero heap allocations. All shards must have equal length.
pub fn encodeParity(
    data_shards: []const []const u8,
    parity_shards: []const []u8,
) error{ InvalidDimensions, ShardLengthMismatch }!void {
    const k = data_shards.len;
    const p = parity_shards.len;
    if (k == 0 or k > MAX_DATA_SHARDS or p == 0 or p > MAX_PARITY_SHARDS) {
        return error.InvalidDimensions;
    }
    const shard_len = data_shards[0].len;
    for (data_shards) |s| if (s.len != shard_len) return error.ShardLengthMismatch;
    for (parity_shards) |s| if (s.len != shard_len) return error.ShardLengthMismatch;

    // Fast path: 1 parity shard = pure XOR (all-1s row)
    if (p == 1) {
        @memcpy(parity_shards[0], data_shards[0]);
        for (data_shards[1..]) |ds| {
            xorSlice(parity_shards[0], ds);
        }
        return;
    }

    var first: usize = 0;
    if (comptime has_avx2_gfni) {
        // Keep four parity rows in YMM registers across all data columns (zero parity L1d traffic: ~1.07 us / ~70 GB/s on Lunar Lake!).
        while (shard_len >= 64 and first + 4 <= p) : (first += 4) {
            const p0 = parity_shards[first + 0];
            const p1 = parity_shards[first + 1];
            const p2 = parity_shards[first + 2];
            const p3 = parity_shards[first + 3];
            var off: usize = 0;
            while (true) {
                var sums: [4][2]Vec32 = @splat(@splat(@splat(0)));
                for (data_shards, 0..) |ds, di| {
                    const x: Vec32 = ds[off..][0..32].*;
                    const y: Vec32 = ds[off + 32 ..][0..32].*;
                    inline for (0..4) |r| {
                        const c: Vec32 = @splat(cauchyEntry(first + r, di));
                        sums[r][0] ^= gfniMulVec32(x, c);
                        sums[r][1] ^= gfniMulVec32(y, c);
                    }
                }
                p0[off..][0..32].* = sums[0][0];
                p0[off + 32 ..][0..32].* = sums[0][1];
                p1[off..][0..32].* = sums[1][0];
                p1[off + 32 ..][0..32].* = sums[1][1];
                p2[off..][0..32].* = sums[2][0];
                p2[off + 32 ..][0..32].* = sums[2][1];
                p3[off..][0..32].* = sums[3][0];
                p3[off + 32 ..][0..32].* = sums[3][1];
                if (off == shard_len - 64) break;
                off = @min(off + 64, shard_len - 64);
            }
        }
        // Two-row GFNI remainder so P=2,3,6,7... never fall back to per-row reloads.
        while (shard_len >= 64 and first + 2 <= p) : (first += 2) {
            const p0 = parity_shards[first + 0];
            const p1 = parity_shards[first + 1];
            var off: usize = 0;
            while (true) {
                var sums: [2][2]Vec32 = @splat(@splat(@splat(0)));
                for (data_shards, 0..) |ds, di| {
                    const x: Vec32 = ds[off..][0..32].*;
                    const y: Vec32 = ds[off + 32 ..][0..32].*;
                    inline for (0..2) |r| {
                        const c: Vec32 = @splat(cauchyEntry(first + r, di));
                        sums[r][0] ^= gfniMulVec32(x, c);
                        sums[r][1] ^= gfniMulVec32(y, c);
                    }
                }
                p0[off..][0..32].* = sums[0][0];
                p0[off + 32 ..][0..32].* = sums[0][1];
                p1[off..][0..32].* = sums[1][0];
                p1[off + 32 ..][0..32].* = sums[1][1];
                if (off == shard_len - 64) break;
                off = @min(off + 64, shard_len - 64);
            }
        }
    } else if (comptime has_avx2) {
        // Zen 3 (Ryzen 5 5600X) 4-row data-outer AVX2 vpshufb kernel:
        // Hoists the 8 nibble lookup tables (lt[0..3], ht[0..3]) ONCE per data shard
        // (16x total instead of per-stripe) and extracts v_lo/v_hi ONCE across all 4 parity rows.
        // Parity shards (~4.8 KB) stay 100% resident in L1d; di==0 stores directly (no @memset/load).
        const mask: Vec32 = @splat(15);
        const V16 = @Vector(16, u8);
        const mask16: V16 = @splat(15);
        while (shard_len >= 32 and first + 4 <= p) : (first += 4) {
            const p0 = parity_shards[first + 0];
            const p1 = parity_shards[first + 1];
            const p2 = parity_shards[first + 2];
            const p3 = parity_shards[first + 3];
            for (data_shards, 0..) |ds, di| {
                const c0 = cauchyEntry(first + 0, di);
                const c1 = cauchyEntry(first + 1, di);
                const c2 = cauchyEntry(first + 2, di);
                const c3 = cauchyEntry(first + 3, di);
                const lo0 = gf_tables.mul_lo[c0];
                const hi0 = gf_tables.mul_hi[c0];
                const lo1 = gf_tables.mul_lo[c1];
                const hi1 = gf_tables.mul_hi[c1];
                const lo2 = gf_tables.mul_lo[c2];
                const hi2 = gf_tables.mul_hi[c2];
                const lo3 = gf_tables.mul_lo[c3];
                const hi3 = gf_tables.mul_hi[c3];
                const lt0: Vec32 = lo0 ++ lo0;
                const ht0: Vec32 = hi0 ++ hi0;
                const lt1: Vec32 = lo1 ++ lo1;
                const ht1: Vec32 = hi1 ++ hi1;
                const lt2: Vec32 = lo2 ++ lo2;
                const ht2: Vec32 = hi2 ++ hi2;
                const lt3: Vec32 = lo3 ++ lo3;
                const ht3: Vec32 = hi3 ++ hi3;

                var off: usize = 0;
                if (di == 0) {
                    while (off + 32 <= shard_len) : (off += 32) {
                        const v: Vec32 = ds[off..][0..32].*;
                        const v_lo: Vec32 = v & mask;
                        const words: @Vector(16, u16) = @bitCast(v);
                        const v_hi: Vec32 = @as(Vec32, @bitCast(words >> @splat(4))) & mask;
                        p0[off..][0..32].* = shuffle(lt0, v_lo) ^ shuffle(ht0, v_hi);
                        p1[off..][0..32].* = shuffle(lt1, v_lo) ^ shuffle(ht1, v_hi);
                        p2[off..][0..32].* = shuffle(lt2, v_lo) ^ shuffle(ht2, v_hi);
                        p3[off..][0..32].* = shuffle(lt3, v_lo) ^ shuffle(ht3, v_hi);
                    }
                    if (off + 16 <= shard_len) {
                        const v: V16 = ds[off..][0..16].*;
                        const v_lo: V16 = v & mask16;
                        const w: @Vector(8, u16) = @bitCast(v);
                        const v_hi: V16 = @as(V16, @bitCast(w >> @splat(4))) & mask16;
                        p0[off..][0..16].* = shuffle(@as(V16, lo0), v_lo) ^ shuffle(@as(V16, hi0), v_hi);
                        p1[off..][0..16].* = shuffle(@as(V16, lo1), v_lo) ^ shuffle(@as(V16, hi1), v_hi);
                        p2[off..][0..16].* = shuffle(@as(V16, lo2), v_lo) ^ shuffle(@as(V16, hi2), v_hi);
                        p3[off..][0..16].* = shuffle(@as(V16, lo3), v_lo) ^ shuffle(@as(V16, hi3), v_hi);
                        off += 16;
                    }
                    while (off < shard_len) : (off += 1) {
                        const b = ds[off];
                        const bl = b & 15;
                        const bh = b >> 4;
                        p0[off] = lo0[bl] ^ hi0[bh];
                        p1[off] = lo1[bl] ^ hi1[bh];
                        p2[off] = lo2[bl] ^ hi2[bh];
                        p3[off] = lo3[bl] ^ hi3[bh];
                    }
                } else {
                    while (off + 32 <= shard_len) : (off += 32) {
                        const v: Vec32 = ds[off..][0..32].*;
                        const v_lo: Vec32 = v & mask;
                        const words: @Vector(16, u16) = @bitCast(v);
                        const v_hi: Vec32 = @as(Vec32, @bitCast(words >> @splat(4))) & mask;
                        p0[off..][0..32].* = @as(Vec32, p0[off..][0..32].*) ^ shuffle(lt0, v_lo) ^ shuffle(ht0, v_hi);
                        p1[off..][0..32].* = @as(Vec32, p1[off..][0..32].*) ^ shuffle(lt1, v_lo) ^ shuffle(ht1, v_hi);
                        p2[off..][0..32].* = @as(Vec32, p2[off..][0..32].*) ^ shuffle(lt2, v_lo) ^ shuffle(ht2, v_hi);
                        p3[off..][0..32].* = @as(Vec32, p3[off..][0..32].*) ^ shuffle(lt3, v_lo) ^ shuffle(ht3, v_hi);
                    }
                    if (off + 16 <= shard_len) {
                        const v: V16 = ds[off..][0..16].*;
                        const v_lo: V16 = v & mask16;
                        const w: @Vector(8, u16) = @bitCast(v);
                        const v_hi: V16 = @as(V16, @bitCast(w >> @splat(4))) & mask16;
                        p0[off..][0..16].* = @as(V16, p0[off..][0..16].*) ^ shuffle(@as(V16, lo0), v_lo) ^ shuffle(@as(V16, hi0), v_hi);
                        p1[off..][0..16].* = @as(V16, p1[off..][0..16].*) ^ shuffle(@as(V16, lo1), v_lo) ^ shuffle(@as(V16, hi1), v_hi);
                        p2[off..][0..16].* = @as(V16, p2[off..][0..16].*) ^ shuffle(@as(V16, lo2), v_lo) ^ shuffle(@as(V16, hi2), v_hi);
                        p3[off..][0..16].* = @as(V16, p3[off..][0..16].*) ^ shuffle(@as(V16, lo3), v_lo) ^ shuffle(@as(V16, hi3), v_hi);
                        off += 16;
                    }
                    while (off < shard_len) : (off += 1) {
                        const b = ds[off];
                        const bl = b & 15;
                        const bh = b >> 4;
                        p0[off] ^= lo0[bl] ^ hi0[bh];
                        p1[off] ^= lo1[bl] ^ hi1[bh];
                        p2[off] ^= lo2[bl] ^ hi2[bh];
                        p3[off] ^= lo3[bl] ^ hi3[bh];
                    }
                }
            }
        }
        while (shard_len >= 32 and first + 2 <= p) : (first += 2) {
            const p0 = parity_shards[first + 0];
            const p1 = parity_shards[first + 1];
            for (data_shards, 0..) |ds, di| {
                const c0 = cauchyEntry(first + 0, di);
                const c1 = cauchyEntry(first + 1, di);
                const lo0 = gf_tables.mul_lo[c0];
                const hi0 = gf_tables.mul_hi[c0];
                const lo1 = gf_tables.mul_lo[c1];
                const hi1 = gf_tables.mul_hi[c1];
                const lt0: Vec32 = lo0 ++ lo0;
                const ht0: Vec32 = hi0 ++ hi0;
                const lt1: Vec32 = lo1 ++ lo1;
                const ht1: Vec32 = hi1 ++ hi1;

                var off: usize = 0;
                if (di == 0) {
                    while (off + 32 <= shard_len) : (off += 32) {
                        const v: Vec32 = ds[off..][0..32].*;
                        const v_lo: Vec32 = v & mask;
                        const words: @Vector(16, u16) = @bitCast(v);
                        const v_hi: Vec32 = @as(Vec32, @bitCast(words >> @splat(4))) & mask;
                        p0[off..][0..32].* = shuffle(lt0, v_lo) ^ shuffle(ht0, v_hi);
                        p1[off..][0..32].* = shuffle(lt1, v_lo) ^ shuffle(ht1, v_hi);
                    }
                    if (off + 16 <= shard_len) {
                        const v: V16 = ds[off..][0..16].*;
                        const v_lo: V16 = v & mask16;
                        const w: @Vector(8, u16) = @bitCast(v);
                        const v_hi: V16 = @as(V16, @bitCast(w >> @splat(4))) & mask16;
                        p0[off..][0..16].* = shuffle(@as(V16, lo0), v_lo) ^ shuffle(@as(V16, hi0), v_hi);
                        p1[off..][0..16].* = shuffle(@as(V16, lo1), v_lo) ^ shuffle(@as(V16, hi1), v_hi);
                        off += 16;
                    }
                    while (off < shard_len) : (off += 1) {
                        const b = ds[off];
                        const bl = b & 15;
                        const bh = b >> 4;
                        p0[off] = lo0[bl] ^ hi0[bh];
                        p1[off] = lo1[bl] ^ hi1[bh];
                    }
                } else {
                    while (off + 32 <= shard_len) : (off += 32) {
                        const v: Vec32 = ds[off..][0..32].*;
                        const v_lo: Vec32 = v & mask;
                        const words: @Vector(16, u16) = @bitCast(v);
                        const v_hi: Vec32 = @as(Vec32, @bitCast(words >> @splat(4))) & mask;
                        p0[off..][0..32].* = @as(Vec32, p0[off..][0..32].*) ^ shuffle(lt0, v_lo) ^ shuffle(ht0, v_hi);
                        p1[off..][0..32].* = @as(Vec32, p1[off..][0..32].*) ^ shuffle(lt1, v_lo) ^ shuffle(ht1, v_hi);
                    }
                    if (off + 16 <= shard_len) {
                        const v: V16 = ds[off..][0..16].*;
                        const v_lo: V16 = v & mask16;
                        const w: @Vector(8, u16) = @bitCast(v);
                        const v_hi: V16 = @as(V16, @bitCast(w >> @splat(4))) & mask16;
                        p0[off..][0..16].* = @as(V16, p0[off..][0..16].*) ^ shuffle(@as(V16, lo0), v_lo) ^ shuffle(@as(V16, hi0), v_hi);
                        p1[off..][0..16].* = @as(V16, p1[off..][0..16].*) ^ shuffle(@as(V16, lo1), v_lo) ^ shuffle(@as(V16, hi1), v_hi);
                        off += 16;
                    }
                    while (off < shard_len) : (off += 1) {
                        const b = ds[off];
                        const bl = b & 15;
                        const bh = b >> 4;
                        p0[off] ^= lo0[bl] ^ hi0[bh];
                        p1[off] ^= lo1[bl] ^ hi1[bh];
                    }
                }
            }
        }
    }
    for (first..p) |pi| {
        @memset(parity_shards[pi], 0);
        for (0..k) |di| {
            const coeff = cauchyEntry(pi, di);
            mulAddSlice(parity_shards[pi], data_shards[di], coeff);
        }
    }
}

/// Reconstructs missing data shards in-place using any `k` available shards
/// out of `k + p` total shards (data[0..k], parity[0..p]).
/// Zero heap allocations. At most 16 parity equations of 96 coefficients.
pub fn decodeMissing(
    k: usize,
    p: usize,
    shards: []const []u8,
    present: []const bool,
) error{ InvalidDimensions, NotEnoughShards, SingularMatrix }!void {
    if (k == 0 or k > MAX_DATA_SHARDS or p == 0 or p > MAX_PARITY_SHARDS or shards.len != k + p or present.len != k + p) {
        return error.InvalidDimensions;
    }

    // Solve just the erased columns. Initially each row expresses a
    // received parity shard as a linear combination of all data shards.
    // At each pivot exchange one unknown data column with that parity
    // shard. In characteristic two, subtraction and addition are both XOR.
    var missing: [MAX_PARITY_SHARDS]u8 = undefined;
    var m: usize = 0;
    for (0..k) |di| {
        if (present[di]) continue;
        if (m == p) return error.NotEnoughShards;
        missing[m] = @intCast(di);
        m += 1;
    }
    if (m == 0) return;
    if (p == 1) {
        if (!present[k]) return error.NotEnoughShards;
        const dst = shards[missing[0]];
        @memcpy(dst, shards[k]);
        for (0..k) |di| if (di != missing[0]) {
            xorSlice(dst, shards[di]);
        };
        return;
    }

    var sources: [MAX_DATA_SHARDS][]const u8 = undefined;
    for (0..k) |di| sources[di] = shards[di];
    var rows: [MAX_PARITY_SHARDS][MAX_DATA_SHARDS]u8 = undefined;
    var used: usize = 0;
    for (0..p) |pi| {
        if (!present[k + pi]) continue;
        sources[missing[used]] = shards[k + pi];
        for (0..k) |di| rows[used][di] = cauchyEntry(pi, di);
        used += 1;
        if (used == m) break;
    }
    if (used < m) return error.NotEnoughShards;

    // Every square minor of the Cauchy matrix is nonsingular, including
    // each leading minor of the selected rows and missing columns.
    for (missing[0..m], 0..) |col, pivot| {
        const row = rows[pivot][0..k];
        if (row[col] == 0) return error.SingularMatrix;
        const scale = gfInv(row[col]);
        row[col] = 1;
        for (row) |*coeff| coeff.* = gfMul(coeff.*, scale);
        for (0..m) |r| {
            if (r == pivot) continue;
            const factor = rows[r][col];
            rows[r][col] = 0;
            mulAddSlice(rows[r][0..k], row, factor);
        }
    }
    // All sources now refer to received shards, never a recovery destination.
    for (missing[0..m], 0..) |di, r| {
        @memset(shards[di], 0);
        for (0..k) |j| mulAddSlice(shards[di], sources[j], rows[r][j]);
    }
}

test "GF(2^8) GFNI hardware instruction matches scalar over all 256x256 pairs" {
    var src: [256]u8 = undefined;
    for (0..256) |i| src[i] = @intCast(i);

    for (0..256) |c_usize| {
        const c: u8 = @intCast(c_usize);
        var dst: [256]u8 = @splat(0);
        mulAddSlice(&dst, &src, c);
        for (0..256) |i| {
            const expected = gfMul(@intCast(i), c);
            try std.testing.expectEqual(expected, dst[i]);
        }
    }
}

test "Systematic Cauchy RS-FEC encodes and recovers multi-shard burst losses" {
    const k = 16;
    const p = 4;
    const shard_len = 1168;

    var orig_storage: [k][shard_len]u8 = undefined;
    var work_storage: [k + p][shard_len]u8 = undefined;

    // Deterministic pseudo-random frame payload
    var state: u64 = 0x1234_5678_9ABC_DEF0;
    for (0..k) |di| {
        for (0..shard_len) |j| {
            state = state *% 6364136223846793005 +% 1;
            const b: u8 = @truncate(state >> 56);
            orig_storage[di][j] = b;
            work_storage[di][j] = b;
        }
    }

    var data_slices: [k][]const u8 = undefined;
    var parity_slices: [p][]u8 = undefined;
    var all_slices: [k + p][]u8 = undefined;
    for (0..k) |di| {
        data_slices[di] = &work_storage[di];
        all_slices[di] = &work_storage[di];
    }
    for (0..p) |pi| {
        parity_slices[pi] = &work_storage[k + pi];
        all_slices[k + pi] = &work_storage[k + pi];
    }

    try encodeParity(&data_slices, &parity_slices);

    // Simulate a 4-packet burst loss (worst-case recoverable loss)
    var present: [k + p]bool = @splat(true);
    const lost = [_]usize{ 2, 3, 4, 15 };
    for (lost) |idx| {
        present[idx] = false;
        @memset(&work_storage[idx], 0xAA); // corrupt
    }

    try decodeMissing(k, p, &all_slices, &present);

    for (0..k) |di| {
        try std.testing.expectEqualSlices(u8, &orig_storage[di], &work_storage[di]);
    }
}

test "unaligned nibble and native kernels match polynomial multiplication" {
    var src: [258]u8 = undefined;
    for (&src, 0..) |*v, i| v.* = @truncate(i);
    for (0..256) |i| {
        const c: u8 = @intCast(i);
        var a: [258]u8 = @splat(91);
        var b = a;
        nibbleAdd(a[1..], src[1..], c);
        mulAddSlice(b[1..], src[1..], c);
        for (src[1..], 1..) |v, j| try std.testing.expectEqual(91 ^ gfMulScalarComptime(v, c), a[j]);
        try std.testing.expectEqualSlices(u8, &a, &b);
    }
}

test "four-row groups and remainder match scalar parity" {
    var src: [5][131]u8 = undefined;
    var dst: [9][131]u8 = undefined;
    var data: [5][]const u8 = undefined;
    var parity: [9][]u8 = undefined;
    for (&src, 0..) |*row, d| {
        for (row, 0..) |*b, j| b.* = @truncate(j * 7 + d);
        data[d] = row;
    }
    for (&dst, 0..) |*row, r| parity[r] = row;
    try encodeParity(&data, &parity);
    for (dst, 0..) |row, r| for (row, 0..) |b, j| {
        var check: u8 = 0;
        for (src, 0..) |ds, d| check ^= gfMulScalarComptime(ds[j], cauchyEntry(r, d));
        try std.testing.expectEqual(check, b);
    };
}

test "recover arbitrary data and parity erasures through the full 96+16 limit" {
    const n = 137; // exercise vector and scalar tails
    var original: [MAX_DATA_SHARDS][n]u8 = undefined;
    var work: [MAX_TOTAL_SHARDS][n]u8 = undefined;
    var src: [MAX_DATA_SHARDS][]const u8 = undefined;
    var shards: [MAX_TOTAL_SHARDS][]u8 = undefined;
    var rng = std.Random.DefaultPrng.init(7281);
    const random = rng.random();
    for (&work, 0..) |*s, i| shards[i] = s;
    for (&original, 0..) |*s, i| {
        random.bytes(s);
        src[i] = s;
    }
    for ([_]usize{ 1, 7, 16, 36, 63, 96 }) |k| {
        for (1..MAX_PARITY_SHARDS + 1) |p| {
            try encodeParity(src[0..k], shards[k..][0..p]);
            for (1..@min(k, p) + 1) |lost| {
                @memcpy(work[0..k], original[0..k]);
                var present: [MAX_TOTAL_SHARDS]bool = @splat(true);
                var order: [MAX_TOTAL_SHARDS]u8 = undefined;
                for (0..k + p) |i| order[i] = @intCast(i);
                random.shuffle(u8, order[0..k]);
                random.shuffle(u8, order[k..][0..p]);
                for (order[0..lost]) |idx| {
                    present[idx] = false;
                    @memset(shards[idx], 0xAA);
                }
                for (order[k..][0 .. p - lost]) |idx| present[idx] = false;
                const extra = order[k + p - 1];
                present[extra] = false;
                try std.testing.expectError(error.NotEnoughShards, decodeMissing(k, p, shards[0 .. k + p], present[0 .. k + p]));
                present[extra] = true;
                try decodeMissing(k, p, shards[0 .. k + p], present[0 .. k + p]);
                for (order[0..lost]) |idx| try std.testing.expectEqualSlices(u8, &original[idx], shards[idx]);
            }
        }
    }
}
