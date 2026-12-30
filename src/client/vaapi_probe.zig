const std = @import("std");
const c = @import("c_vaapi");

fn fourccStr(fourcc: u32) [4]u8 {
    return .{
        @truncate(fourcc & 0xFF),
        @truncate((fourcc >> 8) & 0xFF),
        @truncate((fourcc >> 16) & 0xFF),
        @truncate((fourcc >> 24) & 0xFF),
    };
}

fn checkVa(status: c.VAStatus, label: []const u8) !void {
    if (status != c.VA_STATUS_SUCCESS) {
        std.debug.print("  [FAIL] {s}: VAStatus={d} ({s})\n", .{ label, status, std.mem.span(c.vaErrorStr(status)) });
        return error.VaApiFailed;
    }
}

fn probeSurfaceExport(
    dpy: c.VADisplay,
    label: []const u8,
    rt_format: c_uint,
    pixel_fourcc: ?u32,
    w: c_uint,
    h: c_uint,
) void {
    var attrib_buf: [2]c.VASurfaceAttrib = undefined;
    var num_attribs: c_uint = 0;

    if (pixel_fourcc) |fcc| {
        attrib_buf[num_attribs] = .{
            .type = c.VASurfaceAttribPixelFormat,
            .flags = c.VA_SURFACE_ATTRIB_SETTABLE,
            .value = .{
                .type = c.VAGenericValueTypeInteger,
                .value = .{ .i = @bitCast(fcc) },
            },
        };
        num_attribs += 1;
    }

    var surf: c.VASurfaceID = c.VA_INVALID_SURFACE;
    const st = c.vaCreateSurfaces(
        dpy,
        rt_format,
        w,
        h,
        &surf,
        1,
        if (num_attribs > 0) &attrib_buf else null,
        num_attribs,
    );
    if (st != c.VA_STATUS_SUCCESS) {
        std.debug.print("  [UNSUPPORTED] {s}: vaCreateSurfaces failed ({s})\n", .{ label, std.mem.span(c.vaErrorStr(st)) });
        return;
    }
    defer _ = c.vaDestroySurfaces(dpy, &surf, 1);

    var desc: c.VADRMPRIMESurfaceDescriptor = std.mem.zeroes(c.VADRMPRIMESurfaceDescriptor);
    const est = c.vaExportSurfaceHandle(
        dpy,
        surf,
        c.VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2,
        c.VA_EXPORT_SURFACE_READ_ONLY | c.VA_EXPORT_SURFACE_SEPARATE_LAYERS,
        &desc,
    );
    if (est != c.VA_STATUS_SUCCESS) {
        std.debug.print("  [FAIL] {s}: vaExportSurfaceHandle failed ({s})\n", .{ label, std.mem.span(c.vaErrorStr(est)) });
        return;
    }
    defer {
        for (0..desc.num_objects) |oi| {
            _ = c.close(desc.objects[oi].fd);
        }
    }

    const fcc_str = fourccStr(desc.fourcc);
    const mod: u64 = if (desc.num_objects > 0) desc.objects[0].drm_format_modifier else 0;
    const pitch0: u32 = if (desc.num_layers > 0) desc.layers[0].pitch[0] else 0;
    std.debug.print("  [OK] {s:<24} {d}x{d} -> DMA-BUF fourcc='{s}' (0x{x:0>8}) layers={d} objs={d} pitch0={d} mod=0x{x:0>16}\n", .{
        label,
        desc.width,
        desc.height,
        fcc_str,
        desc.fourcc,
        desc.num_layers,
        desc.num_objects,
        pitch0,
        mod,
    });
}

