const std = @import("std");

/// Retain six deduplicated deltas across brief aiming pauses without adding packets.
pub fn expiredRelative(times: []const u64, now: u64) usize {
    // Leave one slot for the new delta. Age each event independently so
    // repeated short pauses cannot resurrect a much older movement.
    var skip: usize = @intFromBool(times.len == 6);
    while (skip < times.len and now -| times[skip] > 250_000) skip += 1;
    return skip;
}

test "relative history spans pauses but bounds each delta" {
    const times = [_]u64{ 0, 100_000, 200_000, 300_000, 301_000, 302_000 };
    try std.testing.expectEqual(0, expiredRelative(times[0..1], 100_000));
    try std.testing.expectEqual(1, expiredRelative(times[0..3], 300_000));
    try std.testing.expectEqual(1, expiredRelative(&times, 303_000));
    try std.testing.expectEqual(6, expiredRelative(&times, 553_000));
}
/// Relative deltas are additive. Accept reordered packets once within the
/// window, but never replay a motion from before the latest mode transition.
pub const MotionWindow = struct {
    high: u32 = 0,
    seen: u64 = 0,
    last_abs_packet: ?u32 = null,
    last_rel_packet: ?u32 = null,

    fn newer(a: u32, b: u32) bool {
        return @as(i32, @bitCast(a -% b)) > 0;
    }

    pub fn absolute(self: *MotionWindow, packet: u32) bool {
        if (self.last_rel_packet) |r| if (!newer(packet, r)) return false;
        if (self.last_abs_packet) |a| if (!newer(packet, a)) return false;
        self.last_abs_packet = packet;
        return true;
    }

    pub fn relative(self: *MotionWindow, packet: u32, seq: u32) bool {
        if (self.last_abs_packet) |a| if (!newer(packet, a)) return false;
        const diff = seq -% self.high;
        if (self.seen == 0 or newer(seq, self.high)) {
            self.seen = if (self.seen == 0 or diff >= 64) 1 else (self.seen << @intCast(diff)) | 1;
            self.high = seq;
        } else {
            const age = self.high -% seq;
            if (age >= 64) return false;
            const bit = @as(u64, 1) << @intCast(age);
            if (self.seen & bit != 0) return false;
            self.seen |= bit;
        }
        if (self.last_rel_packet == null or newer(packet, self.last_rel_packet.?))
            self.last_rel_packet = packet;
        return true;
    }
};

/// RX is the only writer. Ignore brief visibility changes during game
/// transitions. A longer unlock delay avoids destroying a persistent lock.
pub const CursorLock = struct {
    active: bool = false,
    since: ?u64 = null,

    pub fn observe(self: *CursorLock, requested: bool, now: u64) bool {
        if (self.active == requested) {
            self.since = null;
        } else if (self.since) |start| {
            const threshold: u64 = if (requested) 12_000 else 80_000;
            if (now -| start >= threshold) {
                self.active = requested;
                self.since = null;
            }
        } else self.since = now;
        return self.active;
    }
};

test "relative reordering, wrap and stale opposite-mode packets" {
    var w: MotionWindow = .{};
    try std.testing.expect(w.relative(1, 0xffffffff));
    try std.testing.expect(w.relative(3, 1));
    try std.testing.expect(w.relative(2, 0));
    try std.testing.expect(!w.relative(2, 0));
    try std.testing.expect(!w.relative(4, 0x80000001));
    try std.testing.expect(!w.absolute(2));
    try std.testing.expect(w.absolute(5));
    try std.testing.expect(!w.relative(4, 2));
    try std.testing.expect(w.relative(6, 3));
    try std.testing.expect(!w.absolute(5));
}

test "cursor visibility flicker does not oscillate game lock" {
    var lock: CursorLock = .{};
    try std.testing.expect(!lock.observe(true, 0));
    try std.testing.expect(lock.observe(true, 12_000));
    try std.testing.expect(lock.observe(false, 20_000));
    try std.testing.expect(lock.observe(true, 70_000));
    try std.testing.expect(lock.observe(false, 80_000));
    try std.testing.expect(!lock.observe(false, 160_000));
}

test "one redundant delta recovers loss without double movement" {
    var w: MotionWindow = .{};
    var distance: i32 = 0;
    // The second packet was lost. The third carries the previous delta.
    for ([_]u32{ 1, 3, 4, 3 }) |packet| {
        if (packet > 1 and w.relative(packet, packet - 1)) distance += 5;
        if (w.relative(packet, packet)) distance += 5;
    }
    try std.testing.expectEqual(@as(i32, 20), distance);
}
