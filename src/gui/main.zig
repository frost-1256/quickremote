const std = @import("std");
const nanoui = @import("nanoui");
const proto = @import("proto");
const ui = nanoui.ui;
const kit = nanoui.kit;

const c_posix = struct {
    extern "c" fn access(path: [*:0]const u8, mode: c_int) c_int;
    extern "c" fn kill(pid: c_int, sig: c_int) c_int;
    const R_OK: c_int = 4;
    const W_OK: c_int = 2;
    const SIGTERM: c_int = 15;
};

const MAX_PROFILES = 8;
const MAX_USB_DEVS = 24;

const Profile = struct {
    name: [64]u8 = @splat(0),
    name_len: usize = 0,
    host: [64]u8 = @splat(0),
    host_len: usize = 0,
    port: u16 = 47990,
    plaintext_vpn: bool = true,
    use_rendezvous: bool = false,
    rvz_host: [64]u8 = @splat(0),
    rvz_host_len: usize = 0,
    rvz_port: u16 = 47991,
    room: [64]u8 = @splat(0),
    room_len: usize = 0,

    fn setStr(dst: *[64]u8, len: *usize, src: []const u8) void {
        const n = @min(src.len, dst.len);
        @memcpy(dst[0..n], src[0..n]);
        len.* = n;
    }

    fn init(name: []const u8, host: []const u8, port: u16, plaintext_vpn: bool) Profile {
        var p: Profile = .{ .port = port, .plaintext_vpn = plaintext_vpn };
        setStr(&p.name, &p.name_len, name);
        setStr(&p.host, &p.host_len, host);
        return p;
    }

    fn nameSlice(self: *const Profile) []const u8 {
        return self.name[0..self.name_len];
    }
    fn hostSlice(self: *const Profile) []const u8 {
        return self.host[0..self.host_len];
    }
    fn rvzHostSlice(self: *const Profile) []const u8 {
        return self.rvz_host[0..self.rvz_host_len];
    }
    fn roomSlice(self: *const Profile) []const u8 {
        return self.room[0..self.room_len];
    }
};

const UsbDevice = struct {
    busid: [24]u8 = @splat(0),
    busid_len: usize = 0,
    vidpid: [16]u8 = @splat(0),
    vidpid_len: usize = 0,
    product: [64]u8 = @splat(0),
    product_len: usize = 0,
    speed: [16]u8 = @splat(0),
    speed_len: usize = 0,
    rw_ok: bool = false,

    fn busidSlice(self: *const UsbDevice) []const u8 {
        return self.busid[0..self.busid_len];
    }
    fn vidpidSlice(self: *const UsbDevice) []const u8 {
        return self.vidpid[0..self.vidpid_len];
    }
    fn productSlice(self: *const UsbDevice) []const u8 {
        return self.product[0..self.product_len];
    }
    fn speedSlice(self: *const UsbDevice) []const u8 {
        return self.speed[0..self.speed_len];
    }
};

const PingState = enum(u8) {
    checking,
    online,
    offline,
};

const JsonProfile = struct {
    name: []const u8,
    host: []const u8,
    port: u16 = 47990,
    plaintext_vpn: bool = true,
    use_rendezvous: bool = false,
    rendezvous_host: []const u8 = "",
    rendezvous_port: u16 = 47991,
    room: []const u8 = "",
};

const JsonConfig = struct {
    selected_profile: usize = 0,
    chroma_444: bool = true,
    ultra_low_latency: bool = false,
    fullscreen: bool = true,
    capture: bool = true,
    audio: bool = true,
    audio_pcm: bool = false,
    busy_poll: bool = false,
    gpu_boost: bool = false,
    use_vpp: bool = false,
    shadow_boost: bool = false,
    dev_keys: bool = false,
    usb_selector: []const u8 = "",
    profiles: []const JsonProfile = &.{},
};