fn benchVppScale(
    io: std.Io,
    dpy: c.VADisplay,
    label: []const u8,
    src_rt_fmt: c_uint,
    src_fourcc: u32,
    dst_fourcc: u32,
    src_w: c_uint,
    src_h: c_uint,
    dst_w: c_uint,
    dst_h: c_uint,
) void {
    var cfg: c.VAConfigID = c.VA_INVALID_ID;
    if (c.vaCreateConfig(dpy, c.VAProfileNone, c.VAEntrypointVideoProc, null, 0, &cfg) != c.VA_STATUS_SUCCESS) {
        std.debug.print("  [FAIL] {s}: vaCreateConfig(VideoProc) failed\n", .{label});
        return;
    }
    defer _ = c.vaDestroyConfig(dpy, cfg);

    var src_attr: c.VASurfaceAttrib = .{
        .type = c.VASurfaceAttribPixelFormat,
        .flags = c.VA_SURFACE_ATTRIB_SETTABLE,
        .value = .{ .type = c.VAGenericValueTypeInteger, .value = .{ .i = @bitCast(src_fourcc) } },
    };
    var dst_attr: c.VASurfaceAttrib = .{
        .type = c.VASurfaceAttribPixelFormat,
        .flags = c.VA_SURFACE_ATTRIB_SETTABLE,
        .value = .{ .type = c.VAGenericValueTypeInteger, .value = .{ .i = @bitCast(dst_fourcc) } },
    };

    var src_surf: c.VASurfaceID = c.VA_INVALID_SURFACE;
    var dst_surf: c.VASurfaceID = c.VA_INVALID_SURFACE;
    if (c.vaCreateSurfaces(dpy, src_rt_fmt, src_w, src_h, &src_surf, 1, &src_attr, 1) != c.VA_STATUS_SUCCESS) {
        std.debug.print("  [FAIL] {s}: create src surface failed\n", .{label});
        return;
    }
    defer _ = c.vaDestroySurfaces(dpy, &src_surf, 1);

    if (c.vaCreateSurfaces(dpy, c.VA_RT_FORMAT_RGB32, dst_w, dst_h, &dst_surf, 1, &dst_attr, 1) != c.VA_STATUS_SUCCESS) {
        std.debug.print("  [FAIL] {s}: create dst surface failed\n", .{label});
        return;
    }
    defer _ = c.vaDestroySurfaces(dpy, &dst_surf, 1);

    var ctx: c.VAContextID = c.VA_INVALID_ID;
    if (c.vaCreateContext(dpy, cfg, @intCast(dst_w), @intCast(dst_h), c.VA_PROGRESSIVE, &dst_surf, 1, &ctx) != c.VA_STATUS_SUCCESS) {
        std.debug.print("  [FAIL] {s}: vaCreateContext(VideoProc) failed\n", .{label});
        return;
    }
    defer _ = c.vaDestroyContext(dpy, ctx);

    var src_rect: c.VARectangle = .{ .x = 0, .y = 0, .width = @intCast(src_w), .height = @intCast(src_h) };
    var dst_rect: c.VARectangle = .{ .x = 0, .y = 0, .width = @intCast(dst_w), .height = @intCast(dst_h) };

    // Warmup + 120-frame benchmark (VeBox/SFC fixed-function hardware)
    const warmup: usize = 10;
    const iters: usize = 120;
    var t_start: std.Io.Timestamp = undefined;

    for (0..warmup + iters) |i| {
        if (i == warmup) t_start = std.Io.Clock.awake.now(io);

        var pparam: c.VAProcPipelineParameterBuffer = std.mem.zeroes(c.VAProcPipelineParameterBuffer);
        pparam.surface = src_surf;
        pparam.surface_region = &src_rect;
        pparam.output_region = &dst_rect;
        pparam.filter_flags = c.VA_FILTER_SCALING_HQ;
        pparam.surface_color_standard = c.VAProcColorStandardBT709;
        pparam.output_color_standard = c.VAProcColorStandardBT709;

        var buf_id: c.VABufferID = c.VA_INVALID_ID;
        if (c.vaCreateBuffer(dpy, ctx, c.VAProcPipelineParameterBufferType, @sizeOf(c.VAProcPipelineParameterBuffer), 1, &pparam, &buf_id) != c.VA_STATUS_SUCCESS) {
            std.debug.print("  [FAIL] {s}: vaCreateBuffer failed\n", .{label});
            return;
        }

        const s1 = c.vaBeginPicture(dpy, ctx, dst_surf);
        const s2 = c.vaRenderPicture(dpy, ctx, &buf_id, 1);
        const s3 = c.vaEndPicture(dpy, ctx);
        const s4 = c.vaSyncSurface(dpy, dst_surf);
        _ = c.vaDestroyBuffer(dpy, buf_id);

        if (s1 != c.VA_STATUS_SUCCESS or s2 != c.VA_STATUS_SUCCESS or s3 != c.VA_STATUS_SUCCESS or s4 != c.VA_STATUS_SUCCESS) {
            std.debug.print("  [FAIL] {s}: VPP pipeline error ({d},{d},{d},{d})\n", .{ label, s1, s2, s3, s4 });
            return;
        }
    }

    const elapsed_ns: f64 = @floatFromInt(t_start.durationTo(std.Io.Clock.awake.now(io)).toNanoseconds());
    const us_per_frame = elapsed_ns / @as(f64, @floatFromInt(iters)) / 1000.0;
    std.debug.print("  [OK] {s:<38} {d:.1} us/frame ({d:.0} fps capacity, fixed-function VeBox/SFC)\n", .{
        label,
        us_per_frame,
        1_000_000.0 / us_per_frame,
    });
}

