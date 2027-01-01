const std = @import("std");

/// Zero-Queueing Sliding-Window Min-OWD congestion controller (client-side true
/// queuing delay estimator + server-side ceiling-aware NVENC bitrate & FEC controller).
/// Zero heap allocations.
pub const OwdEstimator = struct {
    has_prev: bool = false,
    prev_send_ts_us: u32 = 0,
    prev_recv_ts_us: u32 = 0,
    /// Anchor (recv_ts_us -% send_ts_us) so relative OWD stays near 0 despite unsynced clocks
    anchor_offset: u32 = 0,
    /// 2-bucket 10-second sliding minimum of relative OWD (tracks true 0-queue propagation floor
    /// without decaying standing bufferbloat to 0, while tolerating crystal clock drift)
    window_start_us: u32 = 0,
    min_curr: i32 = 0,
    min_prev: i32 = std.math.maxInt(i32),
    /// Smoothed queuing delay above sliding baseline (microseconds)
    queuing_delay_us: f64 = 0.0,

    jitter_us: u32 = 0,
    trend_us: i32 = 0,
    rising: u8 = 0,
    recent_start: u32 = 0,
    low: i32 = 0,
    high: i32 = 0,
    prior_low: i32 = 0,
    prior_high: i32 = 0,
    recent_floor: i32 = 0,

    // Filter only the controller signal. Keep raw EWMA for diagnostics and input.
    pub fn feedbackDelay(self: *const OwdEstimator) i32 {
        const q: i32 = @intFromFloat(self.queuing_delay_us);
        if (self.jitter_us < 12_000 or (self.rising >= 4 and self.trend_us > 1000)) return q;
        // Allow part of the measured spread above an unusually low sample.
        // A stable raised floor still becomes fully visible as spread falls.
        const allowance: i32 = @intCast(@min(40_000, self.jitter_us / 4));
        return @min(q, @max(0, self.recent_floor - allowance));
    }

    pub fn stallLimit(self: *const OwdEstimator, successor: bool) u64 {
        const base: u64 = if (successor) 85_000 else 180_000;
        return @min(320_000, @max(base, @as(u64, self.jitter_us) + 35_000));
    }

    const WINDOW_US: u32 = 10_000_000; // 10 s per drift update

    pub fn onPacket(self: *OwdEstimator, send_ts_us: u32, recv_ts_us: u32) i32 {
        const raw_offset = recv_ts_us -% send_ts_us;
        if (!self.has_prev) {
            self.has_prev = true;
            self.recent_start = send_ts_us;
            self.prev_send_ts_us = send_ts_us;
            self.prev_recv_ts_us = recv_ts_us;
            self.anchor_offset = raw_offset;
            self.window_start_us = recv_ts_us;
            self.min_curr = 0;
            self.min_prev = std.math.maxInt(i32);
            self.queuing_delay_us = 0.0;
            return 0;
        }

        const ds: i32 = @bitCast(send_ts_us -% self.prev_send_ts_us);
        const dr: i32 = @bitCast(recv_ts_us -% self.prev_recv_ts_us);
        // Ignore reordered/delayed packets so they cannot drag the baseline backwards.
        if (dr >= 0 and dr <= 500_000 and ds < 0) {
            return @intFromFloat(self.queuing_delay_us);
        }
        self.prev_send_ts_us = send_ts_us;
        self.prev_recv_ts_us = recv_ts_us;

        const rel: i32 = @bitCast(raw_offset -% self.anchor_offset);
        // Rebase only on extreme clock wrap / multi-second suspend (> 10s jump).
        if (rel < -10_000_000 or rel > 10_000_000 or ds < 0 or dr < 0) {
            self.reset();
            return self.onPacket(send_ts_us, recv_ts_us);
        }

        // Rotate sliding minimum bucket every 10 seconds to track clock drift cleanly.
        if (recv_ts_us -% self.window_start_us >= WINDOW_US) {
            // Permit upward drift of 100 ppm, without forgetting an entire
            // standing queue when the last quiet bucket expires.
            const drift: i32 = @intCast((recv_ts_us -% self.window_start_us) / 10_000);
            self.min_prev = @min(self.min_curr, self.min_prev +| drift);
            self.min_curr = rel;
            self.window_start_us = recv_ts_us;
        } else if (rel < self.min_curr) {
            self.min_curr = rel;
        }

        const baseline = @min(self.min_prev, self.min_curr);
        const inst_q: f64 = @floatFromInt(@min(@as(i32, 1_000_000), @max(@as(i32, 0), rel - baseline)));

        // Two short buckets capture a queue draining between feedback ticks.
        // Use send time so a single delayed arrival cannot age out its own floor.
        const elapsed = send_ts_us -% self.recent_start;
        if (elapsed >= 300_000) {
            self.prior_low = if (elapsed >= 600_000) rel else self.low;
            self.prior_high = if (elapsed >= 600_000) rel else self.high;
            self.low = rel;
            self.high = rel;
            self.recent_start = send_ts_us;
        }
        self.low = @min(self.low, rel);
        self.high = @max(self.high, rel);
        const bottom = @min(self.low, self.prior_low);
        self.jitter_us = @intCast(@max(self.high, self.prior_high) - bottom);
        self.recent_floor = @max(0, bottom - baseline);
        const delta = dr - ds;
        self.trend_us = @divTrunc(3 * self.trend_us + delta, 4);
        self.rising = if (delta > 500) self.rising +| 1 else 0;

        // Fast rise / responsive drain EWMA (alpha = 0.5) so single-frame Wi-Fi jitter
        // is damped while standing bufferbloat NEVER decays away!
        if (ds > 500_000 or dr > 1_000_000) {
            // After an idle pause, snap directly to current instant queue depth.
            self.queuing_delay_us = inst_q;
        } else {
            self.queuing_delay_us = self.queuing_delay_us * 0.5 + inst_q * 0.5;
        }
        return @intFromFloat(self.queuing_delay_us);
    }

    pub fn reset(self: *OwdEstimator) void {
        self.* = .{};
    }
};

