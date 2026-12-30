const std = @import("std");
const crypto = @import("crypto.zig");

const HEX = "0123456789abcdef";

pub fn encodeHex(bytes: [32]u8) [64]u8 {
    var out: [64]u8 = undefined;
    for (bytes, 0..) |b, i| {
        out[i * 2] = HEX[b >> 4];
        out[i * 2 + 1] = HEX[b & 0x0F];
    }
    return out;
}

fn hexVal(ch: u8) !u8 {
    return switch (ch) {
        '0'...'9' => ch - '0',
        'a'...'f' => ch - 'a' + 10,
        'A'...'F' => ch - 'A' + 10,
        else => error.InvalidHexKey,
    };
}

pub fn decodeHex(text: []const u8) ![32]u8 {
    const trimmed = std.mem.trim(u8, text, " \t\r\n");
    if (trimmed.len != 64) return error.InvalidHexKey;
    var out: [32]u8 = undefined;
    for (0..32) |i| {
        const hi = try hexVal(trimmed[i * 2]);
        const lo = try hexVal(trimmed[i * 2 + 1]);
        out[i] = (hi << 4) | lo;
    }
    return out;
}

/// Accepts either a 64-char hex string directly OR a path to a file containing a 64-char hex key.
pub fn loadKey32(io: std.Io, arg: []const u8) ![32]u8 {
    if (decodeHex(arg)) |k| {
        return k;
    } else |_| {}

    const file = try std.Io.Dir.cwd().openFile(io, arg, .{});
    defer file.close(io);
    var buf: [256]u8 = undefined;
    const n = try file.readPositionalAll(io, &buf, 0);
    return decodeHex(buf[0..n]);
}

pub fn loadKeyPair(io: std.Io, arg: []const u8) !crypto.KeyPair {
    const sec = try loadKey32(io, arg);
    return crypto.KeyPair.generateDeterministic(sec);
}

pub fn writeKeyFile(io: std.Io, path: []const u8, key: [32]u8) !void {
    const hex = encodeHex(key);
    var line: [65]u8 = undefined;
    @memcpy(line[0..64], &hex);
    line[64] = '\n';
    const file = try std.Io.Dir.cwd().createFile(io, path, .{ .truncate = true });
    defer file.close(io);
    try file.writeStreamingAll(io, &line);
}

/// Generates a fresh X25519 keypair and saves `<prefix>.key` (secret) and `<prefix>.pub` (public).
pub fn generateAndSaveKeyPair(io: std.Io, allocator: std.mem.Allocator, prefix: []const u8) !crypto.KeyPair {
    const kp = crypto.KeyPair.generate(io);
    const sec_path = try std.fmt.allocPrint(allocator, "{s}.key", .{prefix});
    defer allocator.free(sec_path);
    const pub_path = try std.fmt.allocPrint(allocator, "{s}.pub", .{prefix});
    defer allocator.free(pub_path);
    try writeKeyFile(io, sec_path, kp.secret_key);
    try writeKeyFile(io, pub_path, kp.public_key);
    return kp;
}

/// Hashes a room string into a 24-byte token for UDP hole-punching rendezvous signaling.
pub fn hashRoomId(room: []const u8) [24]u8 {
    var digest: [32]u8 = undefined;
    var h = std.crypto.hash.blake2.Blake2s256.init(.{});
    h.update("QuickRemote-Rendezvous-v1:");
    h.update(room);
    h.final(&digest);
    return digest[0..24].*;
}

test "keyfile hex roundtrip and room hash" {
    const kp = crypto.KeyPair.generateDeterministic(@splat(0x42));
    const hex = encodeHex(kp.public_key);
    const dec = try decodeHex(&hex);
    try std.testing.expectEqualSlices(u8, &kp.public_key, &dec);

    const r1 = hashRoomId("home-rtx3080");
    const r2 = hashRoomId("home-rtx3080");
    const r3 = hashRoomId("other-room");
    try std.testing.expectEqualSlices(u8, &r1, &r2);
    try std.testing.expect(!std.mem.eql(u8, &r1, &r3));
}
