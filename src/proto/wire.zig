const std = @import("std");

/// Maximum UDP datagram payload size supported by QuickRemote (safe for LAN & WAN).
pub const MAX_UDP_PACKET_BYTES: usize = 1472;
pub const COMMON_HEADER_SIZE: usize = 16;
pub const AEAD_TAG_SIZE: usize = 16;
pub const VIDEO_HEADER_SIZE: usize = 12;

pub const DEFAULT_MTU_LAN: usize = 1400;
pub const DEFAULT_MTU_VPN: usize = 1280;
pub const DEFAULT_MTU_WAN: usize = 1200;

pub const PacketType = enum(u4) {
    handshake = 0x0,
    input = 0x1,
    cursor = 0x2,
    feedback = 0x3,
    video = 0x4,
    control = 0x5,
    keepalive = 0x6,
    nat_punch = 0x7,
    usb_stream = 0x8,
    audio = 0x9,
    _,
};

/// 16-byte fixed little-endian common packet header (x86_64 native).
pub const CommonHeader = extern struct {
    /// [7:4] PacketType, [3] encrypted, [2] key_phase, [1:0] reserved
    type_flags: u8,
    /// Channel-specific flags
    sub_flags: u8,
    /// Payload length in bytes (excluding AEAD tag)
    payload_len: u16,
    /// Connection ID for 0-RTT connection migration
    conn_id: u32,
    /// Monotonic packet sequence (used directly in AEAD 96-bit nonce)
    packet_seq: u32,
    /// Sender monotonic timestamp in microseconds (wraps ~71 min)
    send_ts_us: u32,

    comptime {
        if (@sizeOf(CommonHeader) != COMMON_HEADER_SIZE) {
            @compileError("CommonHeader must be exactly 16 bytes");
        }
    }

    pub inline fn init(
        pkt_type: PacketType,
        encrypted: bool,
        key_phase: bool,
        sub_flags: u8,
        payload_len: u16,
        conn_id: u32,
        packet_seq: u32,
        send_ts_us: u32,
    ) CommonHeader {
        const tf: u8 = (@as(u8, @backingInt(pkt_type)) << 4) |
            (@as(u8, @intFromBool(encrypted)) << 3) |
            (@as(u8, @intFromBool(key_phase)) << 2);
        return .{
            .type_flags = tf,
            .sub_flags = sub_flags,
            .payload_len = payload_len,
            .conn_id = conn_id,
            .packet_seq = packet_seq,
            .send_ts_us = send_ts_us,
        };
    }

    pub inline fn packetType(self: CommonHeader) PacketType {
        return @fromBackingInt(@intCast(@as(u4, @truncate(self.type_flags >> 4))));
    }

    pub inline fn isEncrypted(self: CommonHeader) bool {
        return (self.type_flags & 0x08) != 0;
    }

    pub inline fn keyPhase(self: CommonHeader) bool {
        return (self.type_flags & 0x04) != 0;
    }

    pub inline fn encode(self: CommonHeader, dst: *[COMMON_HEADER_SIZE]u8) void {
        dst.* = std.mem.asBytes(&self).*;
    }

    pub inline fn decode(src: *const [COMMON_HEADER_SIZE]u8) CommonHeader {
        return std.mem.bytesToValue(CommonHeader, src);
    }
};

pub const VideoFrameFlags = packed struct(u8) {
    chroma_444: bool = false,
    ten_bit: bool = false,
    idr: bool = false,
    intra_refresh: bool = false,
    mark_ltr: bool = false,
    ref_ltr: bool = false,
    _reserved: u2 = 0,
};