pub const BitrateController = struct {
    min_bitrate_bps: u32 = 2_000_000, // 2 Mbps floor
    max_bitrate_bps: u32 = 80_000_000, // 80 Mbps ceiling (LAN 4:4:4)
    target_bitrate_bps: u32 = 20_000_000,
    fec_permille: u16 = 50, // 5% default

    /// Learned safe operating ceiling from the most recent congestion/loss event
    /// so we hold steady instead of oscillating in a bufferbloat sawtooth.
    ceiling_bps: u32 = 80_000_000,
    has_ceiling: bool = false,
    /// Ultra-Low-Latency mode: tighter queue thresholds (10ms/35ms) + 25% FEC floor
    /// to eliminate Wi-Fi bufferbloat and frame-drop stutters at the cost of bitrate.
    low_latency: bool = false,
    /// Holdoff ticks (50 ms each) before ramping bitrate back up after backoff
    hold_samples: u8 = 0,
    /// Cooldown ticks (50 ms each) between consecutive queue-delay cuts so one
    /// transient Wi-Fi radio sleep (~180 ms) cannot compound 4 cuts down to 3 Mbps!
    backoff_cooldown: u8 = 0,
    high_samples: u8 = 0,
    severe_samples: u8 = 0,
    clean_samples: u8 = 0,

    pub const Action = struct {
        new_bitrate_bps: u32,
        bitrate_changed: bool,
        fec_permille: u16,
    };

    /// Called on every client `FeedbackPayload` (~50 ms). Reacts to standing queue
    /// buildup BEFORE router/AP buffer overflow causes packet loss and freezes.
    pub fn onFeedback(
        self: *BitrateController,
        queuing_delay_us: i32,
        loss_permille: u16,
        max_burst_loss: u8,
        has_nack: bool,
    ) Action {
        const old_br = self.target_bitrate_bps;
        const severe_thresh: i32 = if (self.low_latency) 35_000 else 50_000;
        const high_thresh: i32 = if (self.low_latency) 10_000 else 14_000;
        const clean_thresh: i32 = if (self.low_latency) 5_000 else 7_000;

        if (self.backoff_cooldown > 0) self.backoff_cooldown -= 1;
        self.severe_samples = if (queuing_delay_us > severe_thresh) self.severe_samples +| 1 else 0;
        self.high_samples = if (queuing_delay_us > high_thresh) self.high_samples +| 1 else 0;

        if (has_nack or loss_permille >= 20) {
            if (self.backoff_cooldown == 0) {
                self.target_bitrate_bps = @max(self.min_bitrate_bps, old_br - old_br / 4);
                self.ceiling_bps = @max(self.min_bitrate_bps, @as(u32, @intCast((@as(u64, old_br) * 86) / 100)));
                self.has_ceiling = true;
                self.hold_samples = 40; // hold ~2.0 s before probing again
                self.backoff_cooldown = 8; // wait 400 ms so duplicate NACKs in one recovery never compound cuts!
            }
            self.high_samples = 0;
            self.severe_samples = 0;
            self.clean_samples = 0;
        } else if (self.severe_samples >= 3 and self.backoff_cooldown == 0) {
            // Heavy standing bufferbloat: cut deeper (-30%) if OWD > 80ms so 200-300ms queues drain fast!
            const cut_pct: u64 = if (queuing_delay_us >= 80_000) 70 else 80;
            self.target_bitrate_bps = @max(self.min_bitrate_bps, @as(u32, @intCast((@as(u64, old_br) * cut_pct) / 100)));
            self.ceiling_bps = @max(self.min_bitrate_bps, @as(u32, @intCast((@as(u64, old_br) * 85) / 100)));
            self.has_ceiling = true;
            self.hold_samples = 40;
            self.backoff_cooldown = 6;
            self.high_samples = 0;
            self.severe_samples = 0;
            self.clean_samples = 0;
        } else if (self.high_samples >= 4 and self.backoff_cooldown == 0) {
            // Early persistent queuing: gentle backoff BEFORE any packet loss occurs!
            self.target_bitrate_bps = @max(self.min_bitrate_bps, old_br - old_br / 10);
            self.ceiling_bps = @max(self.min_bitrate_bps, @as(u32, @intCast((@as(u64, old_br) * 93) / 100)));
            self.has_ceiling = true;
            self.hold_samples = 24; // hold ~1.2 s
            self.backoff_cooldown = 8;
            self.high_samples = 0;
            self.clean_samples = 0;
        } else if (queuing_delay_us < clean_thresh and loss_permille == 0 and !has_nack) {
            if (self.hold_samples > 0) {
                self.hold_samples -= 1;
            } else {
                self.clean_samples = self.clean_samples +| 1;
                const probing_above_ceiling = self.has_ceiling and (old_br >= self.ceiling_bps);
                // Fast initial discovery (0.3s), rock-steady cautious probe above learned ceiling (3.0s)
                // so we never periodically slam into the link limit and cause micro-freezes!
                const needed_clean: u8 = if (probing_above_ceiling) 60 else 6;
                if (self.clean_samples >= needed_clean) {
                    const step = if (probing_above_ceiling)
                        old_br / 50 + 100_000 // +2% cautious probe every 3.0s
                    else
                        old_br / 25 + 150_000; // +4% recovery below ceiling
                    self.target_bitrate_bps = @min(self.max_bitrate_bps, old_br +| step);
                    if (self.target_bitrate_bps > self.ceiling_bps) {
                        self.ceiling_bps = self.target_bitrate_bps;
                    }
                    self.clean_samples = 0;
                }
            }
        } else {
            self.clean_samples = 0;
        }

        // Adaptive FEC parity target: cover observed loss + headroom, capped at 30%
        const fec_floor: u16 = if (self.low_latency) 250 else if (loss_permille == 0) @as(u16, 0) else @as(u16, 50);
        const desired_fec: u16 = @min(
            300,
            @max(
                fec_floor,
                @as(u16, @min(loss_permille, 1000)) * 2 + @as(u16, max_burst_loss) * 25,
            ),
        );
        // Smooth down slowly, ramp up immediately
        if (desired_fec > self.fec_permille) {
            self.fec_permille = desired_fec;
        } else {
            self.fec_permille = (self.fec_permille * 3 + desired_fec) / 4;
        }

        return .{
            .new_bitrate_bps = self.target_bitrate_bps,
            .bitrate_changed = (self.target_bitrate_bps != old_br),
            .fec_permille = self.fec_permille,
        };
    }

    pub fn parityCountFor(self: *const BitrateController, data_pkts: usize) usize {
        if (self.fec_permille == 0 or data_pkts == 0) return 0;
        const p = (data_pkts * @as(usize, self.fec_permille) + 999) / 1000;
        return @min(16, @max(1, p));
    }
};

