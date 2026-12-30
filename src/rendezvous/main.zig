const std = @import("std");
const proto = @import("proto");
const c = @import("c_rvz");

const MAX_ROOMS: usize = 128;
const ROOM_TTL_SEC: i64 = 90;

const Endpoint = struct {
    ipv4_be: u32 = 0,
    port_be: u16 = 0,
    last_seen: i64 = 0,
    valid: bool = false,
};

const RoomSlot = struct {
    used: bool = false,
    room_hash: [24]u8 = @splat(0),
    host: Endpoint = .{},
    client: Endpoint = .{},
};

fn nowSec() i64 {
    var ts: c.struct_timespec = undefined;
    _ = c.clock_gettime(c.CLOCK_MONOTONIC, &ts);
    return @intCast(ts.tv_sec);
}

fn sendPeerInfo(fd: c_int, dst: Endpoint, peer: Endpoint, role: proto.wire.RendezvousRole, room_hash: [24]u8) void {
    const pkt: proto.wire.RendezvousPacket = .{
        .kind = .peer_info,
        .role = role,
        .peer_port_be = peer.port_be,
        .peer_ipv4_be = peer.ipv4_be,
        .nonce = 0,
        .room_hash = room_hash,
    };
    var addr: c.struct_sockaddr_in = std.mem.zeroes(c.struct_sockaddr_in);
    addr.sin_family = c.AF_INET;
    addr.sin_addr.s_addr = dst.ipv4_be;
    addr.sin_port = dst.port_be;
    _ = c.sendto(fd, std.mem.asBytes(&pkt).ptr, @sizeOf(proto.wire.RendezvousPacket), 0, @ptrCast(&addr), @sizeOf(c.struct_sockaddr_in));
}

pub fn main(init: std.process.Init) !void {
    const arena = init.arena.allocator();
    const args = try init.minimal.args.toSlice(arena);

    var port: u16 = 47991;
    var i: usize = 1;
    while (i < args.len) : (i += 1) {
        if (std.mem.eql(u8, args[i], "--port") and i + 1 < args.len) {
            i += 1;
            port = std.fmt.parseInt(u16, args[i], 10) catch 47991;
        }
    }

    const fd = c.socket(c.AF_INET, c.SOCK_DGRAM | c.SOCK_CLOEXEC, c.IPPROTO_UDP);
    if (fd < 0) return error.SocketFailed;
    defer _ = c.close(fd);

    var bind_addr: c.struct_sockaddr_in = std.mem.zeroes(c.struct_sockaddr_in);
    bind_addr.sin_family = c.AF_INET;
    bind_addr.sin_addr.s_addr = c.INADDR_ANY;
    bind_addr.sin_port = std.mem.nativeToBig(u16, port);
    if (c.bind(fd, @ptrCast(&bind_addr), @sizeOf(c.struct_sockaddr_in)) != 0) {
        return error.BindFailed;
    }

    std.debug.print("[rendezvous] Zero-Alloc UDP Hole-Punching server listening on :{d} (max_rooms={d})\n", .{ port, MAX_ROOMS });

    var rooms: [MAX_ROOMS]RoomSlot = @splat(.{});
    var rx_buf: [64]u8 = undefined;

    while (true) {
        var from: c.struct_sockaddr_in = undefined;
        var from_len: c.socklen_t = @sizeOf(c.struct_sockaddr_in);
        const n = c.recvfrom(fd, &rx_buf, rx_buf.len, 0, @ptrCast(&from), &from_len);
        if (n != @sizeOf(proto.wire.RendezvousPacket)) continue;

        const pkt = std.mem.bytesToValue(proto.wire.RendezvousPacket, rx_buf[0..@sizeOf(proto.wire.RendezvousPacket)]);
        if (!std.mem.eql(u8, &pkt.magic, "QRVZ")) continue;
        if (pkt.kind != .register) continue;

        const now = nowSec();
        var slot: ?*RoomSlot = null;
        var free_slot: ?*RoomSlot = null;

        for (&rooms) |*r| {
            if (r.used) {
                const host_fresh = r.host.valid and (now - r.host.last_seen <= ROOM_TTL_SEC);
                const client_fresh = r.client.valid and (now - r.client.last_seen <= ROOM_TTL_SEC);
                if (!host_fresh) r.host.valid = false;
                if (!client_fresh) r.client.valid = false;
                if (!r.host.valid and !r.client.valid) r.used = false;
            }
            if (r.used and std.mem.eql(u8, &r.room_hash, &pkt.room_hash)) {
                slot = r;
                break;
            }
            if (!r.used and free_slot == null) free_slot = r;
        }

        const target = slot orelse free_slot orelse continue;
        if (!target.used) {
            target.* = .{ .used = true, .room_hash = pkt.room_hash };
        }

        const ep: Endpoint = .{
            .ipv4_be = from.sin_addr.s_addr,
            .port_be = from.sin_port,
            .last_seen = now,
            .valid = true,
        };

        switch (pkt.role) {
            .host => target.host = ep,
            .client => target.client = ep,
            else => continue,
        }

        // As soon as both sides are registered, exchange public endpoints for simultaneous UDP hole punch!
        if (target.host.valid and target.client.valid) {
            sendPeerInfo(fd, target.host, target.client, .client, target.room_hash);
            sendPeerInfo(fd, target.client, target.host, .host, target.room_hash);
        }
    }
}