pub fn main(init: std.process.Init) !void {
    const io = init.io;

    std.debug.print("\n=== QuickRemote Phase 0 Arc 130V VA-API / VeBox(SFC) / DMA-BUF Probe ===\n\n", .{});

    const drm_fd = c.open("/dev/dri/renderD128", c.O_RDWR);
    if (drm_fd < 0) {
        std.debug.print("[ERROR] Cannot open /dev/dri/renderD128\n", .{});
        return error.DrmOpenFailed;
    }
    defer _ = c.close(drm_fd);

    const dpy = c.vaGetDisplayDRM(drm_fd);
    if (dpy == null) return error.VaGetDisplayFailed;

    var major: c_int = 0;
    var minor: c_int = 0;
    try checkVa(c.vaInitialize(dpy, &major, &minor), "vaInitialize");
    defer _ = c.vaTerminate(dpy);

    std.debug.print("VA-API initialized: {d}.{d}, vendor=\"{s}\"\n\n", .{
        major,
        minor,
        std.mem.span(c.vaQueryVendorString(dpy)),
    });

    std.debug.print("--- 1. Zero-Copy DMA-BUF Export Probe (1680x1050 & 1920x1200) ---\n", .{});
    probeSurfaceExport(dpy, "4:2:0 8-bit (NV12)", c.VA_RT_FORMAT_YUV420, c.VA_FOURCC_NV12, 1680, 1050);
    probeSurfaceExport(dpy, "4:2:0 10-bit (P010)", c.VA_RT_FORMAT_YUV420_10, c.VA_FOURCC_P010, 1680, 1050);
    probeSurfaceExport(dpy, "4:4:4 8-bit (XYUV)", c.VA_RT_FORMAT_YUV444, c.VA_FOURCC_XYUV, 1680, 1050);
    probeSurfaceExport(dpy, "4:4:4 8-bit (AYUV)", c.VA_RT_FORMAT_YUV444, c.VA_FOURCC_AYUV, 1680, 1050);
    probeSurfaceExport(dpy, "4:4:4 10-bit (Y410)", c.VA_RT_FORMAT_YUV444_10, c.VA_FOURCC_Y410, 1680, 1050);
    probeSurfaceExport(dpy, "RGB 8-bit (BGRX/XRGB)", c.VA_RT_FORMAT_RGB32, c.VA_FOURCC_BGRX, 1920, 1200);
    probeSurfaceExport(dpy, "RGB 10-bit (X2R10G10B10)", c.VA_RT_FORMAT_RGB32_10, c.VA_FOURCC_X2R10G10B10, 1920, 1200);

    std.debug.print("\n--- 2. VeBox / SFC Fixed-Function Scale+CSC (1680x1050 -> 1920x1200 HQ) ---\n", .{});
    benchVppScale(io, dpy, "NV12 1680x1050 -> XRGB8888 1920x1200", c.VA_RT_FORMAT_YUV420, c.VA_FOURCC_NV12, c.VA_FOURCC_BGRX, 1680, 1050, 1920, 1200);
    benchVppScale(io, dpy, "P010 1680x1050 -> XRGB8888 1920x1200", c.VA_RT_FORMAT_YUV420_10, c.VA_FOURCC_P010, c.VA_FOURCC_BGRX, 1680, 1050, 1920, 1200);
    benchVppScale(io, dpy, "XYUV 1680x1050 -> XRGB8888 1920x1200", c.VA_RT_FORMAT_YUV444, c.VA_FOURCC_XYUV, c.VA_FOURCC_BGRX, 1680, 1050, 1920, 1200);

    std.debug.print("\n--- 3. Wayland (niri) Zero-Copy DMA-BUF Import Probe ---\n", .{});
    probeWaylandDmabuf(dpy);
}