/// Micro-burst packet count for Windows USO / Wi-Fi AP friendliness.
/// Uses 6-8 pkt bursts on P-frames (keeping total pacing ~2.2 ms for low input lag
/// while cutting peak burst >2x vs 16-pkt floods) and 4-pkt bursts on recovery IDRs.
pub fn burstSizeForMode(packets: usize, bitrate_bps: u32, is_idr: bool, low_latency: bool) usize {
    if (is_idr) return 4;
    if (low_latency) return std.math.clamp((packets + 1) / 2, 6, 10);
    if (bitrate_bps >= 35_000_000) {
        return std.math.clamp((packets + 3) / 4, 8, 12);
    }
    return std.math.clamp((packets + 4) / 5, 6, 8);
}

pub fn burstSizeForRate(packets: usize, bitrate_bps: u32, is_idr: bool) usize {
    return burstSizeForMode(packets, bitrate_bps, is_idr, false);
}

/// Legacy single-arg burstSize kept for compatibility
pub fn burstSize(packets: usize) usize {
    return std.math.clamp((packets + 4) / 5, 6, 8);
}

/// Adaptive inter-burst pacing gap (us) tuned for minimal glass-to-glass input lag:
/// Standard: <= 2.2 ms P-frame / <= 6.0 ms IDR.
/// Ultra-Low-Latency (--ull): <= 0.8 ms P-frame / <= 3.5 ms IDR (tiny ~14KB frames!).
pub fn pacingGapUsForMode(bitrate_bps: u32, burst_bytes: usize, num_gaps: usize, is_idr: bool, low_latency: bool) u32 {
    if (num_gaps == 0) return 0;
    const pacing_bps: u64 = std.math.clamp(@as(u64, bitrate_bps) * 2, 20_000_000, 200_000_000);
    const ideal_us: u64 = (@as(u64, burst_bytes) * 8 * 1_000_000) / pacing_bps;
    const max_span_us: u64 = if (is_idr)
        (if (low_latency) @as(u64, 3_500) else @as(u64, 6_000))
    else
        (if (low_latency) @as(u64, 800) else @as(u64, 2_200));
    const max_gap_us: u64 = if (is_idr)
        (if (low_latency) @as(u64, 600) else @as(u64, 1_000))
    else
        (if (low_latency) @as(u64, 300) else @as(u64, 550));
    const min_gap_us: u64 = if (low_latency) 200 else 250;
    const cap_us: u64 = @max(min_gap_us, max_span_us / @as(u64, num_gaps));
    return @intCast(std.math.clamp(ideal_us, min_gap_us, @min(max_gap_us, cap_us)));
}