const AppState = struct {
    io: std.Io,
    gpa: std.mem.Allocator,
    home: []const u8,
    client_bin: []const u8,
    window: ?*nanoui.Window = null,
    toaster: kit.Toaster = undefined,

    // Persistent settings
    profiles: [MAX_PROFILES]Profile = @splat(.{}),
    profile_count: usize = 0,
    selected: usize = 0,
    chroma_idx: usize = 0, // 0 = 4:4:4, 1 = 4:2:0
    fullscreen: bool = true,
    capture: bool = true,
    audio: bool = true,
    audio_pcm: bool = false,
    busy_poll: bool = false,
    gpu_boost: bool = false,
    use_vpp: bool = false,
    shadow_boost: bool = false,
    dev_keys: bool = false,
    usb_sel: [24]u8 = @splat(0),
    usb_sel_len: usize = 0,

    // Sheet & editor state
    sheet_open: bool = false,
    sheet_tab: usize = 0, // 0=接続先, 1=USB, 2=鍵
    ed_name: ui.TextBuffer = .{},
    ed_host: ui.TextBuffer = .{},
    ed_port: ui.TextBuffer = .{},
    ed_rvz_host: ui.TextBuffer = .{},
    ed_room: ui.TextBuffer = .{},
    ed_loaded_for: usize = std.math.maxInt(usize),

    // USB device cache
    usb_devs: [MAX_USB_DEVS]UsbDevice = @splat(.{}),
    usb_count: usize = 0,

    // Keys state
    has_client_key: bool = false,
    has_server_pub: bool = false,
    client_pub_hex: [64]u8 = @splat(0),
    server_pub_hex: [64]u8 = @splat(0),

    // Live Ping & Connection state (atomic for background worker safety)
    ping_state: std.atomic.Value(u8) = .init(@intFromEnum(PingState.checking)),
    ping_rtt_tenths_ms: std.atomic.Value(u32) = .init(0),
    ping_gen: std.atomic.Value(u32) = .init(0),

    connected: std.atomic.Value(bool) = .init(false),
    child_pid: std.atomic.Value(i32) = .init(0),
    last_exit_code: std.atomic.Value(i32) = .init(0),
    pending_disconnect_toast: std.atomic.Value(bool) = .init(false),

    fn init(io: std.Io, gpa: std.mem.Allocator, home: []const u8, client_bin: []const u8) AppState {
        var s: AppState = .{
            .io = io,
            .gpa = gpa,
            .home = home,
            .client_bin = client_bin,
            .toaster = .{ .gpa = gpa },
        };
        s.loadDefaults();
        s.loadConfig();
        s.scanUsb();
        s.refreshKeys();
        s.syncEditorFromSelected();
        return s;
    }

    fn deinit(s: *AppState) void {
        s.disconnect();
        s.ed_name.deinit();
        s.ed_host.deinit();
        s.ed_port.deinit();
        s.ed_rvz_host.deinit();
        s.ed_room.deinit();
    }

    fn loadDefaults(s: *AppState) void {
        s.profiles[0] = Profile.init("Tailscale / VPN", "100.64.0.1", 47990, true);
        s.profiles[1] = Profile.init("Home LAN", "192.168.1.100", 47990, false);
        s.profile_count = 2;
        s.selected = 0;
    }

    fn currentProfile(s: *AppState) *Profile {
        if (s.profile_count == 0) s.loadDefaults();
        if (s.selected >= s.profile_count) s.selected = 0;
        return &s.profiles[s.selected];
    }

    fn usbSelSlice(s: *const AppState) []const u8 {
        return s.usb_sel[0..s.usb_sel_len];
    }

    fn setUsbSel(s: *AppState, sel: []const u8) void {
        const n = @min(sel.len, s.usb_sel.len);
        @memcpy(s.usb_sel[0..n], sel[0..n]);
        s.usb_sel_len = n;
    }

    fn configPath(s: *const AppState, buf: []u8) []const u8 {
        return std.fmt.bufPrint(buf, "{s}/.config/quickremote/config.json", .{s.home}) catch "";
    }

    fn loadConfig(s: *AppState) void {
        var path_buf: [512]u8 = undefined;
        const path = s.configPath(&path_buf);
        const file = std.Io.Dir.cwd().openFile(s.io, path, .{}) catch return;
        defer file.close(s.io);
        var raw: [16384]u8 = undefined;
        const n = file.readPositionalAll(s.io, &raw, 0) catch return;
        const parsed = std.json.parseFromSlice(JsonConfig, s.gpa, raw[0..n], .{ .ignore_unknown_fields = true }) catch return;
        defer parsed.deinit();

        const jc = parsed.value;
        s.chroma_idx = if (jc.ultra_low_latency) 2 else if (jc.chroma_444) 0 else 1;
        s.fullscreen = jc.fullscreen;
        s.capture = jc.capture;
        s.audio = jc.audio;
        s.audio_pcm = jc.audio_pcm;
        s.busy_poll = jc.busy_poll;
        s.gpu_boost = jc.gpu_boost;
        s.use_vpp = jc.use_vpp;
        s.shadow_boost = jc.shadow_boost;
        s.dev_keys = jc.dev_keys;
        s.setUsbSel(jc.usb_selector);
        if (jc.profiles.len > 0) {
            s.profile_count = 0;
            for (jc.profiles) |jp| {
                if (s.profile_count >= MAX_PROFILES) break;
                var p = Profile.init(jp.name, jp.host, jp.port, jp.plaintext_vpn);
                p.use_rendezvous = jp.use_rendezvous;
                Profile.setStr(&p.rvz_host, &p.rvz_host_len, jp.rendezvous_host);
                p.rvz_port = jp.rendezvous_port;
                Profile.setStr(&p.room, &p.room_len, jp.room);
                s.profiles[s.profile_count] = p;
                s.profile_count += 1;
            }
            s.selected = @min(jc.selected_profile, s.profile_count - 1);
        }
    }

    fn saveConfig(s: *AppState) void {
        var dir_buf: [512]u8 = undefined;
        const dir_path = std.fmt.bufPrint(&dir_buf, "{s}/.config/quickremote", .{s.home}) catch return;
        std.Io.Dir.cwd().createDirPath(s.io, dir_path) catch {};

        var jprofs: [MAX_PROFILES]JsonProfile = undefined;
        for (0..s.profile_count) |i| {
            const p = &s.profiles[i];
            jprofs[i] = .{
                .name = p.nameSlice(),
                .host = p.hostSlice(),
                .port = p.port,
                .plaintext_vpn = p.plaintext_vpn,
                .use_rendezvous = p.use_rendezvous,
                .rendezvous_host = p.rvzHostSlice(),
                .rendezvous_port = p.rvz_port,
                .room = p.roomSlice(),
            };
        }
        const jc: JsonConfig = .{
            .selected_profile = s.selected,
            .chroma_444 = (s.chroma_idx == 0),
            .ultra_low_latency = (s.chroma_idx == 2),
            .fullscreen = s.fullscreen,
            .capture = s.capture,
            .audio = s.audio,
            .audio_pcm = s.audio_pcm,
            .busy_poll = s.busy_poll,
            .gpu_boost = s.gpu_boost,
            .use_vpp = s.use_vpp,
            .shadow_boost = s.shadow_boost,
            .dev_keys = s.dev_keys,
            .usb_selector = s.usbSelSlice(),
            .profiles = jprofs[0..s.profile_count],
        };

        var out: std.Io.Writer.Allocating = .init(s.gpa);
        defer out.deinit();
        std.json.Stringify.value(jc, .{ .whitespace = .indent_2 }, &out.writer) catch return;

        var path_buf: [512]u8 = undefined;
        const path = s.configPath(&path_buf);
        const file = std.Io.Dir.cwd().createFile(s.io, path, .{ .truncate = true }) catch return;
        defer file.close(s.io);
        file.writeStreamingAll(s.io, out.written()) catch {};
    }

    fn syncEditorFromSelected(s: *AppState) void {
        const p = s.currentProfile();
        s.ed_name.set(p.nameSlice());
        s.ed_host.set(p.hostSlice());
        var pbuf: [16]u8 = undefined;
        const pstr = std.fmt.bufPrint(&pbuf, "{d}", .{p.port}) catch "47990";
        s.ed_port.set(pstr);
        s.ed_rvz_host.set(p.rvzHostSlice());
        s.ed_room.set(p.roomSlice());
        s.ed_loaded_for = s.selected;
    }

    fn applyEditorToSelected(s: *AppState) void {
        const p = s.currentProfile();
        const nm = std.mem.trim(u8, s.ed_name.text(), " \t\r\n");
        const hs = std.mem.trim(u8, s.ed_host.text(), " \t\r\n");
        if (nm.len > 0) Profile.setStr(&p.name, &p.name_len, nm);
        if (hs.len > 0) Profile.setStr(&p.host, &p.host_len, hs);
        p.port = std.fmt.parseInt(u16, std.mem.trim(u8, s.ed_port.text(), " \t\r\n"), 10) catch p.port;
        Profile.setStr(&p.rvz_host, &p.rvz_host_len, std.mem.trim(u8, s.ed_rvz_host.text(), " \t\r\n"));
        Profile.setStr(&p.room, &p.room_len, std.mem.trim(u8, s.ed_room.text(), " \t\r\n"));
        s.saveConfig();
        s.triggerPing();
        s.toaster.push(.{ .status = .success, .title = "保存しました", .duration = 2 });
    }

    fn readTinyFile(io: std.Io, path: []const u8, out: []u8) ?[]const u8 {
        const f = std.Io.Dir.cwd().openFile(io, path, .{}) catch return null;
        defer f.close(io);
        const n = f.readPositionalAll(io, out, 0) catch return null;
        return std.mem.trim(u8, out[0..n], " \t\r\n");
    }

    fn scanUsb(s: *AppState) void {
        s.usb_count = 0;
        var dir = std.Io.Dir.cwd().openDir(s.io, "/sys/bus/usb/devices", .{ .iterate = true }) catch return;
        defer dir.close(s.io);
        var it = dir.iterate();
        while (it.next(s.io) catch null) |ent| {
            if (s.usb_count >= MAX_USB_DEVS) break;
            if (std.mem.indexOfScalar(u8, ent.name, ':') != null) continue;
            if (std.mem.startsWith(u8, ent.name, "usb")) continue;

            var pbuf: [256]u8 = undefined;
            var vbuf: [32]u8 = undefined;
            var pidbuf: [32]u8 = undefined;
            const vp = std.fmt.bufPrint(&pbuf, "/sys/bus/usb/devices/{s}/idVendor", .{ent.name}) catch continue;
            const vid = readTinyFile(s.io, vp, &vbuf) orelse continue;
            const pp = std.fmt.bufPrint(&pbuf, "/sys/bus/usb/devices/{s}/idProduct", .{ent.name}) catch continue;
            const pid = readTinyFile(s.io, pp, &pidbuf) orelse continue;

            var dev: UsbDevice = .{};
            const bn = @min(ent.name.len, dev.busid.len);
            @memcpy(dev.busid[0..bn], ent.name[0..bn]);
            dev.busid_len = bn;

            const vps = std.fmt.bufPrint(&dev.vidpid, "{s}:{s}", .{ vid, pid }) catch continue;
            dev.vidpid_len = vps.len;

            var sbuf: [32]u8 = undefined;
            const sp_path = std.fmt.bufPrint(&pbuf, "/sys/bus/usb/devices/{s}/speed", .{ent.name}) catch "";
            const spd = readTinyFile(s.io, sp_path, &sbuf) orelse "?";
            const sn = @min(spd.len, dev.speed.len);
            @memcpy(dev.speed[0..sn], spd[0..sn]);
            dev.speed_len = sn;

            var prbuf: [96]u8 = undefined;
            const pr_path = std.fmt.bufPrint(&pbuf, "/sys/bus/usb/devices/{s}/product", .{ent.name}) catch "";
            const prod = readTinyFile(s.io, pr_path, &prbuf) orelse vps;
            const pn = @min(prod.len, dev.product.len);
            @memcpy(dev.product[0..pn], prod[0..pn]);
            dev.product_len = pn;

            var bnbuf: [16]u8 = undefined;
            var dnbuf: [16]u8 = undefined;
            const bus_path = std.fmt.bufPrint(&pbuf, "/sys/bus/usb/devices/{s}/busnum", .{ent.name}) catch "";
            const dev_path = std.fmt.bufPrint(&pbuf, "/sys/bus/usb/devices/{s}/devnum", .{ent.name}) catch "";
            const bnum = std.fmt.parseInt(u32, readTinyFile(s.io, bus_path, &bnbuf) orelse "0", 10) catch 0;
            const dnum = std.fmt.parseInt(u32, readTinyFile(s.io, dev_path, &dnbuf) orelse "0", 10) catch 0;
            if (bnum > 0 and dnum > 0) {
                var node_z: [64]u8 = @splat(0);
                _ = std.fmt.bufPrint(node_z[0..63], "/dev/bus/usb/{d:0>3}/{d:0>3}", .{ bnum, dnum }) catch {};
                dev.rw_ok = (c_posix.access(@ptrCast(&node_z), c_posix.R_OK | c_posix.W_OK) == 0);
            }

            s.usb_devs[s.usb_count] = dev;
            s.usb_count += 1;
        }
    }

    fn refreshKeys(s: *AppState) void {
        var pbuf: [512]u8 = undefined;
        var kbuf: [128]u8 = undefined;
        const ck_p = std.fmt.bufPrint(&pbuf, "{s}/.config/quickremote/client.key", .{s.home}) catch "";
        s.has_client_key = (readTinyFile(s.io, ck_p, &kbuf) != null);

        const cp_p = std.fmt.bufPrint(&pbuf, "{s}/.config/quickremote/client.pub", .{s.home}) catch "";
        if (readTinyFile(s.io, cp_p, &kbuf)) |hex| {
            if (hex.len == 64) @memcpy(&s.client_pub_hex, hex);
        } else {
            @memset(&s.client_pub_hex, 0);
        }

        const sp_p = std.fmt.bufPrint(&pbuf, "{s}/.config/quickremote/server.pub", .{s.home}) catch "";
        if (readTinyFile(s.io, sp_p, &kbuf)) |hex| {
            if (hex.len == 64) {
                @memcpy(&s.server_pub_hex, hex);
                s.has_server_pub = true;
            } else s.has_server_pub = false;
        } else {
            @memset(&s.server_pub_hex, 0);
            s.has_server_pub = false;
        }
    }

    fn regenerateClientKeys(s: *AppState) void {
        var pbuf: [512]u8 = undefined;
        const prefix = std.fmt.bufPrint(&pbuf, "{s}/.config/quickremote/client", .{s.home}) catch return;
        const res = std.process.run(s.gpa, s.io, .{
            .argv = &.{ s.client_bin, "--keygen", prefix },
        }) catch {
            s.toaster.push(.{ .status = .danger, .title = "鍵生成に失敗しました", .duration = 3 });
            return;
        };
        defer s.gpa.free(res.stdout);
        defer s.gpa.free(res.stderr);
        s.refreshKeys();
        s.toaster.push(.{ .status = .success, .title = "新しい X25519 鍵を生成しました", .duration = 3 });
    }

    fn wakeUi(ctx: ?*anyopaque) callconv(.c) void {
        // A GLib wake alone does not invalidate a static nanoui view.
        const s: *AppState = @ptrCast(@alignCast(ctx.?));
        if (s.window) |window| window.redraw();
    }

    fn triggerPing(s: *AppState) void {
        const gen = s.ping_gen.fetchAdd(1, .acq_rel) + 1;
        s.ping_state.store(@intFromEnum(PingState.checking), .release);

        var host_copy: [64]u8 = @splat(0);
        const hs = s.currentProfile().hostSlice();
        const n = @min(hs.len, host_copy.len);
        @memcpy(host_copy[0..n], hs[0..n]);

        const Ctx = struct {
            state: *AppState,
            host: [64]u8,
            len: usize,
            gen: u32,
        };
        const ctx = s.gpa.create(Ctx) catch return;
        ctx.* = .{ .state = s, .host = host_copy, .len = n, .gen = gen };

        const th = std.Thread.spawn(.{}, struct {
            fn run(c: *Ctx) void {
                defer c.state.gpa.destroy(c);
                const host_s = c.host[0..c.len];
                const res = std.process.run(c.state.gpa, c.state.io, .{
                    .argv = &.{ "ping", "-c", "1", "-W", "1", host_s },
                }) catch {
                    if (c.state.ping_gen.load(.acquire) == c.gen) {
                        c.state.ping_state.store(@intFromEnum(PingState.offline), .release);
                        _ = nanoui.App.onMain(c.state, wakeUi);
                    }
                    return;
                };
                defer c.state.gpa.free(res.stdout);
                defer c.state.gpa.free(res.stderr);

                if (c.state.ping_gen.load(.acquire) != c.gen) return;
                if (res.term == .exited and res.term.exited == 0) {
                    var tenths: u32 = 10;
                    if (std.mem.indexOf(u8, res.stdout, "time=")) |idx| {
                        const tail = res.stdout[idx + 5 ..];
                        const end = std.mem.indexOfAny(u8, tail, " \t\r\n") orelse tail.len;
                        if (std.fmt.parseFloat(f64, tail[0..end])) |ms| {
                            tenths = @intFromFloat(@max(1.0, ms * 10.0));
                        } else |_| {}
                    }
                    c.state.ping_rtt_tenths_ms.store(tenths, .release);
                    c.state.ping_state.store(@intFromEnum(PingState.online), .release);
                } else {
                    c.state.ping_state.store(@intFromEnum(PingState.offline), .release);
                }
                _ = nanoui.App.onMain(c.state, wakeUi);
            }
        }.run, .{ctx}) catch {
            s.gpa.destroy(ctx);
            return;
        };
        th.detach();
    }

    fn connectOrDisconnect(s: *AppState) void {
        if (s.connected.load(.acquire)) {
            s.disconnect();
            return;
        }
        s.saveConfig();

        const p = s.currentProfile();
        var argv_list: std.ArrayList([]const u8) = .empty;
        const port_s = std.fmt.allocPrint(s.gpa, "{d}", .{p.port}) catch return;
        argv_list.append(s.gpa, s.client_bin) catch return;
        argv_list.append(s.gpa, s.gpa.dupe(u8, p.hostSlice()) catch return) catch return;
        argv_list.append(s.gpa, "--port") catch return;
        argv_list.append(s.gpa, port_s) catch return;
        argv_list.append(s.gpa, if (s.chroma_idx == 2) "--ull" else if (s.chroma_idx == 0) "--444" else "--420") catch return;
        if (s.fullscreen) argv_list.append(s.gpa, "--fullscreen") catch return;
        if (s.capture) argv_list.append(s.gpa, "--capture") catch return;
        if (!s.audio) argv_list.append(s.gpa, "--no-audio") catch return;
        if (s.audio and s.audio_pcm) argv_list.append(s.gpa, "--audio-pcm") catch return;
        if (s.busy_poll) argv_list.append(s.gpa, "--busy-poll") catch return;
        if (s.gpu_boost) argv_list.append(s.gpa, "--gpu-boost") catch return;
        if (s.use_vpp) argv_list.append(s.gpa, "--vpp") catch return;
        if (s.shadow_boost) argv_list.append(s.gpa, "--shadow-boost") catch return;
        if (p.plaintext_vpn) argv_list.append(s.gpa, "--plaintext-vpn") catch return;
        if (s.dev_keys) argv_list.append(s.gpa, "--dev-keys") catch return;
        if (p.use_rendezvous and p.rvz_host_len > 0 and p.room_len > 0) {
            argv_list.append(s.gpa, "--rendezvous") catch return;
            argv_list.append(s.gpa, s.gpa.dupe(u8, p.rvzHostSlice()) catch return) catch return;
            argv_list.append(s.gpa, "--rendezvous-port") catch return;
            argv_list.append(s.gpa, std.fmt.allocPrint(s.gpa, "{d}", .{p.rvz_port}) catch return) catch return;
            argv_list.append(s.gpa, "--room") catch return;
            argv_list.append(s.gpa, s.gpa.dupe(u8, p.roomSlice()) catch return) catch return;
        }
        if (s.usb_sel_len > 0) {
            argv_list.append(s.gpa, "--usb") catch return;
            argv_list.append(s.gpa, s.gpa.dupe(u8, s.usbSelSlice()) catch return) catch return;
        }

        const child = std.process.spawn(s.io, .{
            .argv = argv_list.items,
            .stdin = .ignore,
            .stdout = .inherit,
            .stderr = .inherit,
        }) catch {
            s.toaster.push(.{ .status = .danger, .title = "クライアントを起動できませんでした", .duration = 3 });
            return;
        };

        s.child_pid.store(@intCast(child.id orelse 0), .release);
        s.connected.store(true, .release);

        const WaitCtx = struct {
            state: *AppState,
            child: std.process.Child,
        };
        const wctx = s.gpa.create(WaitCtx) catch return;
        wctx.* = .{ .state = s, .child = child };
        const th = std.Thread.spawn(.{}, struct {
            fn waitFn(wc: *WaitCtx) void {
                defer wc.state.gpa.destroy(wc);
                const term = wc.child.wait(wc.state.io) catch std.process.Child.Term{ .exited = 1 };
                const code: i32 = switch (term) {
                    .exited => |e| @intCast(e),
                    else => 0,
                };
                wc.state.last_exit_code.store(code, .release);
                wc.state.child_pid.store(0, .release);
                wc.state.connected.store(false, .release);
                if (code != 0) wc.state.pending_disconnect_toast.store(true, .release);
                _ = nanoui.App.onMain(wc.state, wakeUi);
            }
        }.waitFn, .{wctx}) catch {
            s.gpa.destroy(wctx);
            return;
        };
        th.detach();
    }

    fn disconnect(s: *AppState) void {
        const pid = s.child_pid.load(.acquire);
        if (pid > 0) {
            _ = c_posix.kill(pid, c_posix.SIGTERM);
        }
    }

    const obsidian_theme: ui.Theme = .{
        .dark = true,
        .background = .hex(0x0b0e14),
        .surface = .hex(0x131822),
        .surface_hover = .hex(0x1b2231),
        .text = .hex(0xf1f5f9),
        .muted = .hex(0x8b96a9),
        .border = .hex(0x232d40),
        .accent = .hex(0x3b82f6),
        .accent_hover = .hex(0x60a5fa),
        .accent_text = .white,
        .track = .hex(0x242e42),
        .knob = .white,
        .danger = .hex(0xef4444),
        .success = .hex(0x10b981),
        .warning = .hex(0xf59e0b),
        .info = .hex(0x38bdf8),
        .shadow = .{ .a = 0.38 },
        .font = "QR Sans",
        .mono_font = "QR Mono",
    };

    // ------------------------------------------------------------------
    // Minimalist Shippable UI (Low Information Density, Calm Hierarchy)
    // ------------------------------------------------------------------
    fn view(s: *AppState, c: *ui.Context) void {
        c.theme_chosen = obsidian_theme;
        const th = c.theme;

        if (s.pending_disconnect_toast.swap(false, .acq_rel)) {
            s.toaster.push(.{ .status = .warning, .title = "接続が終了しました", .message = "ホストが起動中か確認してください", .duration = 3 });
        }

        const whole = ui.div(c).column().sizeFull().bg(th.background).clip();
        defer whole.end();

        // Main calm container
        {
            const body = ui.div(c).column().sizeFull().p(24).gap(20);
            defer body.end();

            // 1. Minimal Header
            {
                const hdr = ui.div(c).row().wFull().itemsCenter();
                defer hdr.end();

                const brand = ui.div(c).row().itemsCenter().gap(8);
                {
                    defer brand.end();
                    const dot = ui.div(c).w(8).h(8).rounded(4).bg(th.accent);
                    dot.end();
                    ui.text(c, "QuickRemote", .{ .size = 15, .weight = .semibold });
                }
                ui.spacer(c);
                if (kit.iconButton(c, "arrow.clockwise", .{ .tooltip = "状態を再測定" }).clicked) {
                    s.triggerPing();
                    s.scanUsb();
                    s.refreshKeys();
                }
                if (kit.iconButton(c, "gearshape", .{ .tooltip = "設定" }).clicked) {
                    s.syncEditorFromSelected();
                    s.sheet_open = true;
                }
            }

            // 2. Clean Host Card
            {
                const p = s.currentProfile();
                const card = ui.div(c).column().wFull().p(18).rounded(14).bg(th.surface).border(th.border).gap(12);
                defer card.end();

                // Top status row (RTT + Key badge)
                {
                    const top = ui.div(c).row().wFull().itemsCenter().gap(8);
                    defer top.end();

                    const pst: PingState = @enumFromInt(s.ping_state.load(.acquire));
                    switch (pst) {
                        .checking => kit.tag(c, "測定中…", .{ .status = .neutral, .pill = true }),
                        .online => {
                            const t10 = s.ping_rtt_tenths_ms.load(.acquire);
                            kit.tag(c, c.print("ONLINE · {d}.{d} ms", .{ t10 / 10, t10 % 10 }), .{ .status = .success, .pill = true });
                        },
                        .offline => kit.tag(c, "OFFLINE", .{ .status = .danger, .pill = true }),
                    }

                    ui.spacer(c);
                    if (!s.dev_keys and s.has_client_key and s.has_server_pub) {
                        kit.tag(c, "X25519", .{ .status = .info, .pill = true });
                    } else {
                        kit.tag(c, "DEV KEY", .{ .status = .warning, .pill = true });
                    }
                }

                // Host name & address
                {
                    const info = ui.div(c).column().gap(4);
                    defer info.end();
                    ui.text(c, p.nameSlice(), .{ .size = 20, .weight = .bold, .truncate = .ellipsis });
                    const sub = if (p.use_rendezvous)
                        c.print("Rendezvous · {s}", .{p.roomSlice()})
                    else
                        c.print("{s}:{d}", .{ p.hostSlice(), p.port });
                    ui.text(c, sub, .{ .size = 12.5, .family = "ui-monospace", .color = th.muted });
                }

                // Profile switcher (calm segmented bar so primary CTA stays the single visual focal point!)
                if (s.profile_count > 1) {
                    const sw_wrap = ui.div(c).row().wFull().clip();
                    defer sw_wrap.end();
                    var names: [MAX_PROFILES][]const u8 = undefined;
                    for (0..s.profile_count) |i| names[i] = s.profiles[i].nameSlice();
                    const prev_sel = s.selected;
                    _ = kit.tabs(c, names[0..s.profile_count], &s.selected, .{ .variant = .segmented, .size = .sm });
                    if (s.selected != prev_sel) {
                        s.syncEditorFromSelected();
                        s.saveConfig();
                        s.triggerPing();
                    }
                }
            }

            // 3. Minimal Mode Controls
            {
                const ctrls = ui.div(c).column().wFull().itemsCenter().gap(14);
                defer ctrls.end();

                const prev_ch = s.chroma_idx;
                _ = kit.tabs(c, &.{ "高精細 4:4:4", "高速 4:2:0", "極限低遅延" }, &s.chroma_idx, .{ .variant = .segmented, .size = .md });
                if (s.chroma_idx != prev_ch) s.saveConfig();

                // Clean option chip bar
                const chips = ui.div(c).row().wFull().gap(6).itemsCenter();
                defer chips.end();

                if (kit.button(c, "全画面", .{
                    .variant = if (s.fullscreen) .secondary else .ghost,
                    .size = .sm,
                    .pill = true,
                    .icon = if (s.fullscreen) "checkmark" else "",
                }).clicked) {
                    s.fullscreen = !s.fullscreen;
                    s.saveConfig();
                }

                if (kit.button(c, "キャプチャ", .{
                    .variant = if (s.capture) .secondary else .ghost,
                    .size = .sm,
                    .pill = true,
                    .icon = if (s.capture) "checkmark" else "",
                }).clicked) {
                    s.capture = !s.capture;
                    s.saveConfig();
                }

                if (kit.button(c, "音声", .{
                    .variant = if (s.audio) .secondary else .ghost,
                    .size = .sm,
                    .pill = true,
                    .icon = if (s.audio) "checkmark" else "",
                }).clicked) {
                    s.audio = !s.audio;
                    s.saveConfig();
                }

                ui.spacer(c);

                const usb_label = if (s.usb_sel_len > 0) "USB · 1台" else "USB";
                if (kit.button(c, usb_label, .{
                    .variant = if (s.usb_sel_len > 0) .info else .outline,
                    .size = .sm,
                    .pill = true,
                }).clicked) {
                    s.scanUsb();
                    s.sheet_tab = 1;
                    s.sheet_open = true;
                }
            }

            ui.spacer(c);

            // 4. Primary CTA Button (full-width tactile pill!)
            {
                const is_conn = s.connected.load(.acquire);
                const cta_wrap = ui.div(c).column().wFull().itemsCenter().gap(12);
                defer cta_wrap.end();

                if (kit.button(c, if (is_conn) "接続中 · 切断する" else "接続する", .{
                    .variant = if (is_conn) .danger else .primary,
                    .size = .lg,
                    .pill = true,
                    .full_width = true,
                }).clicked) {
                    s.connectOrDisconnect();
                    if (s.window) |window| window.redraw();
                }

                // Subtle single-line shortcut legend
                const hints = ui.div(c).row().itemsCenter().gap(5);
                defer hints.end();
                kit.kbd(c, "Ctrl+Alt+G");
                ui.text(c, "捕捉", .{ .size = 11, .color = th.muted });
                ui.text(c, "·", .{ .size = 11, .color = th.muted });
                kit.kbd(c, "R");
                ui.text(c, "FPS", .{ .size = 11, .color = th.muted });
                ui.text(c, "·", .{ .size = 11, .color = th.muted });
                kit.kbd(c, "O");
                ui.text(c, "HUD", .{ .size = 11, .color = th.muted });
                ui.text(c, "·", .{ .size = 11, .color = th.muted });
                kit.kbd(c, "M");
                ui.text(c, "444", .{ .size = 11, .color = th.muted });
                ui.text(c, "·", .{ .size = 11, .color = th.muted });
                kit.kbd(c, "Q");
                ui.text(c, "終了", .{ .size = 11, .color = th.muted });
            }
        }

        // Slide-over Settings Sheet (keeps main screen whisper-clean!)
        if (kit.sheet(c, "settings", &s.sheet_open, .{ .title = "設定" })) |sh| {
            defer sh.end();
            s.settingsSheetContent(c);
        }

        s.toaster.view(c);
    }

    fn settingsSheetContent(s: *AppState, c: *ui.Context) void {
        const th = c.theme;
        _ = kit.tabs(c, &.{ "接続先", "USB", "鍵" }, &s.sheet_tab, .{ .variant = .segmented });

        const area = ui.div(c).column().wFull().grow().scrollY().gap(14).pt(6);
        defer area.end();

        if (s.sheet_tab == 0) {
            if (s.ed_loaded_for != s.selected) s.syncEditorFromSelected();
            const p = s.currentProfile();

            {
                const f = kit.field(c, "プロファイル名", .{});
                defer f.end();
                _ = ui.textField(c, &s.ed_name, .{ .placeholder = "Home Windows PC", .width = .fill });
            }
            {
                const f = kit.field(c, "ホスト IPv4", .{});
                defer f.end();
                _ = ui.textField(c, &s.ed_host, .{ .placeholder = "192.168.1.100 / 100.x.y.z", .width = .fill });
            }
            {
                const f = kit.field(c, "UDP ポート", .{});
                defer f.end();
                _ = ui.textField(c, &s.ed_port, .{ .placeholder = "47990", .width = .fill });
            }

            if (ui.toggle(c, "VPN 平文最適化 (--plaintext-vpn)", &p.plaintext_vpn)) s.saveConfig();
            if (ui.toggle(c, "VeBox 高画質スケーリング (--vpp)", &s.use_vpp)) s.saveConfig();
            if (ui.toggle(c, "暗部ハイコントラスト (--shadow-boost / Ctrl+Alt+B)", &s.shadow_boost)) s.saveConfig();
            if (ui.toggle(c, "GPU デコードブースト (--gpu-boost / 1ms台化)", &s.gpu_boost)) s.saveConfig();
            if (ui.toggle(c, "無圧縮 PCM 音声 0-ns (--audio-pcm / LAN推奨)", &s.audio_pcm)) s.saveConfig();
            if (ui.toggle(c, "カーネル超低遅延ポーリング (--busy-poll)", &s.busy_poll)) s.saveConfig();
            if (ui.toggle(c, "Rendezvous P2P (NAT越え)", &p.use_rendezvous)) s.saveConfig();

            if (p.use_rendezvous) {
                const f1 = kit.field(c, "ランデブー IP", .{});
                _ = ui.textField(c, &s.ed_rvz_host, .{ .placeholder = "例: 203.0.113.10", .width = .fill });
                f1.end();
                const f2 = kit.field(c, "ルーム ID", .{});
                _ = ui.textField(c, &s.ed_room, .{ .placeholder = "home-rtx3080", .width = .fill });
                f2.end();
            }

            const btns = ui.div(c).row().wFull().gap(8).pt(4);
            defer btns.end();
            if (kit.button(c, "保存", .{ .variant = .primary, .size = .sm }).clicked) {
                s.applyEditorToSelected();
            }
            if (s.profile_count < MAX_PROFILES) {
                if (kit.button(c, "追加", .{ .variant = .secondary, .size = .sm }).clicked) {
                    s.profiles[s.profile_count] = Profile.init("新規ホスト", "192.168.1.100", 47990, false);
                    s.selected = s.profile_count;
                    s.profile_count += 1;
                    s.syncEditorFromSelected();
                    s.saveConfig();
                }
            }
            ui.spacer(c);
            if (s.profile_count > 1) {
                if (kit.button(c, "削除", .{ .variant = .danger, .size = .sm }).clicked) {
                    for (s.selected..s.profile_count - 1) |i| s.profiles[i] = s.profiles[i + 1];
                    s.profile_count -= 1;
                    if (s.selected >= s.profile_count) s.selected = s.profile_count - 1;
                    s.syncEditorFromSelected();
                    s.saveConfig();
                }
            }
        } else if (s.sheet_tab == 1) {
            {
                const top = ui.div(c).row().wFull().itemsCenter();
                defer top.end();
                ui.text(c, "転送する USB デバイスを選択", .{ .size = 12.5, .color = th.muted });
                ui.spacer(c);
                if (kit.button(c, "再スキャン", .{ .variant = .ghost, .size = .xs }).clicked) s.scanUsb();
            }
            if (s.usb_count == 0) {
                ui.text(c, "接続中の USB デバイスが見つかりません", .{ .size = 13, .color = th.muted });
            } else {
                for (0..s.usb_count) |i| {
                    const dev = &s.usb_devs[i];
                    ui.key(c, dev.busidSlice());
                    const is_sel = std.mem.eql(u8, s.usbSelSlice(), dev.vidpidSlice());
                    var row = ui.div(c).row().wFull().p(10).rounded(10).itemsCenter().gap(8).control();
                    row = if (is_sel) row.bg(th.accent.alpha(0.16)).border(th.accent) else row.bg(th.surface).hover(th.surface_hover);
                    if (row.clicked()) {
                        if (is_sel) s.setUsbSel("") else s.setUsbSel(dev.vidpidSlice());
                        s.saveConfig();
                    }
                    defer row.end();

                    const col = ui.div(c).column().grow().gap(2);
                    {
                        defer col.end();
                        ui.text(c, dev.productSlice(), .{ .size = 13, .weight = if (is_sel) .semibold else .medium, .truncate = .ellipsis });
                        ui.text(c, c.print("{s} · {s} Mbps", .{ dev.vidpidSlice(), dev.speedSlice() }), .{ .size = 11, .family = "ui-monospace", .color = th.muted });
                    }
                    kit.tag(c, if (dev.rw_ok) "RW" else "udev", .{ .status = if (dev.rw_ok) .success else .warning, .pill = true });
                }
            }
            ui.text(c, "Win11: usbip.exe attach -r 127.0.0.1 -b 1-1", .{ .size = 11, .family = "ui-monospace", .color = th.muted });
        } else {
            {
                const status_card = ui.div(c).column().wFull().p(12).rounded(10).bg(th.surface).gap(8);
                defer status_card.end();
                const hdr = ui.div(c).row().wFull().itemsCenter();
                ui.text(c, "Noise_IK / AEGIS-256X2", .{ .size = 13, .weight = .semibold });
                ui.spacer(c);
                kit.tag(c, if (!s.dev_keys and s.has_client_key and s.has_server_pub) "本番鍵" else "開発鍵", .{
                    .status = if (!s.dev_keys and s.has_client_key and s.has_server_pub) .success else .warning,
                    .pill = true,
                });
                hdr.end();

                if (s.has_client_key) {
                    ui.text(c, c.print("Client: {s}…{s}", .{ s.client_pub_hex[0..10], s.client_pub_hex[56..64] }), .{ .size = 11.5, .family = "ui-monospace", .color = th.muted });
                }
                if (s.has_server_pub) {
                    ui.text(c, c.print("Server: {s}…{s}", .{ s.server_pub_hex[0..10], s.server_pub_hex[56..64] }), .{ .size = 11.5, .family = "ui-monospace", .color = th.muted });
                }
            }

            if (ui.toggle(c, "開発用固定鍵を使用 (--dev-keys)", &s.dev_keys)) s.saveConfig();

            if (kit.button(c, "クライアント鍵を再生成", .{ .variant = .outline, .size = .sm }).clicked) {
                s.regenerateClientKeys();
            }
        }
    }
};