const WlState = struct {
    compositor: ?*c.wl_compositor = null,
    dmabuf: ?*c.zwp_linux_dmabuf_v1 = null,
    viewporter: ?*c.wp_viewporter = null,
    xdg_wm_base: ?*c.xdg_wm_base = null,
    shortcuts_inhibit: ?*c.zwp_keyboard_shortcuts_inhibit_manager_v1 = null,
    rel_pointer: ?*c.zwp_relative_pointer_manager_v1 = null,
    ptr_constraints: ?*c.zwp_pointer_constraints_v1 = null,
    presentation: ?*c.wp_presentation = null,
    has_nv12: bool = false,
    has_p010: bool = false,
    has_xyuv: bool = false,
    has_xrgb: bool = false,
    has_xr30: bool = false,
};

fn onRegistryGlobal(
    data: ?*anyopaque,
    registry: ?*c.wl_registry,
    name: u32,
    iface_c: [*c]const u8,
    version: u32,
) callconv(.c) void {
    const st: *WlState = @ptrCast(@alignCast(data.?));
    const iface = std.mem.span(iface_c);
    if (std.mem.eql(u8, iface, "wl_compositor")) {
        st.compositor = @ptrCast(c.wl_registry_bind(registry, name, &c.wl_compositor_interface, @min(version, 5)));
    } else if (std.mem.eql(u8, iface, "zwp_linux_dmabuf_v1")) {
        st.dmabuf = @ptrCast(c.wl_registry_bind(registry, name, &c.zwp_linux_dmabuf_v1_interface, @min(version, 4)));
    } else if (std.mem.eql(u8, iface, "wp_viewporter")) {
        st.viewporter = @ptrCast(c.wl_registry_bind(registry, name, &c.wp_viewporter_interface, 1));
    } else if (std.mem.eql(u8, iface, "xdg_wm_base")) {
        st.xdg_wm_base = @ptrCast(c.wl_registry_bind(registry, name, &c.xdg_wm_base_interface, @min(version, 5)));
    } else if (std.mem.eql(u8, iface, "zwp_keyboard_shortcuts_inhibit_manager_v1")) {
        st.shortcuts_inhibit = @ptrCast(c.wl_registry_bind(registry, name, &c.zwp_keyboard_shortcuts_inhibit_manager_v1_interface, 1));
    } else if (std.mem.eql(u8, iface, "zwp_relative_pointer_manager_v1")) {
        st.rel_pointer = @ptrCast(c.wl_registry_bind(registry, name, &c.zwp_relative_pointer_manager_v1_interface, 1));
    } else if (std.mem.eql(u8, iface, "zwp_pointer_constraints_v1")) {
        st.ptr_constraints = @ptrCast(c.wl_registry_bind(registry, name, &c.zwp_pointer_constraints_v1_interface, 1));
    } else if (std.mem.eql(u8, iface, "wp_presentation")) {
        st.presentation = @ptrCast(c.wl_registry_bind(registry, name, &c.wp_presentation_interface, 1));
    }
}

fn onRegistryRemove(_: ?*anyopaque, _: ?*c.wl_registry, _: u32) callconv(.c) void {}