pub fn pacingGapUs(bitrate_bps: u32, burst_bytes: usize, num_gaps: usize, is_idr: bool) u32 {
    return pacingGapUsForMode(bitrate_bps, burst_bytes, num_gaps, is_idr, false);
}

test "OwdEstimator detects standing bufferbloat without decaying to zero" {
    var owd: OwdEstimator = .{};
    // Steady state: 0 queuing delay (16.6ms frame cadence)
    _ = owd.onPacket(10_000, 50_000);
    try std.testing.expectEqual(@as(i32, 0), owd.onPacket(26_600, 66_600));
    try std.testing.expectEqual(@as(i32, 0), owd.onPacket(43_200, 83_200));

    // Standing +60ms router bufferbloat for 3 seconds (180 frames)
    var last_qd: i32 = 0;
    var s: u32 = 60_000;
    for (0..180) |_| {
        last_qd = owd.onPacket(s, s + 40_000 + 60_000);
        s +%= 16_666;
    }
    // MUST remain near 60 ms — NEVER decay to 0!
    try std.testing.expect(last_qd >= 55_000);

    var bc: BitrateController = .{ .target_bitrate_bps = 20_000_000 };
    _ = bc.onFeedback(last_qd, 0, 0, false);
    _ = bc.onFeedback(last_qd, 0, 0, false);
    const act = bc.onFeedback(last_qd, 0, 0, false);
    try std.testing.expect(act.bitrate_changed);
    try std.testing.expectEqual(@as(u32, 16_000_000), act.new_bitrate_bps);
    // Learned ceiling prevents immediate sawtooth overshoot
    try std.testing.expect(bc.ceiling_bps < 20_000_000);
    // Cooldown prevents one 200ms Wi-Fi sleep from compounding cuts down to 3M
    for (0..4) |_| {
        const extra = bc.onFeedback(last_qd, 0, 0, false);
        try std.testing.expect(!extra.bitrate_changed);
    }
    // Extreme >80ms bufferbloat triggers deeper -30% fast drain
    var bc_hi: BitrateController = .{ .target_bitrate_bps = 10_000_000 };
    _ = bc_hi.onFeedback(150_000, 0, 0, false);
    _ = bc_hi.onFeedback(150_000, 0, 0, false);
    const act_hi = bc_hi.onFeedback(150_000, 0, 0, false);
    try std.testing.expectEqual(@as(u32, 7_000_000), act_hi.new_bitrate_bps);
}

