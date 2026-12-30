const std = @import("std");

/// Allocator guard used in tests and debug builds to enforce
/// Zero-Allocation Steady State on streaming hot paths.
pub const FailAllocator = struct {
    pub fn allocator() std.mem.Allocator {
        return .{
            .ptr = undefined,
            .vtable = &vtable,
        };
    }

    const vtable: std.mem.Allocator.VTable = .{
        .alloc = alloc,
        .resize = resize,
        .remap = remap,
        .free = free,
    };

    fn alloc(_: *anyopaque, _: usize, _: std.mem.Alignment, _: usize) ?[*]u8 {
        @panic("Zero-Alloc violation: unexpected heap allocation on hot path");
    }

    fn resize(_: *anyopaque, _: []u8, _: std.mem.Alignment, _: usize, _: usize) bool {
        @panic("Zero-Alloc violation: unexpected heap resize on hot path");
    }

    fn remap(_: *anyopaque, _: []u8, _: std.mem.Alignment, _: usize, _: usize) ?[*]u8 {
        @panic("Zero-Alloc violation: unexpected heap remap on hot path");
    }

    fn free(_: *anyopaque, _: []u8, _: std.mem.Alignment, _: usize) void {
        @panic("Zero-Alloc violation: unexpected heap free on hot path");
    }
};