/// 12-byte video shard header placed at the beginning of a Video packet payload.
pub const VideoHeader = extern struct {
    frame_id: u32,
    pkt_idx: u16,
    data_pkts: u8,
    parity_pkts: u8,
    frame_flags: VideoFrameFlags,
    ltr_slot: u8,
    slice_offset: u16,

    comptime {
        if (@sizeOf(VideoHeader) != VIDEO_HEADER_SIZE) {
            @compileError("VideoHeader must be exactly 12 bytes");
        }
    }

    pub inline fn isParity(self: VideoHeader) bool {
        return self.pkt_idx >= self.data_pkts;
    }

    pub inline fn encode(self: VideoHeader, dst: *[VIDEO_HEADER_SIZE]u8) void {
        dst.* = std.mem.asBytes(&self).*;
    }

    pub inline fn decode(src: *const [VIDEO_HEADER_SIZE]u8) VideoHeader {
        return std.mem.bytesToValue(VideoHeader, src);
    }
};

/// Redundant input event bundle (zero-wait loss recovery for mouse/keyboard).
pub const InputEventKind = enum(u8) {
    mouse_abs = 1,
    mouse_rel = 2,
    mouse_button = 3,
    mouse_wheel = 4,
    key_down = 5,
    key_up = 6,
};

pub const InputEvent = extern struct {
    seq: u32,
    kind: InputEventKind,
    flags: u8,
    /// ScanCode (keys) or button bitmask (mouse)
    code: u16,
    /// Absolute [0..65535] or signed relative delta
    x: i32,
    y: i32,

    comptime {
        if (@sizeOf(InputEvent) != 16) @compileError("InputEvent must be 16 bytes");
    }
};

/// Client -> Server congestion / loss / LTR feedback payload (24 bytes).
pub const FeedbackPayload = extern struct {
    /// Last completely decoded frame_id
    last_good_frame_id: u32,
    /// If non-zero, requests LTR recovery referencing `last_good_ltr_slot`
    nack_frame_id: u32,
    /// Estimated queuing delay above baseline in microseconds
    queuing_delay_us: i32,
    /// Measured packet loss in permille (0..1000)
    loss_permille: u16,
    /// Recommended FEC parity permille or burst length
    max_burst_loss: u8,
    /// Last confirmed LTR slot (0 or 1, 0xFF = none)
    last_good_ltr_slot: u8,
    /// Echoed server timestamp for RTT estimation
    echo_send_ts_us: u32,
    /// Client processing delay since receiving echoed packet (us)
    echo_hold_us: u32,

    comptime {
        if (@sizeOf(FeedbackPayload) != 24) @compileError("FeedbackPayload must be 24 bytes");
    }
};

/// Server -> Client hardware cursor update (12 bytes + optional RGBA bitmap).
pub const CursorHeader = extern struct {
    x: i16,
    y: i16,
    hotspot_x: u16,
    hotspot_y: u16,
    width: u16,
    height: u16,
    /// bit 0: visible, bit 1: shape_included
    flags: u8,
    _pad: [3]u8 = .{ 0, 0, 0 },

    comptime {
        if (@sizeOf(CursorHeader) != 16) @compileError("CursorHeader must be 16 bytes");
    }
};

/// Client <-> Server session control commands (dynamic chroma, SAS Ctrl+Alt+Del, IDR, audio).
pub const ControlCommand = enum(u8) {
    set_chroma_444 = 1,
    send_sas = 2,
    force_idr = 3,
    set_bitrate_kbps = 4,
    set_audio = 5,
    set_low_latency = 6,
    _,
};

/// Server -> Client low-latency audio frame header (8 bytes + Opus payload).
pub const AudioHeader = extern struct {
    /// Monotonic audio packet sequence number (1 per 5ms frame)
    seq: u32,
    /// bit 0: is_opus (1=Opus, 0=PCM16), bit 1: stream_reset (resumed after silence)
    flags: u8,
    channels: u8,
    frame_samples: u16,

    comptime {
        if (@sizeOf(AudioHeader) != 8) @compileError("AudioHeader must be 8 bytes");
    }
};

pub const ControlPayload = extern struct {
    cmd: ControlCommand,
    arg0: u8 = 0,
    _pad: u16 = 0,
    arg1: u32 = 0,

    comptime {
        if (@sizeOf(ControlPayload) != 8) @compileError("ControlPayload must be 8 bytes");
    }
};