fn onDmabufFormat(_: ?*anyopaque, _: ?*c.zwp_linux_dmabuf_v1, _: u32) callconv(.c) void {}

fn onDmabufModifier(
    data: ?*anyopaque,
    _: ?*c.zwp_linux_dmabuf_v1,
    format: u32,
    _: u32,
    _: u32,
) callconv(.c) void {
    const st: *WlState = @ptrCast(@alignCast(data.?));
    if (format == c.DRM_FORMAT_NV12) st.has_nv12 = true;
    if (format == c.DRM_FORMAT_P010) st.has_p010 = true;
    if (format == c.DRM_FORMAT_XYUV8888) st.has_xyuv = true;
    if (format == c.DRM_FORMAT_XRGB8888) st.has_xrgb = true;
    if (format == c.DRM_FORMAT_XRGB2101010) st.has_xr30 = true;
}

const ImportResult = struct {
    done: bool = false,
    ok: bool = false,
    buf: ?*c.wl_buffer = null,
};

fn onParamsCreated(data: ?*anyopaque, _: ?*c.zwp_linux_buffer_params_v1, buf: ?*c.wl_buffer) callconv(.c) void {
    const r: *ImportResult = @ptrCast(@alignCast(data.?));
    r.done = true;
    r.ok = true;
    r.buf = buf;
}

fn onParamsFailed(data: ?*anyopaque, _: ?*c.zwp_linux_buffer_params_v1) callconv(.c) void {
    const r: *ImportResult = @ptrCast(@alignCast(data.?));
    r.done = true;
    r.ok = false;
}

fn testDmabufImport(
    wl_dpy: *c.wl_display,
    dmabuf: *c.zwp_linux_dmabuf_v1,
    va_dpy: c.VADisplay,
    label: []const u8,
    rt_format: c_uint,
    va_fourcc: u32,
    drm_format: u32,
    w: c_uint,
    h: c_uint,
) void {
    var attr: c.VASurfaceAttrib = .{
        .type = c.VASurfaceAttribPixelFormat,
        .flags = c.VA_SURFACE_ATTRIB_SETTABLE,
        .value = .{ .type = c.VAGenericValueTypeInteger, .value = .{ .i = @bitCast(va_fourcc) } },
    };
    var surf: c.VASurfaceID = c.VA_INVALID_SURFACE;
    if (c.vaCreateSurfaces(va_dpy, rt_format, w, h, &surf, 1, &attr, 1) != c.VA_STATUS_SUCCESS) {
        std.debug.print("  [SKIP] {s}: vaCreateSurfaces failed\n", .{label});
        return;
    }
    defer _ = c.vaDestroySurfaces(va_dpy, &surf, 1);

    var desc: c.VADRMPRIMESurfaceDescriptor = std.mem.zeroes(c.VADRMPRIMESurfaceDescriptor);
    if (c.vaExportSurfaceHandle(
        va_dpy,
        surf,
        c.VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2,
        c.VA_EXPORT_SURFACE_READ_ONLY | c.VA_EXPORT_SURFACE_COMPOSED_LAYERS,
        &desc,
    ) != c.VA_STATUS_SUCCESS) {
        std.debug.print("  [FAIL] {s}: vaExportSurfaceHandle(COMPOSED) failed\n", .{label});
        return;
    }
    defer {
        for (0..desc.num_objects) |oi| _ = c.close(desc.objects[oi].fd);
    }

    const params = c.zwp_linux_dmabuf_v1_create_params(dmabuf) orelse return;
    defer c.zwp_linux_buffer_params_v1_destroy(params);

    const layer = desc.layers[0];
    for (0..layer.num_planes) |pi| {
        const obj = desc.objects[layer.object_index[pi]];
        const mod = obj.drm_format_modifier;
        c.zwp_linux_buffer_params_v1_add(
            params,
            obj.fd,
            @intCast(pi),
            layer.offset[pi],
            layer.pitch[pi],
            @truncate(mod >> 32),
            @truncate(mod & 0xFFFF_FFFF),
        );
    }

    var res: ImportResult = .{};
    const params_listener: c.zwp_linux_buffer_params_v1_listener = .{
        .created = onParamsCreated,
        .failed = onParamsFailed,
    };
    _ = c.zwp_linux_buffer_params_v1_add_listener(params, &params_listener, &res);
    c.zwp_linux_buffer_params_v1_create(params, @intCast(w), @intCast(h), drm_format, 0);
    _ = c.wl_display_roundtrip(wl_dpy);

    if (res.ok) {
        std.debug.print("  [OK] niri accepted zero-copy wl_buffer: {s:<26} ({d}x{d}, planes={d}, mod=0x{x:0>16})\n", .{
            label,
            w,
            h,
            layer.num_planes,
            desc.objects[0].drm_format_modifier,
        });
        if (res.buf) |b| c.wl_buffer_destroy(b);
    } else {
        std.debug.print("  [REJECTED] niri rejected wl_buffer: {s:<26} (mod=0x{x:0>16})\n", .{
            label,
            desc.objects[0].drm_format_modifier,
        });
    }
}

