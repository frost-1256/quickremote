const std = @import("std");

pub fn build(b: *std.Build) void {
    const target = b.standardTargetOptions(.{});
    const optimize = b.standardOptimizeOption(.{});

    // Shared protocol / zero-alloc / crypto / GFNI FEC module (OS-agnostic)
    const proto_mod = b.addModule("proto", .{
        .root_source_file = b.path("src/proto/root.zig"),
        .target = target,
        .optimize = optimize,
    });

    // Benchmark executable (crypto, GFNI Reed-Solomon FEC, wire, SPSC ring)
    const bench_exe = b.addExecutable(.{
        .name = "quickremote-bench",
        .root_module = b.createModule(.{
            .root_source_file = b.path("src/bench/main.zig"),
            .target = target,
            .optimize = optimize,
            .imports = &.{
                .{ .name = "proto", .module = proto_mod },
            },
        }),
    });
    b.installArtifact(bench_exe);

    const run_bench = b.addRunArtifact(bench_exe);
    run_bench.addPassthruArgs();
    const bench_step = b.step("bench", "Run protocol, crypto, and GFNI FEC benchmarks");
    bench_step.dependOn(&run_bench.step);

    // Phase 0 Linux hardware probe: VA-API (4:2:0 & 4:4:4) + VeBox/SFC + DMA-BUF -> Wayland (niri)
    if (target.result.os.tag == .linux) {
        const c_vaapi = b.addTranslateC(.{
            .root_source_file = b.path("src/client/c_vaapi.h"),
            .target = target,
            .optimize = optimize,
            .link_libc = true,
        });
        c_vaapi.linkSystemLibrary("va", .{});
        c_vaapi.linkSystemLibrary("va-drm", .{});
        c_vaapi.linkSystemLibrary("drm", .{});
        c_vaapi.linkSystemLibrary("wayland-client", .{});

        const probe_mod = b.createModule(.{
            .root_source_file = b.path("src/client/vaapi_probe.zig"),
            .target = target,
            .optimize = optimize,
            .link_libc = true,
            .imports = &.{
                .{ .name = "c_vaapi", .module = c_vaapi.createModule() },
            },
        });
        probe_mod.linkSystemLibrary("va", .{});
        probe_mod.linkSystemLibrary("va-drm", .{});
        probe_mod.linkSystemLibrary("drm", .{});
        probe_mod.linkSystemLibrary("wayland-client", .{});

        const wl_proto_dir = b.graph.environ_map.get("WAYLAND_PROTOCOLS_DIR") orelse
            "/usr/share/wayland-protocols";
        const wl_protocols = [_]struct { xml: []const u8, name: []const u8 }{
            .{ .xml = "stable/xdg-shell/xdg-shell.xml", .name = "xdg-shell" },
            .{ .xml = "stable/linux-dmabuf/linux-dmabuf-v1.xml", .name = "linux-dmabuf-v1" },
            .{ .xml = "stable/viewporter/viewporter.xml", .name = "viewporter" },
            .{ .xml = "stable/presentation-time/presentation-time.xml", .name = "presentation-time" },
            .{ .xml = "unstable/keyboard-shortcuts-inhibit/keyboard-shortcuts-inhibit-unstable-v1.xml", .name = "keyboard-shortcuts-inhibit-unstable-v1" },
            .{ .xml = "unstable/relative-pointer/relative-pointer-unstable-v1.xml", .name = "relative-pointer-unstable-v1" },
            .{ .xml = "unstable/pointer-constraints/pointer-constraints-unstable-v1.xml", .name = "pointer-constraints-unstable-v1" },
            .{ .xml = "staging/tearing-control/tearing-control-v1.xml", .name = "tearing-control-v1" },
            .{ .xml = "staging/linux-drm-syncobj/linux-drm-syncobj-v1.xml", .name = "linux-drm-syncobj-v1" },
        };
        for (wl_protocols) |wp| {
            const xml_path = b.fmt("{s}/{s}", .{ wl_proto_dir, wp.xml });
            const gen_h = b.addSystemCommand(&.{ "wayland-scanner", "client-header", xml_path });
            const h_file = gen_h.addOutputFileArg(b.fmt("{s}-client-protocol.h", .{wp.name}));

            const gen_c = b.addSystemCommand(&.{ "wayland-scanner", "private-code", xml_path });
            const c_file = gen_c.addOutputFileArg(b.fmt("{s}-protocol.c", .{wp.name}));

            c_vaapi.addIncludePath(h_file.dirname());
            c_vaapi.step.dependOn(&gen_h.step);
            probe_mod.addIncludePath(h_file.dirname());
            probe_mod.addCSourceFile(.{ .file = c_file, .flags = &.{} });
        }

        const probe_exe = b.addExecutable(.{
            .name = "quickremote-vaapi-probe",
            .root_module = probe_mod,
        });
        b.installArtifact(probe_exe);

        const run_probe = b.addRunArtifact(probe_exe);
        run_probe.addPassthruArgs();
        const probe_step = b.step("vaapi-probe", "Run Linux VA-API / VeBox(SFC) / DMA-BUF hardware probe");
        probe_step.dependOn(&run_probe.step);

        // QuickRemote NixOS / Arc 130V Client executable (FFmpeg-less VA-API + Wayland Direct Scanout)
        const c_client = b.addTranslateC(.{
            .root_source_file = b.path("src/client/c_client.h"),
            .target = target,
            .optimize = optimize,
            .link_libc = true,
        });
        c_client.linkSystemLibrary("va", .{});

        const client_mod = b.createModule(.{
            .root_source_file = b.path("src/client/main.zig"),
            .target = target,
            .optimize = optimize,
            .link_libc = true,
            .imports = &.{
                .{ .name = "proto", .module = proto_mod },
                .{ .name = "c_client", .module = c_client.createModule() },
            },
        });
        client_mod.addIncludePath(b.path("src/client"));
        client_mod.addCSourceFile(.{
            .file = b.path("src/client/va_hevc_dec.c"),
            .flags = &.{ "-O3", "-Wall", "-Wextra", "-Wno-unused-parameter" },
        });
        client_mod.addCSourceFile(.{
            .file = b.path("src/client/wl_presenter.c"),
            .flags = &.{ "-O3", "-Wall", "-Wextra", "-Wno-unused-parameter" },
        });
        client_mod.addCSourceFile(.{
            .file = b.path("src/client/drm_presenter.c"),
            .flags = &.{ "-O3", "-Wall", "-Wextra", "-Wno-unused-parameter" },
        });
        client_mod.addCSourceFile(.{
            .file = b.path("src/client/usb_usbfs.c"),
            .flags = &.{ "-O3", "-Wall", "-Wextra", "-Wno-unused-parameter" },
        });
        client_mod.addCSourceFile(.{
            .file = b.path("src/client/pw_audio.c"),
            .flags = &.{ "-O3", "-Wall", "-Wextra", "-Wno-unused-parameter" },
        });
        client_mod.linkSystemLibrary("va", .{});
        client_mod.linkSystemLibrary("va-drm", .{});
        client_mod.linkSystemLibrary("drm", .{});
        client_mod.linkSystemLibrary("wayland-client", .{});
        client_mod.linkSystemLibrary("seat", .{});
        client_mod.linkSystemLibrary("input", .{});
        client_mod.linkSystemLibrary("pipewire-0.3", .{});
        client_mod.linkSystemLibrary("opus", .{});

        for (wl_protocols) |wp| {
            const xml_path = b.fmt("{s}/{s}", .{ wl_proto_dir, wp.xml });
            const gen_h = b.addSystemCommand(&.{ "wayland-scanner", "client-header", xml_path });
            const h_file = gen_h.addOutputFileArg(b.fmt("{s}-client-protocol.h", .{wp.name}));

            const gen_c = b.addSystemCommand(&.{ "wayland-scanner", "private-code", xml_path });
            const c_file = gen_c.addOutputFileArg(b.fmt("{s}-protocol.c", .{wp.name}));

            client_mod.addIncludePath(h_file.dirname());
            client_mod.addCSourceFile(.{ .file = c_file, .flags = &.{} });
        }

        const client_exe = b.addExecutable(.{
            .name = "quickremote-client",
            .root_module = client_mod,
        });
        if (optimize != .debug) client_exe.root_module.strip = true;
        const install_client = b.addInstallArtifact(client_exe, .{});
        const client_step = b.step("client", "Build Linux Wayland/VA-API client (quickremote-client)");
        client_step.dependOn(&install_client.step);

        // Optional Zero-Alloc UDP Hole-Punching Rendezvous server (quickremote-rendezvous)
        const c_rvz = b.addTranslateC(.{
            .root_source_file = b.path("src/rendezvous/c_rvz.h"),
            .target = target,
            .optimize = optimize,
            .link_libc = true,
        });
        const rvz_mod = b.createModule(.{
            .root_source_file = b.path("src/rendezvous/main.zig"),
            .target = target,
            .optimize = optimize,
            .link_libc = true,
            .imports = &.{
                .{ .name = "proto", .module = proto_mod },
                .{ .name = "c_rvz", .module = c_rvz.createModule() },
            },
        });
        const rvz_exe = b.addExecutable(.{
            .name = "quickremote-rendezvous",
            .root_module = rvz_mod,
        });
        const install_rvz = b.addInstallArtifact(rvz_exe, .{});
        const rvz_step = b.step("rendezvous", "Build optional UDP hole-punching rendezvous server");
        rvz_step.dependOn(&install_rvz.step);

        // Zig-native minimalist GUI Control Center powered by justrach/nanoui (single binary, 0% idle CPU)
        const nanoui_dep = b.dependency("nanoui", .{
            .target = target,
            .optimize = optimize,
        });
        const gui_mod = b.createModule(.{
            .root_source_file = b.path("src/gui/main.zig"),
            .target = target,
            .optimize = optimize,
            .link_libc = true,
            .imports = &.{
                .{ .name = "nanoui", .module = nanoui_dep.module("nanoui") },
                .{ .name = "proto", .module = proto_mod },
            },
        });
        const gui_exe = b.addExecutable(.{
            .name = "quickremote-gui",
            .root_module = gui_mod,
        });
        if (optimize != .debug) gui_exe.root_module.strip = true;
        const install_gui = b.addInstallArtifact(gui_exe, .{});
        const gui_step = b.step("gui", "Build Zig-native nanoui Control Center (quickremote-gui)");
        gui_step.dependOn(&install_gui.step);
    }

    // Unit tests for proto module
    const proto_tests = b.addTest(.{
        .root_module = proto_mod,
    });
    const run_proto_tests = b.addRunArtifact(proto_tests);
    const test_step = b.step("test", "Run unit tests");
    test_step.dependOn(&run_proto_tests.step);

    // Windows 10/11 NVIDIA NVENC Host executable (cross-compiled from Linux; -Dserver-cpu=x86_64_v3|znver3|baseline)
    const server_cpu_opt = b.option([]const u8, "server-cpu", "Target x86_64 CPU model for Windows host (default: x86_64_v3; e.g. znver3, znver4, alderlake)") orelse "x86_64_v3";
    const win_cpu_model: std.Target.Query.CpuModel = if (std.mem.eql(u8, server_cpu_opt, "znver3"))
        .{ .explicit = &std.Target.x86.cpu.znver3 }
    else if (std.mem.eql(u8, server_cpu_opt, "znver4"))
        .{ .explicit = &std.Target.x86.cpu.znver4 }
    else if (std.mem.eql(u8, server_cpu_opt, "alderlake"))
        .{ .explicit = &std.Target.x86.cpu.alderlake }
    else if (std.mem.eql(u8, server_cpu_opt, "baseline"))
        .{ .explicit = &std.Target.x86.cpu.x86_64 }
    else
        .{ .explicit = &std.Target.x86.cpu.x86_64_v3 };

    const win_target = b.resolveTargetQuery(.{
        .cpu_arch = .x86_64,
        .os_tag = .windows,
        .abi = .gnu,
        .cpu_model = win_cpu_model,
    });
    const win_proto_mod = b.createModule(.{
        .root_source_file = b.path("src/proto/root.zig"),
        .target = win_target,
        .optimize = .ReleaseFast,
    });
    const win_check_obj = b.addObject(.{
        .name = "proto-win64-check",
        .root_module = win_proto_mod,
    });
    const check_win_step = b.step("check-win", "Verify proto cross-compiles cleanly to x86_64-windows-gnu");
    check_win_step.dependOn(&win_check_obj.step);

    const nv_headers_dir = b.graph.environ_map.get("NV_CODEC_HEADERS_DIR") orelse "/usr/include";
    const opus_src_dir = b.graph.environ_map.get("OPUS_SRC_DIR") orelse "/usr/src/opus";
    const c_win = b.addTranslateC(.{
        .root_source_file = b.path("src/server/win_capture_nvenc.h"),
        .target = win_target,
        .optimize = .ReleaseFast,
        .link_libc = true,
    });

    const server_mod = b.createModule(.{
        .root_source_file = b.path("src/server/main.zig"),
        .target = win_target,
        .optimize = .ReleaseFast,
        .link_libc = true,
        .imports = &.{
            .{ .name = "proto", .module = win_proto_mod },
            .{ .name = "c_win", .module = c_win.createModule() },
        },
    });
    server_mod.addIncludePath(.{ .cwd_relative = nv_headers_dir });
    server_mod.addIncludePath(.{ .cwd_relative = b.fmt("{s}/include", .{opus_src_dir}) });
    server_mod.addIncludePath(.{ .cwd_relative = b.fmt("{s}/celt", .{opus_src_dir}) });
    server_mod.addIncludePath(.{ .cwd_relative = b.fmt("{s}/silk", .{opus_src_dir}) });
    server_mod.addIncludePath(.{ .cwd_relative = b.fmt("{s}/silk/float", .{opus_src_dir}) });
    server_mod.addIncludePath(.{ .cwd_relative = opus_src_dir });
    server_mod.addCSourceFile(.{
        .file = b.path("src/server/win_capture_nvenc.c"),
        .flags = &.{ "-O3", "-Wall", "-Wextra", "-Wno-unused-parameter" },
    });
    server_mod.addCSourceFile(.{
        .file = b.path("src/server/win_usb_bridge.c"),
        .flags = &.{ "-O3", "-Wall", "-Wextra", "-Wno-unused-parameter" },
    });
    server_mod.addCSourceFile(.{
        .file = b.path("src/server/win_audio_wasapi.c"),
        .flags = &.{ "-O3", "-Wall", "-Wextra", "-Wno-unused-parameter" },
    });

    // Statically compile libopus (float + AVX2/SSE4.1 direct dispatch, zero external DLLs!)
    const opus_flags = [_][]const u8{
        "-O3",
        "-DOPUS_BUILD",
        "-DFLOATING_POINT",
        "-DUSE_ALLOCA",
        "-DHAVE_LRINTF",
        "-DHAVE_LRINT",
        "-DPACKAGE_VERSION=\"1.6.1\"",
        "-DOPUS_X86_MAY_HAVE_SSE",
        "-DOPUS_X86_MAY_HAVE_SSE2",
        "-DOPUS_X86_MAY_HAVE_SSE4_1",
        "-DOPUS_X86_MAY_HAVE_AVX2",
        "-DOPUS_X86_PRESUME_SSE",
        "-DOPUS_X86_PRESUME_SSE2",
        "-DOPUS_X86_PRESUME_SSE4_1",
        "-DOPUS_X86_PRESUME_AVX2",
        "-Wno-everything",
    };
    const opus_c_files = [_][]const u8{
        // CELT core + x86 AVX2/SSE4.1/SSE2/SSE SIMD
        "celt/bands.c",          "celt/celt.c",         "celt/celt_encoder.c", "celt/celt_decoder.c",
        "celt/cwrs.c",           "celt/entcode.c",      "celt/entdec.c",       "celt/entenc.c",
        "celt/kiss_fft.c",       "celt/laplace.c",      "celt/mathops.c",      "celt/mdct.c",
        "celt/modes.c",          "celt/pitch.c",        "celt/celt_lpc.c",     "celt/quant_bands.c",
        "celt/rate.c",           "celt/vq.c",
        "celt/x86/pitch_sse.c",  "celt/x86/pitch_sse2.c", "celt/x86/vq_sse2.c",
        "celt/x86/celt_lpc_sse4_1.c", "celt/x86/pitch_sse4_1.c", "celt/x86/pitch_avx.c",
        // Opus top-level
        "src/opus.c",            "src/opus_decoder.c",  "src/opus_encoder.c",  "src/extensions.c",
        "src/repacketizer.c",    "src/analysis.c",      "src/mlp.c",           "src/mlp_data.c",
        // SILK core + float + x86 AVX2/SSE4.1 SIMD
        "silk/CNG.c",            "silk/code_signs.c",   "silk/init_decoder.c", "silk/decode_core.c",
        "silk/decode_frame.c",   "silk/decode_parameters.c", "silk/decode_indices.c", "silk/decode_pulses.c",
        "silk/decoder_set_fs.c", "silk/dec_API.c",      "silk/enc_API.c",      "silk/encode_indices.c",
        "silk/encode_pulses.c",  "silk/gain_quant.c",   "silk/interpolate.c",  "silk/LP_variable_cutoff.c",
        "silk/NLSF_decode.c",    "silk/NSQ.c",          "silk/NSQ_del_dec.c",  "silk/PLC.c",
        "silk/shell_coder.c",    "silk/tables_gain.c",  "silk/tables_LTP.c",   "silk/tables_NLSF_CB_NB_MB.c",
        "silk/tables_NLSF_CB_WB.c", "silk/tables_other.c", "silk/tables_pitch_lag.c", "silk/tables_pulses_per_block.c",
        "silk/VAD.c",            "silk/control_audio_bandwidth.c", "silk/quant_LTP_gains.c", "silk/VQ_WMat_EC.c",
        "silk/HP_variable_cutoff.c", "silk/NLSF_encode.c", "silk/NLSF_VQ.c",   "silk/NLSF_unpack.c",
        "silk/NLSF_del_dec_quant.c", "silk/process_NLSFs.c", "silk/stereo_LR_to_MS.c", "silk/stereo_MS_to_LR.c",
        "silk/check_control_input.c", "silk/control_SNR.c", "silk/init_encoder.c", "silk/control_codec.c",
        "silk/A2NLSF.c",         "silk/ana_filt_bank_1.c", "silk/biquad_alt.c", "silk/bwexpander_32.c",
        "silk/bwexpander.c",     "silk/debug.c",        "silk/decode_pitch.c", "silk/inner_prod_aligned.c",
        "silk/lin2log.c",        "silk/log2lin.c",      "silk/LPC_analysis_filter.c", "silk/LPC_inv_pred_gain.c",
        "silk/table_LSF_cos.c",  "silk/NLSF2A.c",       "silk/NLSF_stabilize.c", "silk/NLSF_VQ_weights_laroia.c",
        "silk/pitch_est_tables.c", "silk/resampler.c",  "silk/resampler_down2_3.c", "silk/resampler_down2.c",
        "silk/resampler_private_AR2.c", "silk/resampler_private_down_FIR.c", "silk/resampler_private_IIR_FIR.c",
        "silk/resampler_private_up2_HQ.c", "silk/resampler_rom.c", "silk/sigm_Q15.c", "silk/sort.c",
        "silk/sum_sqr_shift.c",  "silk/stereo_decode_pred.c", "silk/stereo_encode_pred.c",
        "silk/stereo_find_predictor.c", "silk/stereo_quant_pred.c", "silk/LPC_fit.c",
        "silk/x86/NSQ_sse4_1.c", "silk/x86/NSQ_del_dec_sse4_1.c", "silk/x86/VAD_sse4_1.c",
        "silk/x86/VQ_WMat_EC_sse4_1.c", "silk/x86/NSQ_del_dec_avx2.c",
        "silk/float/apply_sine_window_FLP.c", "silk/float/corrMatrix_FLP.c", "silk/float/encode_frame_FLP.c",
        "silk/float/find_LPC_FLP.c", "silk/float/find_LTP_FLP.c", "silk/float/find_pitch_lags_FLP.c",
        "silk/float/find_pred_coefs_FLP.c", "silk/float/LPC_analysis_filter_FLP.c",
        "silk/float/LTP_analysis_filter_FLP.c", "silk/float/LTP_scale_ctrl_FLP.c",
        "silk/float/noise_shape_analysis_FLP.c", "silk/float/process_gains_FLP.c",
        "silk/float/regularize_correlations_FLP.c", "silk/float/residual_energy_FLP.c",
        "silk/float/warped_autocorrelation_FLP.c", "silk/float/wrappers_FLP.c",
        "silk/float/autocorrelation_FLP.c", "silk/float/burg_modified_FLP.c", "silk/float/bwexpander_FLP.c",
        "silk/float/energy_FLP.c", "silk/float/inner_product_FLP.c", "silk/float/k2a_FLP.c",
        "silk/float/LPC_inv_pred_gain_FLP.c", "silk/float/pitch_analysis_core_FLP.c",
        "silk/float/scale_copy_vector_FLP.c", "silk/float/scale_vector_FLP.c",
        "silk/float/schur_FLP.c", "silk/float/sort_FLP.c",
        "silk/float/x86/inner_product_FLP_avx2.c",
    };
    server_mod.addCSourceFiles(.{
        .root = .{ .cwd_relative = opus_src_dir },
        .files = &opus_c_files,
        .flags = &opus_flags,
    });
    server_mod.linkSystemLibrary("d3d11", .{});
    server_mod.linkSystemLibrary("dxgi", .{});
    server_mod.linkSystemLibrary("ws2_32", .{});
    server_mod.linkSystemLibrary("user32", .{});
    server_mod.linkSystemLibrary("kernel32", .{});
    server_mod.linkSystemLibrary("ole32", .{});
    server_mod.linkSystemLibrary("avrt", .{});

    const server_exe = b.addExecutable(.{
        .name = "quickremote-host",
        .root_module = server_mod,
    });
    const install_server = b.addInstallArtifact(server_exe, .{});

    // Windows 11 Session 0 LocalSystem Service wrapper (Lock Screen / UAC / SendSAS support)
    const svc_mod = b.createModule(.{
        .target = win_target,
        .optimize = .ReleaseSmall,
        .link_libc = true,
    });
    svc_mod.addCSourceFile(.{
        .file = b.path("src/server/svc_main.c"),
        .flags = &.{ "-Os", "-Wall", "-Wextra", "-Wno-unused-parameter" },
    });
    svc_mod.linkSystemLibrary("advapi32", .{});
    svc_mod.linkSystemLibrary("wtsapi32", .{});
    svc_mod.linkSystemLibrary("shell32", .{});
    svc_mod.linkSystemLibrary("kernel32", .{});
    svc_mod.linkSystemLibrary("user32", .{});

    const svc_exe = b.addExecutable(.{
        .name = "quickremote-svc",
        .root_module = svc_mod,
    });
    const install_svc = b.addInstallArtifact(svc_exe, .{});

    const server_step = b.step("server", "Cross-compile Win11 host + Session 0 service (quickremote-host.exe, quickremote-svc.exe)");
    server_step.dependOn(&install_server.step);
    server_step.dependOn(&install_svc.step);
}