fn resolveClientBin(io: std.Io, allocator: std.mem.Allocator, env_map: *const std.process.Environ.Map) ![]const u8 {
    if (env_map.get("QUICKREMOTE_CLIENT_BIN")) |p| return p;
    // Look beside our own executable first (distributable layout: bin/quickremote-gui + bin/quickremote-client)
    var self_buf: [512]u8 = undefined;
    if (std.process.executablePath(io, &self_buf)) |self_len| {
        if (std.fs.path.dirname(self_buf[0..self_len])) |dir| {
            const sib = try std.fmt.allocPrint(allocator, "{s}/quickremote-client", .{dir});
            if (std.Io.Dir.cwd().openFile(io, sib, .{})) |f| {
                f.close(io);
                return sib;
            } else |_| {}
        }
    } else |_| {}
    return "quickremote-client";
}

fn registerFcFont(
    io: std.Io,
    gpa: std.mem.Allocator,
    pattern: []const u8,
    family: []const u8,
    weight: [2]u16,
    ranges: []const [2]u21,
    order: u32,
) void {
    const res = std.process.run(gpa, io, .{
        .argv = &.{ "fc-match", "-f", "%{file}", pattern },
    }) catch return;
    defer gpa.free(res.stdout);
    defer gpa.free(res.stderr);
    const path = std.mem.trim(u8, res.stdout, " \t\r\n");
    if (path.len == 0) return;

    const file = std.Io.Dir.cwd().openFile(io, path, .{}) catch return;
    defer file.close(io);
    const stat = file.stat(io) catch return;
    if (stat.size == 0 or stat.size > 32 * 1024 * 1024) return;
    const bytes = gpa.alloc(u8, @intCast(stat.size)) catch return;
    defer gpa.free(bytes);
    _ = file.readPositionalAll(io, bytes, 0) catch return;

    ui.registerFontFace(gpa, .{
        .family = family,
        .bytes = bytes,
        .weight = weight,
        .ranges = ranges,
        .order = order,
    }) catch {};
}