/// Optional UDP Hole Punching Rendezvous signaling datagram (40 bytes).
/// Uses a hashed room ID so no plaintext credentials or video ever touch the rendezvous server.
pub const RendezvousKind = enum(u8) {
    register = 1,
    peer_info = 2,
    punch = 3,
    _,
};

pub const RendezvousRole = enum(u8) {
    host = 1,
    client = 2,
    _,
};

pub const RendezvousPacket = extern struct {
    magic: [4]u8 = .{ 'Q', 'R', 'V', 'Z' },
    kind: RendezvousKind,
    role: RendezvousRole,
    peer_port_be: u16 = 0,
    peer_ipv4_be: u32 = 0,
    nonce: u32 = 0,
    room_hash: [24]u8,

    comptime {
        if (@sizeOf(RendezvousPacket) != 40) @compileError("RendezvousPacket must be 40 bytes");
    }
};

test "CommonHeader & VideoHeader roundtrip" {
    const hdr = CommonHeader.init(.video, true, false, 0x5A, 1180, 0xDEAD_BEEF, 42, 123_456);
    var raw: [COMMON_HEADER_SIZE]u8 = undefined;
    hdr.encode(&raw);
    const dec = CommonHeader.decode(&raw);

    try std.testing.expectEqual(PacketType.video, dec.packetType());
    try std.testing.expect(dec.isEncrypted());
    try std.testing.expect(!dec.keyPhase());
    try std.testing.expectEqual(@as(u8, 0x5A), dec.sub_flags);
    try std.testing.expectEqual(@as(u16, 1180), dec.payload_len);
    try std.testing.expectEqual(@as(u32, 0xDEAD_BEEF), dec.conn_id);
    try std.testing.expectEqual(@as(u32, 42), dec.packet_seq);
    try std.testing.expectEqual(@as(u32, 123_456), dec.send_ts_us);

    const vh: VideoHeader = .{
        .frame_id = 999,
        .pkt_idx = 10,
        .data_pkts = 10,
        .parity_pkts = 2,
        .frame_flags = .{ .chroma_444 = true, .mark_ltr = true },
        .ltr_slot = 1,
        .slice_offset = 0,
    };
    var vraw: [VIDEO_HEADER_SIZE]u8 = undefined;
    vh.encode(&vraw);
    const vdec = VideoHeader.decode(&vraw);
    try std.testing.expect(vdec.isParity());
    try std.testing.expect(vdec.frame_flags.chroma_444);
    try std.testing.expect(vdec.frame_flags.mark_ltr);
    try std.testing.expectEqual(@as(u8, 1), vdec.ltr_slot);
}

// set_audio.arg1 capability. Old clients receive the original single payload.
// Flag 4 appends the previous Opus packet and LE current length. Flag 8
// preserves a lost reset on that previous packet. Never span DTX boundaries.
pub const AUDIO_RED: u32 = 1;
pub const AUDIO_PCM16: u32 = 2;
pub const AudioFrames = struct {
    current: []const u8,
    previous: ?[]const u8 = null,
};
pub fn audioFrames(flags: u8, payload: []const u8) ?AudioFrames {
    if (flags & 1 == 0 or payload.len == 0) return null;
    if (flags & 4 == 0) return if (payload.len <= 512) .{ .current = payload } else null;
    if (flags & 2 != 0 or payload.len < 4) return null;
    const end = payload.len - 2;
    const n = std.mem.readInt(u16, payload[end..][0..2], .little);
    if (n == 0 or n > 512 or n >= end or end - n > 512) return null;
    return .{ .current = payload[0..n], .previous = payload[n..end] };
}

test "audio redundancy boundaries and legacy decode" {
    try std.testing.expect(audioFrames(1, "a").?.previous == null);
    const pair = audioFrames(13, "abcde\x02\x00").?;
    try std.testing.expectEqualStrings("ab", pair.current);
    try std.testing.expectEqualStrings("cde", pair.previous.?);
    try std.testing.expect(audioFrames(5, "ab\x02\x00") == null);
    try std.testing.expect(audioFrames(7, "ab\x01\x00") == null);
}