fn probeWaylandDmabuf(va_dpy: c.VADisplay) void {
    const wl_dpy = c.wl_display_connect(null) orelse {
        std.debug.print("  [WARN] Could not connect to Wayland display\n\n", .{});
        return;
    };
    defer c.wl_display_disconnect(wl_dpy);

    var st: WlState = .{};
    const reg = c.wl_display_get_registry(wl_dpy) orelse return;
    defer c.wl_registry_destroy(reg);

    const reg_listener: c.wl_registry_listener = .{
        .global = onRegistryGlobal,
        .global_remove = onRegistryRemove,
    };
    _ = c.wl_registry_add_listener(reg, &reg_listener, &st);
    _ = c.wl_display_roundtrip(wl_dpy);

    std.debug.print("  Bound globals: dmabuf={} viewporter={} xdg={} shortcuts_inhibit={} rel_ptr={} ptr_lock={} presentation={}\n", .{
        st.dmabuf != null,
        st.viewporter != null,
        st.xdg_wm_base != null,
        st.shortcuts_inhibit != null,
        st.rel_pointer != null,
        st.ptr_constraints != null,
        st.presentation != null,
    });

    const dmabuf = st.dmabuf orelse return;
    const dmabuf_listener: c.zwp_linux_dmabuf_v1_listener = .{
        .format = onDmabufFormat,
        .modifier = onDmabufModifier,
    };
    _ = c.zwp_linux_dmabuf_v1_add_listener(dmabuf, &dmabuf_listener, &st);
    _ = c.wl_display_roundtrip(wl_dpy);

    testDmabufImport(wl_dpy, dmabuf, va_dpy, "NV12 (4:2:0 8-bit)", c.VA_RT_FORMAT_YUV420, c.VA_FOURCC_NV12, c.DRM_FORMAT_NV12, 1680, 1050);
    testDmabufImport(wl_dpy, dmabuf, va_dpy, "P010 (4:2:0 10-bit)", c.VA_RT_FORMAT_YUV420_10, c.VA_FOURCC_P010, c.DRM_FORMAT_P010, 1680, 1050);
    testDmabufImport(wl_dpy, dmabuf, va_dpy, "XYUV8888 (4:4:4 8-bit)", c.VA_RT_FORMAT_YUV444, c.VA_FOURCC_XYUV, c.DRM_FORMAT_XYUV8888, 1680, 1050);
    testDmabufImport(wl_dpy, dmabuf, va_dpy, "XRGB8888 (VeBox out)", c.VA_RT_FORMAT_RGB32, c.VA_FOURCC_BGRX, c.DRM_FORMAT_XRGB8888, 1920, 1200);
    testDmabufImport(wl_dpy, dmabuf, va_dpy, "XRGB2101010 (10b out)", c.VA_RT_FORMAT_RGB32_10, c.VA_FOURCC_X2R10G10B10, c.DRM_FORMAT_XRGB2101010, 1920, 1200);
    std.debug.print("\n", .{});
}
