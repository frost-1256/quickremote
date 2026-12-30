const std = @import("std");

/// Lock-free Single-Producer Single-Consumer (SPSC) bounded ring buffer.
/// Cache-line padded (64B) to prevent false sharing between producer and consumer cores.
/// Zero heap allocations; all storage lives inline.
pub fn SpscRing(comptime T: type, comptime capacity_pow2: usize) type {
    comptime {
        if (capacity_pow2 < 2 or !std.math.isPowerOfTwo(capacity_pow2)) {
            @compileError("SpscRing capacity must be a power of two >= 2");
        }
    }

    const mask: usize = capacity_pow2 - 1;

    return struct {
        const Self = @This();

        // Producer-owned cache line
        head: std.atomic.Value(usize) align(64) = .init(0),
        cached_tail: usize = 0,

        // Consumer-owned cache line
        tail: std.atomic.Value(usize) align(64) = .init(0),
        cached_head: usize = 0,

        // Backing storage
        buf: [capacity_pow2]T align(64) = undefined,

        pub fn init() Self {
            return .{};
        }

        pub inline fn capacity() usize {
            return capacity_pow2;
        }

        pub inline fn tryPush(self: *Self, item: T) bool {
            const h = self.head.load(.monotonic);
            if (h -% self.cached_tail >= capacity_pow2) {
                self.cached_tail = self.tail.load(.acquire);
                if (h -% self.cached_tail >= capacity_pow2) {
                    return false;
                }
            }
            self.buf[h & mask] = item;
            self.head.store(h +% 1, .release);
            return true;
        }

        pub inline fn tryPop(self: *Self) ?T {
            const t = self.tail.load(.monotonic);
            if (self.cached_head == t) {
                self.cached_head = self.head.load(.acquire);
                if (self.cached_head == t) {
                    return null;
                }
            }
            const item = self.buf[t & mask];
            self.tail.store(t +% 1, .release);
            return item;
        }

        pub inline fn lenApprox(self: *const Self) usize {
            const h = self.head.load(.acquire);
            const t = self.tail.load(.acquire);
            return h -% t;
        }
    };
}

test "SpscRing basic push/pop and wrap-around" {
    var q = SpscRing(u64, 4).init();
    try std.testing.expectEqual(@as(?u64, null), q.tryPop());

    try std.testing.expect(q.tryPush(10));
    try std.testing.expect(q.tryPush(20));
    try std.testing.expect(q.tryPush(30));
    try std.testing.expect(q.tryPush(40));
    try std.testing.expect(!q.tryPush(50)); // full

    try std.testing.expectEqual(@as(?u64, 10), q.tryPop());
    try std.testing.expectEqual(@as(?u64, 20), q.tryPop());
    try std.testing.expect(q.tryPush(50));
    try std.testing.expect(q.tryPush(60));
    try std.testing.expect(!q.tryPush(70));

    try std.testing.expectEqual(@as(?u64, 30), q.tryPop());
    try std.testing.expectEqual(@as(?u64, 40), q.tryPop());
    try std.testing.expectEqual(@as(?u64, 50), q.tryPop());
    try std.testing.expectEqual(@as(?u64, 60), q.tryPop());
    try std.testing.expectEqual(@as(?u64, null), q.tryPop());
}