fn loadSystemFonts(io: std.Io, gpa: std.mem.Allocator) void {
    const latin_ranges = [_][2]u21{ .{ 0x0020, 0x024F }, .{ 0x2000, 0x27BF } };
    // Crisp Japanese + fallback TrueType faces (Regular & Bold)
    registerFcFont(io, gpa, "HackGen35 Console NF:style=Regular", "QR Sans", .{ 100, 550 }, &.{}, 1);
    registerFcFont(io, gpa, "HackGen35 Console NF:style=Bold", "QR Sans", .{ 551, 900 }, &.{}, 1);
    registerFcFont(io, gpa, "IPAPGothic", "QR Sans", .{ 100, 900 }, &.{}, 0);
    // Crisp proportional Latin sans on top for English labels & numbers
    registerFcFont(io, gpa, "DejaVu Sans:style=Book", "QR Sans", .{ 100, 550 }, &latin_ranges, 2);
    registerFcFont(io, gpa, "DejaVu Sans:style=Bold", "QR Sans", .{ 551, 900 }, &latin_ranges, 2);
    // Crisp monospace for IP / port / X25519 fingerprints
    registerFcFont(io, gpa, "DejaVu Sans Mono:style=Book", "QR Mono", .{ 100, 550 }, &latin_ranges, 2);
    registerFcFont(io, gpa, "HackGen35 Console NF:style=Regular", "QR Mono", .{ 100, 900 }, &.{}, 1);
}

pub fn main(init: std.process.Init) !void {
    const gpa = std.heap.c_allocator;
    const home = init.environ_map.get("HOME") orelse "/tmp";
    const client_bin = try resolveClientBin(init.io, gpa, init.environ_map);
    loadSystemFonts(init.io, gpa);

    const app = try nanoui.App.create(init, .{ .name = "QuickRemote" });
    defer app.destroy();

    var state = AppState.init(init.io, gpa, home, client_bin);
    defer state.deinit();
    state.triggerPing();

    state.window = try app.newWindow(.{
        .title = "QuickRemote",
        .width = 436,
        .height = 490,
        .theme = AppState.obsidian_theme,
        .content = .{ .view = .init(&state, AppState.view) },
    });
    try app.run();
}