test "WAN jitter, reordering and idle do not ratchet bitrate down" {
    var bc: BitrateController = .{ .target_bitrate_bps = 10_000_000 };
    for (0..100) |i| {
        _ = bc.onFeedback(if (i % 3 == 0) 22_000 else 10_000, 0, 0, false);
    }
    try std.testing.expectEqual(@as(u32, 10_000_000), bc.target_bitrate_bps);
    try std.testing.expectEqual(@as(u32, 7_500_000), bc.onFeedback(0, 50, 2, true).new_bitrate_bps);

    var owd: OwdEstimator = .{};
    _ = owd.onPacket(1000, 1000);
    _ = owd.onPacket(2000, 9000);
    // Reordered packet ignored
    const q_before = owd.onPacket(1500, 9100);
    try std.testing.expectEqual(@as(u32, 2000), owd.prev_send_ts_us);
    try std.testing.expect(q_before > 0);
    // After idle gap, snaps back to actual instant queue (0)
    try std.testing.expectEqual(@as(i32, 0), owd.onPacket(600_000, 600_000));
}

test "Wi-Fi burst bounds and bitrate-aware pacing" {
    for (1..65) |n| {
        const size = burstSize(n);
        try std.testing.expect(size >= 4 and size <= 8);
    }
    try std.testing.expectEqual(@as(usize, 4), burstSizeForRate(80, 20_000_000, true));
    const gap = pacingGapUs(16_000_000, 6 * 1200, 5, false);
    try std.testing.expect(gap >= 250 and gap <= 1_000);
    const ull_gap = pacingGapUsForMode(8_000_000, 8 * 1200, 1, false, true);
    try std.testing.expect(ull_gap >= 200 and ull_gap <= 300);
}

test "rapid duplicate ULL NACKs respect backoff cooldown instead of collapsing bitrate" {
    var bc: BitrateController = .{
        .min_bitrate_bps = 2_000_000,
        .max_bitrate_bps = 9_000_000,
        .target_bitrate_bps = 9_000_000,
        .ceiling_bps = 9_000_000,
        .low_latency = true,
    };
    const first = bc.onFeedback(0, 50, 2, true);
    try std.testing.expect(first.bitrate_changed);
    try std.testing.expectEqual(@as(u32, 6_750_000), first.new_bitrate_bps);
    // 4 rapid duplicate NACKs within cooldown must NOT compound cuts down to ~2 Mbps
    for (0..4) |_| {
        const dup = bc.onFeedback(0, 50, 2, true);
        try std.testing.expect(!dup.bitrate_changed);
        try std.testing.expectEqual(@as(u32, 6_750_000), dup.new_bitrate_bps);
    }
}

test "continuous 10-250 ms swings, growing and standing queues" {
    var o: OwdEstimator = .{};
    var bc: BitrateController = .{ .max_bitrate_bps = 20_000_000 };
    try std.testing.expectEqual(85_000, o.stallLimit(true));
    try std.testing.expectEqual(180_000, o.stallLimit(false));
    var t: u32 = 0;
    for (0..600) |i| {
        // One stall followed by a FIFO burst. Arrival times never reverse.
        const delay: u32 = @intCast(10_000 + (if (i % 6 == 0) 0 else (6 - i % 6) * 48_000));
        _ = o.onPacket(t, t + delay);
        _ = bc.onFeedback(o.feedbackDelay(), 0, 0, false);
        t += 50_000;
    }
    try std.testing.expectEqual(20_000_000, bc.target_bitrate_bps);
    try std.testing.expectEqual(275_000, o.stallLimit(true));
    for (0..10) |i| {
        _ = o.onPacket(t, t + 10_000 + @as(u32, @intCast(i)) * 10_000);
        _ = bc.onFeedback(o.feedbackDelay(), 0, 0, false);
        t += 50_000;
    }
    try std.testing.expect(bc.target_bitrate_bps < 20_000_000);
    for (0..600) |_| {
        _ = o.onPacket(t, t + 100_000);
        t += 50_000;
    }
    try std.testing.expect(o.feedbackDelay() > 80_000);
    try std.testing.expectEqual(85_000, o.stallLimit(true));
}
