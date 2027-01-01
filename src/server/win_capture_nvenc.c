#define COBJMACROS
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <mswsock.h>
#include <windows.h>
#ifndef SIO_UDP_CONNRESET
#define SIO_UDP_CONNRESET _WSAIOW(IOC_VENDOR, 12)
#endif
#ifndef UDP_SEND_MSG_SIZE
#define UDP_SEND_MSG_SIZE 2
#endif
#include <d3d11.h>
#include <dxgi1_2.h>
#include <avrt.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <ffnvcodec/nvEncodeAPI.h>
#include "win_capture_nvenc.h"

// Define COM IIDs explicitly for clean MinGW cross-compilation without extra uuid libs
static const GUID QR_IID_IDXGIDevice  = { 0x54ec77fa, 0x1377, 0x44e6, { 0x8c, 0x32, 0x88, 0xfd, 0x5f, 0x44, 0xc8, 0x4c } };
static const GUID QR_IID_IDXGIDevice1 = { 0x77db970f, 0x6276, 0x48ba, { 0xba, 0x28, 0x07, 0x01, 0x43, 0xb4, 0x39, 0x2c } };
static const GUID QR_IID_IDXGIOutput1 = { 0x00cddea8, 0x939b, 0x4b83, { 0xa3, 0x40, 0xa6, 0x85, 0x22, 0x66, 0x66, 0xcc } };
static const GUID QR_IID_ID3D11Texture2D = { 0x6f15aaf2, 0xd208, 0x4e89, { 0x9a, 0xb4, 0x48, 0x95, 0x35, 0xd3, 0x4f, 0x9c } };

typedef NVENCSTATUS (NVENCAPI *PFN_NvEncodeAPICreateInstance)(NV_ENCODE_API_FUNCTION_LIST *);

struct QrServerEngine {
    // D3D11 & DXGI
    ID3D11Device           *d3d_dev;
    ID3D11DeviceContext    *d3d_ctx;
    IDXGIOutput1           *dxgi_output1;
    IDXGIOutputDuplication *dupl;
    ID3D11Texture2D        *staging_tex; // VRAM texture registered with NVENC (CopyResource DMA target)

    // NVENC
    HMODULE                      nvenc_dll;
    NV_ENCODE_API_FUNCTION_LIST  nv;
    void                        *encoder;
    NV_ENC_REGISTERED_PTR        reg_res;
    NV_ENC_OUTPUT_PTR            bitstream_buf;
    HANDLE                       completion_event;
    bool                         bitstream_locked;
    bool                         staging_valid;
    NV_ENC_INPUT_PTR             pending_input;

    NV_ENC_INITIALIZE_PARAMS     init_params;
    NV_ENC_CONFIG                enc_cfg;

    uint32_t width;
    uint32_t height;
    uint32_t fps;
    uint32_t bitrate_bps;
    uint32_t num_slices;
    bool     chroma_444;
    bool     low_latency;
    uint32_t frame_idx;

    // Fixed capacity for cursor shapes accepted by the wire protocol.
    uint8_t raw_cursor_buf[128 * 128 * 4];
    uint8_t rgba_cursor_buf[128 * 128 * 4];
    int16_t  last_cursor_x;
    int16_t  last_cursor_y;
    bool     last_cursor_vis;

    LARGE_INTEGER qpc_freq;
};

static uint64_t qpc_now_us(LARGE_INTEGER freq) {
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    // Multiplying a 10 MHz counter by 1e6 first overflows after ~10.7 days.
    const uint64_t ticks = (uint64_t)now.QuadPart;
    const uint64_t hz = (uint64_t)freq.QuadPart;
    return (ticks / hz) * 1000000ULL + (ticks % hz) * 1000000ULL / hz;
}

uint64_t qr_win_now_us(void) {
    static __thread LARGE_INTEGER freq = {0};
    if (freq.QuadPart == 0) QueryPerformanceFrequency(&freq);
    return qpc_now_us(freq);
}

bool qr_win_switch_input_desktop(void) {
    HWINSTA cur_ws = GetProcessWindowStation();
    if (!cur_ws) {
        HWINSTA ws = OpenWindowStationA("winsta0", FALSE, MAXIMUM_ALLOWED);
        if (ws) SetProcessWindowStation(ws);
    }
    HDESK desk = OpenInputDesktop(0, FALSE, GENERIC_ALL);
    if (!desk) {
        desk = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS | DESKTOP_WRITEOBJECTS | DESKTOP_SWITCHDESKTOP);
    }
    if (!desk) {
        fprintf(stderr, "[server] OpenInputDesktop failed: err=%lu\n", GetLastError());
        return false;
    }
    BOOL ok = SetThreadDesktop(desk);
    if (!ok) {
        fprintf(stderr, "[server] SetThreadDesktop failed: err=%lu\n", GetLastError());
    }
    CloseDesktop(desk);
    return ok != FALSE;
}

static void harden_process_under_extreme_load(void) {
    static volatile LONG s_inited = 0;
    if (InterlockedCompareExchange(&s_inited, 1, 0) != 0) return;

    HANDLE proc = GetCurrentProcess();
    SetPriorityClass(proc, HIGH_PRIORITY_CLASS);
    SetProcessPriorityBoost(proc, FALSE);

    // 1. Disable Windows 11 EcoQoS & background timer-resolution throttling so a LocalSystem
    //    service process NEVER gets parked on low-power scheduling or 15.6ms timer ticks!
    typedef BOOL (WINAPI *PFN_SetProcessInformation)(HANDLE, INT, LPVOID, DWORD);
    HMODULE k32 = GetModuleHandleA("kernel32.dll");
    bool qos_ok = false;
    bool mem_prio_ok = false;
    if (k32) {
        PFN_SetProcessInformation pSetProcInfo =
            (PFN_SetProcessInformation)(void *)GetProcAddress(k32, "SetProcessInformation");
        if (pSetProcInfo) {
            struct {
                ULONG Version;
                ULONG ControlMask;
                ULONG StateMask;
            } throttle;
            throttle.Version = 1; // PROCESS_POWER_THROTTLING_CURRENT_VERSION
            // ControlMask: EXECUTION_SPEED (0x1) | IGNORE_TIMER_RESOLUTION (0x4); StateMask=0 -> OPT OUT!
            throttle.ControlMask = 0x1u | 0x4u;
            throttle.StateMask   = 0u;
            qos_ok = pSetProcInfo(proc, 4 /* ProcessPowerThrottling */, &throttle, sizeof(throttle)) != FALSE;
            if (!qos_ok) {
                throttle.ControlMask = 0x1u;
                qos_ok = pSetProcInfo(proc, 4, &throttle, sizeof(throttle)) != FALSE;
            }

            // Pin memory priority at NORMAL (5) so Windows never demotes our pages during 95%+ RAM load
            struct { ULONG MemoryPriority; } mp;
            mp.MemoryPriority = 5; // MEMORY_PRIORITY_NORMAL
            mem_prio_ok = pSetProcInfo(proc, 0 /* ProcessMemoryPriority */, &mp, sizeof(mp)) != FALSE;
        }
    }

    // 2. Lock hard minimum working set (32 MB min / 192 MB max) so 95-99% RAM pressure NEVER
    //    pages out QuickRemote's code, FEC tables, crypto state, or USO buffers!
    bool ws_ok = SetProcessWorkingSetSizeEx(
        proc,
        (SIZE_T)32 * 1024 * 1024,
        (SIZE_T)192 * 1024 * 1024,
        QUOTA_LIMITS_HARDWS_MIN_ENABLE
    ) != FALSE;

    // 3. Request 1ms system timer tick granularity for deterministic wakeups under 100% CPU load
    bool timer_ok = false;
    HMODULE winmm = LoadLibraryA("winmm.dll");
    if (winmm) {
        typedef UINT (WINAPI *PFN_timeBeginPeriod)(UINT);
        PFN_timeBeginPeriod pBegin = (PFN_timeBeginPeriod)(void *)GetProcAddress(winmm, "timeBeginPeriod");
        if (pBegin && pBegin(1) == 0) timer_ok = true;
    }

    fprintf(stderr, "[server] Extreme-load hardening: qos_optout=%d mem_prio=%d hard_ws_32M=%d timer_1ms=%d\n",
            (int)qos_ok, (int)mem_prio_ok, (int)ws_ok, (int)timer_ok);
}

void qr_win_set_low_latency_priority(void) {
    harden_process_under_extreme_load();
    DWORD task_idx = 0;
    // "Pro Audio" + AVRT_PRIORITY_HIGH puts capture/encode/TX at Windows MMCSS priority ~24-25
    // (strictly above normal 3D games, compilers, browsers, and AI workloads at 100% CPU!).
    HANDLE av = AvSetMmThreadCharacteristicsA("Pro Audio", &task_idx);
    if (av) {
        AvSetMmThreadPriority(av, AVRT_PRIORITY_HIGH);
    } else if (!AvSetMmThreadCharacteristicsA("Games", &task_idx)) {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    }
    SetThreadPriorityBoost(GetCurrentThread(), FALSE);
}

static void boost_wddm_gpu_priority(ID3D11Device *d3d_dev) {
    // 1. Raise WDDM process GPU scheduling class to REALTIME (5) via gdi32!D3DKMTSetProcessSchedulingPriorityClass.
    //    Succeeds under LocalSystem service so DXGI CopyResource + NVENC preempt 99%-load 3D games (e.g. VRChat)!
    typedef LONG (NTAPI *PFN_D3DKMTSetProcessSchedulingPriorityClass)(HANDLE, int);
    HMODULE gdi = GetModuleHandleA("gdi32.dll");
    if (!gdi) gdi = LoadLibraryA("gdi32.dll");
    bool rt_ok = false;
    if (gdi) {
        PFN_D3DKMTSetProcessSchedulingPriorityClass pfn =
            (PFN_D3DKMTSetProcessSchedulingPriorityClass)(void *)GetProcAddress(gdi, "D3DKMTSetProcessSchedulingPriorityClass");
        if (pfn) {
            if (pfn(GetCurrentProcess(), 5 /* REALTIME */) == 0) {
                rt_ok = true;
            } else if (pfn(GetCurrentProcess(), 4 /* HIGH */) == 0) {
                rt_ok = true;
            }
        }
    }

    // 2. Raise D3D11/DXGI device GPU thread priority to max (+7) and cap frame latency to 1
    bool dxgi_ok = false;
    bool lat1_ok = false;
    IDXGIDevice *dxgi_dev = NULL;
    if (d3d_dev && SUCCEEDED(ID3D11Device_QueryInterface(d3d_dev, &QR_IID_IDXGIDevice, (void **)&dxgi_dev)) && dxgi_dev) {
        dxgi_ok = SUCCEEDED(IDXGIDevice_SetGPUThreadPriority(dxgi_dev, 7));
        IDXGIDevice_Release(dxgi_dev);
    }
    IDXGIDevice1 *dxgi_dev1 = NULL;
    if (d3d_dev && SUCCEEDED(ID3D11Device_QueryInterface(d3d_dev, &QR_IID_IDXGIDevice1, (void **)&dxgi_dev1)) && dxgi_dev1) {
        lat1_ok = SUCCEEDED(IDXGIDevice1_SetMaximumFrameLatency(dxgi_dev1, 1));
        IDXGIDevice1_Release(dxgi_dev1);
    }
    fprintf(stderr, "[server] WDDM GPU priority boost: process_rt=%d dxgi_prio7=%d max_lat1=%d\n",
            (int)rt_ok, (int)dxgi_ok, (int)lat1_ok);
}

static bool init_d3d11_and_duplication(QrServerEngine *eng) {
    IDXGIFactory1 *factory = NULL;
    HRESULT hr = CreateDXGIFactory1(&IID_IDXGIFactory1, (void **)&factory);
    if (FAILED(hr) || !factory) {
        fprintf(stderr, "[server] CreateDXGIFactory1 failed: 0x%08lx\n", (unsigned long)hr);
        return false;
    }

    IDXGIAdapter1 *chosen_adapter = NULL;
    IDXGIOutput   *chosen_output  = NULL;

    // Prefer NVIDIA adapter (0x10DE) that has an active desktop output
    for (UINT ai = 0; ; ai++) {
        IDXGIAdapter1 *adapter = NULL;
        if (IDXGIFactory1_EnumAdapters1(factory, ai, &adapter) == DXGI_ERROR_NOT_FOUND) break;
        DXGI_ADAPTER_DESC1 desc;
        IDXGIAdapter1_GetDesc1(adapter, &desc);

        IDXGIOutput *out0 = NULL;
        if (SUCCEEDED(IDXGIAdapter1_EnumOutputs(adapter, 0, &out0)) && out0) {
            if (!chosen_adapter || desc.VendorId == 0x10DE) {
                if (chosen_output)  IDXGIOutput_Release(chosen_output);
                if (chosen_adapter) IDXGIAdapter1_Release(chosen_adapter);
                chosen_adapter = adapter;
                chosen_output  = out0;
                if (desc.VendorId == 0x10DE) break;
                continue;
            }
            IDXGIOutput_Release(out0);
        }
        IDXGIAdapter1_Release(adapter);
    }
    IDXGIFactory1_Release(factory);

    if (!chosen_adapter || !chosen_output) {
        fprintf(stderr, "[server] No DXGI adapter with active display output found (are you in Session 0?)\n");
        if (chosen_output)  IDXGIOutput_Release(chosen_output);
        if (chosen_adapter) IDXGIAdapter1_Release(chosen_adapter);
        return false;
    }

    DXGI_OUTPUT_DESC out_desc;
    IDXGIOutput_GetDesc(chosen_output, &out_desc);
    eng->width  = (uint32_t)(out_desc.DesktopCoordinates.right  - out_desc.DesktopCoordinates.left);
    eng->height = (uint32_t)(out_desc.DesktopCoordinates.bottom - out_desc.DesktopCoordinates.top);

    D3D_FEATURE_LEVEL fl_req = D3D_FEATURE_LEVEL_11_0;
    D3D_FEATURE_LEVEL fl_got = D3D_FEATURE_LEVEL_11_0;
    hr = D3D11CreateDevice(
        (IDXGIAdapter *)chosen_adapter,
        D3D_DRIVER_TYPE_UNKNOWN,
        NULL,
        D3D11_CREATE_DEVICE_BGRA_SUPPORT,
        &fl_req, 1,
        D3D11_SDK_VERSION,
        &eng->d3d_dev,
        &fl_got,
        &eng->d3d_ctx
    );
    IDXGIAdapter1_Release(chosen_adapter);

    if (FAILED(hr) || !eng->d3d_dev) {
        fprintf(stderr, "[server] D3D11CreateDevice failed: 0x%08lx\n", (unsigned long)hr);
        IDXGIOutput_Release(chosen_output);
        return false;
    }

    boost_wddm_gpu_priority(eng->d3d_dev);

    hr = IDXGIOutput_QueryInterface(chosen_output, &QR_IID_IDXGIOutput1, (void **)&eng->dxgi_output1);
    IDXGIOutput_Release(chosen_output);
    if (FAILED(hr) || !eng->dxgi_output1) {
        fprintf(stderr, "[server] QueryInterface(IDXGIOutput1) failed: 0x%08lx\n", (unsigned long)hr);
        return false;
    }

    hr = IDXGIOutput1_DuplicateOutput(eng->dxgi_output1, (IUnknown *)eng->d3d_dev, &eng->dupl);
    if (FAILED(hr) || !eng->dupl) {
        fprintf(stderr, "[server] DuplicateOutput failed: 0x%08lx\n", (unsigned long)hr);
        return false;
    }

    // Create VRAM texture registered with NVENC (CopyResource DMA target -> 0% 3D shader load)
    D3D11_TEXTURE2D_DESC td;
    memset(&td, 0, sizeof(td));
    td.Width              = eng->width;
    td.Height             = eng->height;
    td.MipLevels          = 1;
    td.ArraySize          = 1;
    td.Format             = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count   = 1;
    td.Usage              = D3D11_USAGE_DEFAULT;
    td.BindFlags          = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;

    hr = ID3D11Device_CreateTexture2D(eng->d3d_dev, &td, NULL, &eng->staging_tex);
    if (FAILED(hr) || !eng->staging_tex) {
        fprintf(stderr, "[server] CreateTexture2D(NVENC staging) failed: 0x%08lx\n", (unsigned long)hr);
        return false;
    }

    return true;
}

// On timeout the submitted picture still owns staging and the output buffer.
// Drain its event before any new copy, map or reconfiguration. Its dependent
// pictures are unusable on the wire, so the caller requests a fresh IDR.
static bool drain_late_picture(QrServerEngine *eng, DWORD wait_ms) {
    if (!eng->pending_input) return true;
    if (WaitForSingleObject(eng->completion_event, wait_ms) != WAIT_OBJECT_0) return false;
    NV_ENC_LOCK_BITSTREAM lock = {0};
    lock.version = NV_ENC_LOCK_BITSTREAM_VER;
    lock.outputBitstream = eng->bitstream_buf;
    if (eng->nv.nvEncLockBitstream(eng->encoder, &lock) == NV_ENC_SUCCESS)
        eng->nv.nvEncUnlockBitstream(eng->encoder, eng->bitstream_buf);
    eng->nv.nvEncUnmapInputResource(eng->encoder, eng->pending_input);
    eng->pending_input = NULL;
    return true;
}

static void destroy_nvenc_session(QrServerEngine *eng) {
    if (!eng || !eng->encoder) return;
    if (eng->bitstream_locked) {
        eng->nv.nvEncUnlockBitstream(eng->encoder, eng->bitstream_buf);
        eng->bitstream_locked = false;
    }
    if (eng->bitstream_buf) {
        eng->nv.nvEncDestroyBitstreamBuffer(eng->encoder, eng->bitstream_buf);
        eng->bitstream_buf = NULL;
    }
    if (eng->reg_res) {
        eng->nv.nvEncUnregisterResource(eng->encoder, eng->reg_res);
        eng->reg_res = NULL;
    }
    if (eng->completion_event) {
        NV_ENC_EVENT_PARAMS ev;
        memset(&ev, 0, sizeof(ev));
        ev.version = NV_ENC_EVENT_PARAMS_VER;
        ev.completionEvent = eng->completion_event;
        eng->nv.nvEncUnregisterAsyncEvent(eng->encoder, &ev);
        CloseHandle(eng->completion_event);
        eng->completion_event = NULL;
    }
    eng->nv.nvEncDestroyEncoder(eng->encoder);
    eng->encoder = NULL;
}

static void apply_rc_params(NV_ENC_RC_PARAMS *rc, uint32_t bitrate_bps, uint32_t fps, bool low_latency) {
    uint32_t fps_safe = fps > 0 ? fps : 60;
    uint32_t vbv_sz;
    if (low_latency) {
        // Strict CBR + tight 1.2-frame VBV: eliminates 3x VBV credit bursts (35-45KB spikes)
        // the instant you flick a 3D camera after standing still!
        vbv_sz = (uint32_t)(((uint64_t)bitrate_bps * 6u) / ((uint64_t)fps_safe * 5u));
        if (vbv_sz < 40000u) vbv_sz = 40000u;
        rc->rateControlMode       = NV_ENC_PARAMS_RC_CBR;
        rc->averageBitRate        = bitrate_bps;
        rc->maxBitRate            = bitrate_bps;
        rc->vbvBufferSize         = vbv_sz;
        rc->vbvInitialDelay       = vbv_sz;
        rc->lowDelayKeyFrameScale = 1;
    } else {
        // Tighter VBV at low bitrates so congestion cuts drain Wi-Fi router queues immediately
        uint32_t vbv_frames_num = (bitrate_bps <= 6000000u) ? 3u : 4u; // 1.5 frames <=6Mbps, 2.0 frames >6Mbps
        vbv_sz = (uint32_t)(((uint64_t)bitrate_bps * vbv_frames_num) / ((uint64_t)fps_safe * 2u));
        if (vbv_sz < 40000u) vbv_sz = 40000u;
        rc->rateControlMode       = NV_ENC_PARAMS_RC_VBR;
        rc->averageBitRate        = bitrate_bps;
        rc->maxBitRate            = (bitrate_bps * 23u) / 20u; // Tight +15% peak cap so VBR cannot overshoot link
        rc->vbvBufferSize         = vbv_sz;
        rc->vbvInitialDelay       = vbv_sz;
        rc->lowDelayKeyFrameScale = 0;
    }

    // Bitrate-adaptive maxQP: a fixed low maxQP=34 forces NVENC to ignore br=2-6Mbps and blast
    // 10-15Mbps on busy 3D games, causing 300ms Wi-Fi bufferbloat! Relax maxQP as bitrate drops
    // so NVENC ALWAYS obeys congestion control while keeping sharp quality at high bitrates.
    rc->enableMaxQP = 1;
    if (bitrate_bps >= 12000000u) {
        rc->maxQP.qpInterP = 36;
        rc->maxQP.qpInterB = 36;
        rc->maxQP.qpIntra  = 32;
    } else if (bitrate_bps >= 7000000u) {
        rc->maxQP.qpInterP = 42;
        rc->maxQP.qpInterB = 42;
        rc->maxQP.qpIntra  = 38;
    } else if (bitrate_bps >= 4000000u) {
        rc->maxQP.qpInterP = 47;
        rc->maxQP.qpInterB = 47;
        rc->maxQP.qpIntra  = 43;
    } else {
        rc->maxQP.qpInterP = 51;
        rc->maxQP.qpInterB = 51;
        rc->maxQP.qpIntra  = 47;
    }
    rc->enableMinQP    = 1;
    rc->minQP.qpInterP = 16;
    rc->minQP.qpInterB = 16;
    rc->minQP.qpIntra  = 18;
}

static bool init_nvenc(QrServerEngine *eng, const QrEncoderConfig *cfg) {
    if (!eng->nvenc_dll) {
        eng->nvenc_dll = LoadLibraryA("nvEncodeAPI64.dll");
        if (!eng->nvenc_dll) {
            fprintf(stderr, "[server] LoadLibraryA(nvEncodeAPI64.dll) failed\n");
            return false;
        }
    }

    PFN_NvEncodeAPICreateInstance create_inst =
        (PFN_NvEncodeAPICreateInstance)(void *)GetProcAddress(eng->nvenc_dll, "NvEncodeAPICreateInstance");
    if (!create_inst) {
        fprintf(stderr, "[server] GetProcAddress(NvEncodeAPICreateInstance) failed\n");
        return false;
    }

    memset(&eng->nv, 0, sizeof(eng->nv));
    eng->nv.version = NV_ENCODE_API_FUNCTION_LIST_VER;
    NVENCSTATUS st = create_inst(&eng->nv);
    if (st != NV_ENC_SUCCESS) {
        fprintf(stderr, "[server] NvEncodeAPICreateInstance failed: %d\n", (int)st);
        return false;
    }

    NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS open_params;
    memset(&open_params, 0, sizeof(open_params));
    open_params.version    = NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS_VER;
    open_params.deviceType = NV_ENC_DEVICE_TYPE_DIRECTX;
    open_params.device     = eng->d3d_dev;
    open_params.apiVersion = NVENCAPI_VERSION;

    st = eng->nv.nvEncOpenEncodeSessionEx(&open_params, &eng->encoder);
    if (st != NV_ENC_SUCCESS || !eng->encoder) {
        fprintf(stderr, "[server] nvEncOpenEncodeSessionEx failed: %d\n", (int)st);
        return false;
    }

    GUID preset_guid = NV_ENC_PRESET_P1_GUID; // Fastest fixed-function preset for both 4:2:0 and 4:4:4!
    NV_ENC_TUNING_INFO tuning = NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY;

    NV_ENC_PRESET_CONFIG preset_cfg;
    memset(&preset_cfg, 0, sizeof(preset_cfg));
    preset_cfg.version           = NV_ENC_PRESET_CONFIG_VER;
    preset_cfg.presetCfg.version = NV_ENC_CONFIG_VER;

    st = eng->nv.nvEncGetEncodePresetConfigEx(eng->encoder, NV_ENC_CODEC_HEVC_GUID, preset_guid, tuning, &preset_cfg);
    if (st != NV_ENC_SUCCESS) {
        fprintf(stderr, "[server] nvEncGetEncodePresetConfigEx failed: %d\n", (int)st);
        return false;
    }

    eng->enc_cfg = preset_cfg.presetCfg;
    eng->enc_cfg.version     = NV_ENC_CONFIG_VER;
    eng->enc_cfg.profileGUID = cfg->chroma_444 ? NV_ENC_HEVC_PROFILE_FREXT_GUID : NV_ENC_HEVC_PROFILE_MAIN_GUID;
    eng->enc_cfg.gopLength   = NVENC_INFINITE_GOPLENGTH;
    eng->enc_cfg.frameIntervalP = 1; // No B-frames (zero reorder delay)

    // Strictly bounded CBR (--ull) or VBR with bitrate-adaptive maxQP so congestion control drains queues!
    apply_rc_params(&eng->enc_cfg.rcParams, cfg->bitrate_bps, cfg->fps, eng->low_latency);
    eng->enc_cfg.rcParams.enableLookahead = 0;
    eng->enc_cfg.rcParams.multiPass = NV_ENC_MULTI_PASS_DISABLED;
    // Keep Spatial/Temporal AQ OFF so NVENC runs 100% on dedicated fixed-function NVENC silicon
    // with ZERO CUDA/3D SM shader pre-pass (prevents 10-40ms encode spikes at >90% 3D GPU load!).
    eng->enc_cfg.rcParams.enableAQ         = 0;
    eng->enc_cfg.rcParams.enableTemporalAQ = 0;
    eng->enc_cfg.rcParams.zeroReorderDelay = 1;

    NV_ENC_CONFIG_HEVC *hevc = &eng->enc_cfg.encodeCodecConfig.hevcConfig;
    hevc->chromaFormatIDC      = cfg->chroma_444 ? 3 : 1;
    hevc->idrPeriod            = NVENC_INFINITE_GOPLENGTH;
    hevc->repeatSPSPPS         = 1;
    hevc->enableIntraRefresh   = 0; // Disabled: prevents half-screen refresh artifacts on static VFR
    hevc->maxNumRefFramesInDPB = 1; // Strict single-ref DPB: zero ref mismatch, fastest encode
    hevc->enableLTR            = 0;
    hevc->ltrNumFrames         = 0;
    if (cfg->num_slices > 1) {
        hevc->sliceMode     = 3;
        hevc->sliceModeData = cfg->num_slices;
    } else {
        hevc->sliceMode     = 0;
        hevc->sliceModeData = 0;
    }
    // Explicit BT.709 Limited Range (16-235) VUI:
    // Matches Wayland/DRM default YUV DMA-BUF range (preventing black crush in direct NV12/XYUV mode)
    // AND is read automatically by VA-API VeBox VPP for exact 1:1 RGB expansion.
    hevc->hevcVUIParameters.videoSignalTypePresentFlag = 1;
    hevc->hevcVUIParameters.videoFormat                = 5; // unspecified
    hevc->hevcVUIParameters.videoFullRangeFlag         = 0; // Limited (16-235)
    hevc->hevcVUIParameters.colourDescriptionPresentFlag = 1;
    hevc->hevcVUIParameters.colourPrimaries            = 1; // BT.709
    hevc->hevcVUIParameters.transferCharacteristics    = 1; // BT.709
    hevc->hevcVUIParameters.colourMatrix               = 1; // BT.709

    memset(&eng->init_params, 0, sizeof(eng->init_params));
    eng->init_params.version            = NV_ENC_INITIALIZE_PARAMS_VER;
    eng->init_params.encodeGUID         = NV_ENC_CODEC_HEVC_GUID;
    eng->init_params.presetGUID         = preset_guid;
    eng->init_params.tuningInfo         = tuning;
    eng->init_params.encodeWidth        = eng->width;
    eng->init_params.encodeHeight       = eng->height;
    eng->init_params.darWidth           = eng->width;
    eng->init_params.darHeight          = eng->height;
    eng->init_params.frameRateNum       = cfg->fps > 0 ? cfg->fps : 60;
    eng->init_params.frameRateDen       = 1;
    eng->init_params.enablePTD          = 1;
    eng->init_params.enableEncodeAsync  = 1; // Win32 completionEvent -> zero busy-wait!
    eng->init_params.encodeConfig       = &eng->enc_cfg;

    st = eng->nv.nvEncInitializeEncoder(eng->encoder, &eng->init_params);
    if (st != NV_ENC_SUCCESS) {
        fprintf(stderr, "[server] nvEncInitializeEncoder failed: %d (444=%d)\n", (int)st, (int)cfg->chroma_444);
        return false;
    }

    // Register Win32 completion event for Async NVENC
    eng->completion_event = CreateEventA(NULL, FALSE, FALSE, NULL);
    if (!eng->completion_event) return false;
    NV_ENC_EVENT_PARAMS ev_params;
    memset(&ev_params, 0, sizeof(ev_params));
    ev_params.version         = NV_ENC_EVENT_PARAMS_VER;
    ev_params.completionEvent = eng->completion_event;
    st = eng->nv.nvEncRegisterAsyncEvent(eng->encoder, &ev_params);
    if (st != NV_ENC_SUCCESS) {
        fprintf(stderr, "[server] nvEncRegisterAsyncEvent failed: %d\n", (int)st);
        return false;
    }

    // Register D3D11 VRAM staging texture directly with NVENC (BGRA -> ARGB fixed-function CSC!)
    NV_ENC_REGISTER_RESOURCE reg;
    memset(&reg, 0, sizeof(reg));
    reg.version            = NV_ENC_REGISTER_RESOURCE_VER;
    reg.resourceType       = NV_ENC_INPUT_RESOURCE_TYPE_DIRECTX;
    reg.width              = eng->width;
    reg.height             = eng->height;
    reg.pitch              = 0;
    reg.resourceToRegister = eng->staging_tex;
    reg.bufferFormat       = NV_ENC_BUFFER_FORMAT_ARGB;
    reg.bufferUsage        = NV_ENC_INPUT_IMAGE;

    st = eng->nv.nvEncRegisterResource(eng->encoder, &reg);
    if (st != NV_ENC_SUCCESS) {
        fprintf(stderr, "[server] nvEncRegisterResource(ARGB) failed: %d\n", (int)st);
        return false;
    }
    eng->reg_res = reg.registeredResource;

    NV_ENC_CREATE_BITSTREAM_BUFFER bs;
    memset(&bs, 0, sizeof(bs));
    bs.version = NV_ENC_CREATE_BITSTREAM_BUFFER_VER;
    st = eng->nv.nvEncCreateBitstreamBuffer(eng->encoder, &bs);
    if (st != NV_ENC_SUCCESS) {
        fprintf(stderr, "[server] nvEncCreateBitstreamBuffer failed: %d\n", (int)st);
        return false;
    }
    eng->bitstream_buf = bs.bitstreamBuffer;

    return true;
}

QrServerEngine *qr_engine_create(const QrEncoderConfig *cfg, uint32_t *out_w, uint32_t *out_h) {
    QrServerEngine *eng = (QrServerEngine *)calloc(1, sizeof(QrServerEngine));
    if (!eng) return NULL;
    QueryPerformanceFrequency(&eng->qpc_freq);
    eng->fps         = cfg->fps > 0 ? cfg->fps : 60;
    eng->bitrate_bps = cfg->bitrate_bps > 0 ? cfg->bitrate_bps : 6000000;
    eng->num_slices  = cfg->num_slices;
    eng->chroma_444  = cfg->chroma_444;
    eng->last_cursor_vis = true;
    POINT pt;
    if (GetCursorPos(&pt)) {
        eng->last_cursor_x = (int16_t)pt.x;
        eng->last_cursor_y = (int16_t)pt.y;
    }

    if (!init_d3d11_and_duplication(eng)) {
        qr_engine_destroy(eng);
        return NULL;
    }
    if (!init_nvenc(eng, cfg)) {
        qr_engine_destroy(eng);
        return NULL;
    }
    if (out_w) *out_w = eng->width;
    if (out_h) *out_h = eng->height;
    return eng;
}

void qr_engine_destroy(QrServerEngine *eng) {
    if (!eng) return;
    // Never free an in-flight D3D resource on a wedged driver at shutdown.
    if (!drain_late_picture(eng, 1000)) return;
    destroy_nvenc_session(eng);
    if (eng->nvenc_dll)    FreeLibrary(eng->nvenc_dll);
    if (eng->staging_tex)  ID3D11Texture2D_Release(eng->staging_tex);
    if (eng->dupl)         IDXGIOutputDuplication_Release(eng->dupl);
    if (eng->dxgi_output1) IDXGIOutput1_Release(eng->dxgi_output1);
    if (eng->d3d_ctx)      ID3D11DeviceContext_Release(eng->d3d_ctx);
    if (eng->d3d_dev)      ID3D11Device_Release(eng->d3d_dev);
    free(eng);
}

bool qr_engine_reacquire_duplication(QrServerEngine *eng) {
    if (!eng || !eng->d3d_dev) return false;
    qr_win_switch_input_desktop();
    eng->staging_valid = false;
    if (eng->dupl) {
        IDXGIOutputDuplication_Release(eng->dupl);
        eng->dupl = NULL;
    }
    HRESULT hr = E_FAIL;
    if (eng->dxgi_output1) {
        hr = IDXGIOutput1_DuplicateOutput(eng->dxgi_output1, (IUnknown *)eng->d3d_dev, &eng->dupl);
        if (SUCCEEDED(hr) && eng->dupl != NULL) return true;
    }
    // Output handle may have gone stale after HDMI display sleep/wake or hotplug: re-enumerate output 0!
    IDXGIDevice *dxgi_dev = NULL;
    if (SUCCEEDED(ID3D11Device_QueryInterface(eng->d3d_dev, &QR_IID_IDXGIDevice, (void **)&dxgi_dev)) && dxgi_dev) {
        IDXGIAdapter *adapter = NULL;
        if (SUCCEEDED(IDXGIDevice_GetAdapter(dxgi_dev, &adapter)) && adapter) {
            IDXGIOutput *out0 = NULL;
            if (SUCCEEDED(IDXGIAdapter_EnumOutputs(adapter, 0, &out0)) && out0) {
                IDXGIOutput1 *out1 = NULL;
                if (SUCCEEDED(IDXGIOutput_QueryInterface(out0, &QR_IID_IDXGIOutput1, (void **)&out1)) && out1) {
                    if (eng->dxgi_output1) IDXGIOutput1_Release(eng->dxgi_output1);
                    eng->dxgi_output1 = out1;
                    hr = IDXGIOutput1_DuplicateOutput(eng->dxgi_output1, (IUnknown *)eng->d3d_dev, &eng->dupl);
                }
                IDXGIOutput_Release(out0);
            }
            IDXGIAdapter_Release(adapter);
        }
        IDXGIDevice_Release(dxgi_dev);
    }
    if (FAILED(hr) || !eng->dupl) {
        static uint64_t last_log_us = 0;
        uint64_t now = qr_win_now_us();
        if (now - last_log_us >= 2000000ULL) {
            last_log_us = now;
            fprintf(stderr, "[server] reacquire DuplicateOutput failed: 0x%08lx\n", (unsigned long)hr);
        }
        return false;
    }
    return true;
}

bool qr_engine_set_bitrate(QrServerEngine *eng, uint32_t new_bitrate_bps) {
    if (!eng || !eng->encoder || eng->pending_input) return false;
    const NV_ENC_RC_PARAMS previous = eng->enc_cfg.rcParams;
    apply_rc_params(&eng->enc_cfg.rcParams, new_bitrate_bps, eng->fps, eng->low_latency);

    NV_ENC_RECONFIGURE_PARAMS rec;
    memset(&rec, 0, sizeof(rec));
    rec.version             = NV_ENC_RECONFIGURE_PARAMS_VER;
    rec.reInitEncodeParams  = eng->init_params;
    rec.resetEncoder        = 0;
    rec.forceIDR            = 0;
    if (eng->nv.nvEncReconfigureEncoder(eng->encoder, &rec) != NV_ENC_SUCCESS) {
        eng->enc_cfg.rcParams = previous;
        return false;
    }
    eng->bitrate_bps = new_bitrate_bps;
    return true;
}

bool qr_engine_set_low_latency(QrServerEngine *eng, bool low_latency) {
    if (!eng || !eng->d3d_dev || eng->pending_input) return false;
    if (eng->low_latency == low_latency && eng->encoder != NULL) return true;
    eng->low_latency = low_latency;
    if (!eng->encoder) return true;

    // Try zero-IDR live reconfigure first; if NVENC requires re-init for VBR <-> CBR, recreate cleanly
    const NV_ENC_RC_PARAMS previous = eng->enc_cfg.rcParams;
    apply_rc_params(&eng->enc_cfg.rcParams, eng->bitrate_bps, eng->fps, low_latency);
    NV_ENC_RECONFIGURE_PARAMS rec;
    memset(&rec, 0, sizeof(rec));
    rec.version            = NV_ENC_RECONFIGURE_PARAMS_VER;
    rec.reInitEncodeParams = eng->init_params;
    if (eng->nv.nvEncReconfigureEncoder(eng->encoder, &rec) == NV_ENC_SUCCESS) {
        fprintf(stderr, "[server] NVENC RC mode -> %s\n", low_latency ? "CBR 1.2f-VBV (ULL zero-flick-burst)" : "VBR (Standard)");
        return true;
    }
    eng->enc_cfg.rcParams = previous;
    destroy_nvenc_session(eng);
    QrEncoderConfig cfg = {
        .width       = eng->width,
        .height      = eng->height,
        .fps         = eng->fps,
        .bitrate_bps = eng->bitrate_bps,
        .chroma_444  = eng->chroma_444,
        .num_slices  = eng->num_slices,
    };
    if (!init_nvenc(eng, &cfg)) {
        eng->low_latency = !low_latency;
        destroy_nvenc_session(eng);
        (void)init_nvenc(eng, &cfg);
        eng->frame_idx = 0;
        return false;
    }
    eng->frame_idx = 0;
    fprintf(stderr, "[server] NVENC RC mode -> %s (reinit)\n", low_latency ? "CBR 1.2f-VBV (ULL zero-flick-burst)" : "VBR (Standard)");
    return true;
}

bool qr_engine_set_chroma_444(QrServerEngine *eng, bool chroma_444) {
    if (!eng || !eng->d3d_dev || eng->pending_input) return false;
    if (eng->chroma_444 == chroma_444 && eng->encoder != NULL) return true;
    destroy_nvenc_session(eng);
    QrEncoderConfig cfg = {
        .width       = eng->width,
        .height      = eng->height,
        .fps         = eng->fps,
        .bitrate_bps = eng->bitrate_bps,
        .chroma_444  = chroma_444,
        .num_slices  = eng->num_slices,
    };
    if (!init_nvenc(eng, &cfg)) {
        destroy_nvenc_session(eng);
        cfg.chroma_444 = eng->chroma_444;
        if (!init_nvenc(eng, &cfg)) destroy_nvenc_session(eng);
        eng->frame_idx = 0;
        return false;
    }
    eng->chroma_444 = chroma_444;
    eng->frame_idx  = 0;
    fprintf(stderr, "[server] Dynamic chroma switch -> %s\n", chroma_444 ? "4:4:4 (Desktop)" : "4:2:0 (Game/Fast)");
    return true;
}

bool qr_win_send_sas(void) {
    typedef VOID (WINAPI *PFN_SendSAS)(BOOL asUser);
    static PFN_SendSAS pfn = NULL;
    static bool tried = false;
    if (!tried) {
        tried = true;
        HMODULE h = LoadLibraryA("sas.dll");
        if (h) pfn = (PFN_SendSAS)(void *)GetProcAddress(h, "SendSAS");
    }
    if (!pfn) return false;
    pfn(FALSE);
    return true;
}

static volatile LONG g_dxgi_cur_visible = 1;
static volatile LONG g_hidden_motion_streak = 0;

static void extract_cursor(
    QrServerEngine *eng,
    const DXGI_OUTDUPL_FRAME_INFO *fi,
    QrCursorState *out_cur
) {
    memset(out_cur, 0, sizeof(*out_cur));
    // Always read authoritative Windows cursor position via GetCursorPos (<1us).
    // Note: on Win11 without physical mouse motion, GetCursorInfo().flags can be 0 even while
    // cursor is active on the desktop, so treat cursor as visible unless DXGI explicitly hides it.
    POINT pt;
    bool got_pos = GetCursorPos(&pt) != FALSE;
    bool vis = eng->last_cursor_vis;
    if (fi->LastMouseUpdateTime.QuadPart != 0) {
        vis = (fi->PointerPosition.Visible != FALSE);
        InterlockedExchange(&g_dxgi_cur_visible, vis ? 1 : 0);
        if (vis) InterlockedExchange(&g_hidden_motion_streak, 0);
    } // No mouse update means retain DXGI visibility across video-only frames.
    if (got_pos) {
        int16_t nx = (int16_t)pt.x;
        int16_t ny = (int16_t)pt.y;
        if (nx != eng->last_cursor_x || ny != eng->last_cursor_y || vis != eng->last_cursor_vis) {
            out_cur->pos_changed = true;
            eng->last_cursor_x   = nx;
            eng->last_cursor_y   = ny;
            eng->last_cursor_vis = vis;
        }
    }
    out_cur->x       = eng->last_cursor_x;
    out_cur->y       = eng->last_cursor_y;
    out_cur->visible = eng->last_cursor_vis;

    if (fi->PointerShapeBufferSize > 0) {
        if (fi->PointerShapeBufferSize > sizeof(eng->raw_cursor_buf)) return;
        UINT req = 0;
        DXGI_OUTDUPL_POINTER_SHAPE_INFO sinfo;
        HRESULT hr = IDXGIOutputDuplication_GetFramePointerShape(
            eng->dupl, sizeof(eng->raw_cursor_buf), eng->raw_cursor_buf, &req, &sinfo
        );
        if (SUCCEEDED(hr) && sinfo.Width > 0 && sinfo.Height > 0 && sinfo.Width <= 128) {
            uint32_t out_w = sinfo.Width;
            uint32_t out_h = (sinfo.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MONOCHROME) ? (sinfo.Height / 2) : sinfo.Height;
            if (out_h == 0 || out_h > 128) return;
            uint32_t rgba_len = out_w * out_h * 4;
            uint32_t row_bytes = sinfo.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MONOCHROME ?
                (out_w + 7) / 8 : out_w * 4;
            if (sinfo.Pitch < row_bytes || (uint64_t)sinfo.Pitch * sinfo.Height > req) return;
            if (sinfo.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_COLOR) {
                for (uint32_t y = 0; y < out_h; y++) {
                    memcpy(eng->rgba_cursor_buf + y * out_w * 4,
                           eng->raw_cursor_buf + y * sinfo.Pitch,
                           out_w * 4);
                }
            } else if (sinfo.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MASKED_COLOR) {
                for (uint32_t y = 0; y < out_h; y++) {
                    const uint8_t *src = eng->raw_cursor_buf + y * sinfo.Pitch;
                    uint8_t *dst = eng->rgba_cursor_buf + y * out_w * 4;
                    for (uint32_t x = 0; x < out_w; x++) {
                        uint8_t b = src[x * 4 + 0], g = src[x * 4 + 1], r = src[x * 4 + 2], m = src[x * 4 + 3];
                        if (m == 0) {
                            dst[x * 4 + 0] = b; dst[x * 4 + 1] = g; dst[x * 4 + 2] = r; dst[x * 4 + 3] = 255;
                        } else if ((b | g | r) == 0) {
                            dst[x * 4 + 0] = 0; dst[x * 4 + 1] = 0; dst[x * 4 + 2] = 0; dst[x * 4 + 3] = 0;
                        } else {
                            // XOR/inverted mask pixel -> render crisp high-contrast white with black outline visibility
                            dst[x * 4 + 0] = 255; dst[x * 4 + 1] = 255; dst[x * 4 + 2] = 255; dst[x * 4 + 3] = 255;
                        }
                    }
                }
            } else if (sinfo.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MONOCHROME) {
                // Monochrome cursor (e.g. I-beam): top half = AND mask, bottom half = XOR mask
                const uint8_t *and_plane = eng->raw_cursor_buf;
                const uint8_t *xor_plane = eng->raw_cursor_buf + out_h * sinfo.Pitch;
                for (uint32_t y = 0; y < out_h; y++) {
                    uint8_t *dst = eng->rgba_cursor_buf + y * out_w * 4;
                    for (uint32_t x = 0; x < out_w; x++) {
                        uint8_t mask = (uint8_t)(0x80u >> (x & 7u));
                        uint8_t a_bit = (and_plane[y * sinfo.Pitch + (x >> 3)] & mask) ? 1 : 0;
                        uint8_t x_bit = (xor_plane[y * sinfo.Pitch + (x >> 3)] & mask) ? 1 : 0;
                        if (a_bit == 0 && x_bit == 0) {
                            // Opaque black
                            dst[x * 4 + 0] = 0; dst[x * 4 + 1] = 0; dst[x * 4 + 2] = 0; dst[x * 4 + 3] = 255;
                        } else if (a_bit == 0 && x_bit == 1) {
                            // Opaque white
                            dst[x * 4 + 0] = 255; dst[x * 4 + 1] = 255; dst[x * 4 + 2] = 255; dst[x * 4 + 3] = 255;
                        } else if (a_bit == 1 && x_bit == 1) {
                            // Inverted (I-beam): bright white so it stands out on dark & light editors
                            dst[x * 4 + 0] = 240; dst[x * 4 + 1] = 240; dst[x * 4 + 2] = 240; dst[x * 4 + 3] = 255;
                        } else {
                            // Transparent
                            dst[x * 4 + 0] = 0; dst[x * 4 + 1] = 0; dst[x * 4 + 2] = 0; dst[x * 4 + 3] = 0;
                        }
                    }
                }
            } else {
                return;
            }
            out_cur->shape_changed  = true;
            out_cur->width          = (uint16_t)out_w;
            out_cur->height         = (uint16_t)out_h;
            out_cur->hotspot_x      = (uint16_t)sinfo.HotSpot.x;
            out_cur->hotspot_y      = (uint16_t)sinfo.HotSpot.y;
            out_cur->shape_rgba     = eng->rgba_cursor_buf;
            out_cur->shape_rgba_len = rgba_len;
        }
    }
}

QrCaptureStatus qr_engine_capture_and_encode(
    QrServerEngine *eng,
    uint32_t        timeout_ms,
    bool            force_idr,
    QrEncodedFrame *out_frame,
    QrCursorState  *out_cursor
) {
    if (!eng || !eng->dupl) return QR_CAP_ACCESS_LOST;
    if (!eng->encoder || !drain_late_picture(eng, 50)) {
        static uint64_t last_enc_err_us = 0;
        uint64_t now = qr_win_now_us();
        if (now - last_enc_err_us >= 2000000ULL) {
            last_enc_err_us = now;
            fprintf(stderr, "[server] capture skipped: encoder=%p pending=%p\n", eng->encoder, eng->pending_input);
        }
        return QR_CAP_ERROR;
    }
    if (out_cursor) memset(out_cursor, 0, sizeof(*out_cursor));
    if (eng->bitstream_locked) qr_engine_unlock_bitstream(eng);

    uint64_t t0 = qpc_now_us(eng->qpc_freq);

    DXGI_OUTDUPL_FRAME_INFO fi;
    memset(&fi, 0, sizeof(fi));
    IDXGIResource *res = NULL;
    HRESULT hr = IDXGIOutputDuplication_AcquireNextFrame(eng->dupl, timeout_ms, &fi, &res);
    if (hr == DXGI_ERROR_WAIT_TIMEOUT) {
        if (!force_idr || !eng->staging_valid) return QR_CAP_TIMEOUT;
        // On forced IDR (e.g. fresh client connect), re-encode the last staging texture!
    } else if (hr == DXGI_ERROR_ACCESS_LOST ||
               hr == E_ACCESSDENIED ||
               hr == DXGI_ERROR_SESSION_DISCONNECTED ||
               hr == DXGI_ERROR_INVALID_CALL) {
        static uint64_t last_al_us = 0;
        uint64_t now = qr_win_now_us();
        if (hr != DXGI_ERROR_ACCESS_LOST && now - last_al_us >= 2000000ULL) {
            last_al_us = now;
            fprintf(stderr, "[server] AcquireNextFrame lost/invalid: 0x%08lx -> reacquire\n", (unsigned long)hr);
        }
        return QR_CAP_ACCESS_LOST;
    } else if (FAILED(hr)) {
        static uint64_t last_hr_us = 0;
        uint64_t now = qr_win_now_us();
        if (now - last_hr_us >= 2000000ULL) {
            last_hr_us = now;
            fprintf(stderr, "[server] AcquireNextFrame failed: 0x%08lx\n", (unsigned long)hr);
        }
        return QR_CAP_ERROR;
    } else {
        if (out_cursor) extract_cursor(eng, &fi, out_cursor);

        // Cursor-only change optimization: skip video encode completely!
        if (fi.AccumulatedFrames == 0 && !force_idr) {
            if (res) IDXGIResource_Release(res);
            IDXGIOutputDuplication_ReleaseFrame(eng->dupl);
            if (out_cursor && (out_cursor->pos_changed || out_cursor->shape_changed)) {
                return QR_CAP_OK_CURSOR_ONLY;
            }
            return QR_CAP_TIMEOUT;
        }

        if (!res) {
            IDXGIOutputDuplication_ReleaseFrame(eng->dupl);
            if (!force_idr || !eng->staging_valid) {
                if (out_cursor && (out_cursor->pos_changed || out_cursor->shape_changed)) {
                    return QR_CAP_OK_CURSOR_ONLY;
                }
                return QR_CAP_TIMEOUT;
            }
            // Fall through to re-encode existing staging texture as forced IDR
        } else {
            ID3D11Texture2D *frame_tex = NULL;
            hr = IDXGIResource_QueryInterface(res, &QR_IID_ID3D11Texture2D, (void **)&frame_tex);
            IDXGIResource_Release(res);
            if (FAILED(hr) || !frame_tex) {
                IDXGIOutputDuplication_ReleaseFrame(eng->dupl);
                static uint64_t last_qi_us = 0;
                uint64_t now = qr_win_now_us();
                if (now - last_qi_us >= 2000000ULL) {
                    last_qi_us = now;
                    fprintf(stderr, "[server] QueryInterface(ID3D11Texture2D) failed: 0x%08lx\n", (unsigned long)hr);
                }
                return QR_CAP_ERROR;
            }

            D3D11_TEXTURE2D_DESC desc;
            ID3D11Texture2D_GetDesc(frame_tex, &desc);
            if (desc.Width != eng->width || desc.Height != eng->height ||
                desc.Format != DXGI_FORMAT_B8G8R8A8_UNORM) {
                eng->staging_valid = false;
                ID3D11Texture2D_Release(frame_tex);
                IDXGIOutputDuplication_ReleaseFrame(eng->dupl);
                static uint64_t last_mode_us = 0;
                uint64_t now = qr_win_now_us();
                if (now - last_mode_us >= 2000000ULL) {
                    last_mode_us = now;
                    fprintf(stderr, "[server] Display mode mismatch: got %ux%u fmt=%u (expected %ux%u)\n",
                            desc.Width, desc.Height, (unsigned)desc.Format, eng->width, eng->height);
                }
                return QR_CAP_ERROR;
            }
            // Fast VRAM-to-VRAM DMA copy (~10 us on RTX 3080), Flush immediately so high-priority
            // WDDM GPU queue preempts heavy 3D games instead of sitting batched!
            ID3D11DeviceContext_CopyResource(eng->d3d_ctx, (ID3D11Resource *)eng->staging_tex, (ID3D11Resource *)frame_tex);
            ID3D11DeviceContext_Flush(eng->d3d_ctx);
            eng->staging_valid = true;
            ID3D11Texture2D_Release(frame_tex);
            IDXGIOutputDuplication_ReleaseFrame(eng->dupl);
        }
    }

    uint64_t t1 = qpc_now_us(eng->qpc_freq);

    // Map registered D3D11 texture -> NVENC
    NV_ENC_MAP_INPUT_RESOURCE map;
    memset(&map, 0, sizeof(map));
    map.version            = NV_ENC_MAP_INPUT_RESOURCE_VER;
    map.registeredResource = eng->reg_res;
    NVENCSTATUS st = eng->nv.nvEncMapInputResource(eng->encoder, &map);
    if (st != NV_ENC_SUCCESS) {
        fprintf(stderr, "[server] nvEncMapInputResource failed: %d\n", (int)st);
        return QR_CAP_ERROR;
    }

    NV_ENC_PIC_PARAMS pic;
    memset(&pic, 0, sizeof(pic));
    pic.version        = NV_ENC_PIC_PARAMS_VER;
    pic.inputWidth     = eng->width;
    pic.inputHeight    = eng->height;
    pic.inputPitch     = eng->width;
    pic.inputBuffer    = map.mappedResource;
    pic.bufferFmt      = map.mappedBufferFmt;
    pic.outputBitstream = eng->bitstream_buf;
    pic.completionEvent = eng->completion_event;
    pic.pictureStruct  = NV_ENC_PIC_STRUCT_FRAME;
    pic.frameIdx       = eng->frame_idx++;
    if (force_idr || eng->frame_idx == 1) {
        pic.encodePicFlags = NV_ENC_PIC_FLAG_FORCEIDR | NV_ENC_PIC_FLAG_OUTPUT_SPSPPS;
    }

    st = eng->nv.nvEncEncodePicture(eng->encoder, &pic);
    if (st != NV_ENC_SUCCESS) {
        eng->nv.nvEncUnmapInputResource(eng->encoder, map.mappedResource);
        fprintf(stderr, "[server] nvEncEncodePicture failed: %d\n", (int)st);
        return QR_CAP_ERROR;
    }

    // Event-driven wait on NVENC hardware completion (0% CPU spin)
    if (WaitForSingleObject(eng->completion_event, 200) != WAIT_OBJECT_0) {
        eng->pending_input = map.mappedResource;
        fprintf(stderr, "[server] NVENC completion event timeout\n");
        return QR_CAP_ERROR;
    }

    NV_ENC_LOCK_BITSTREAM lock;
    memset(&lock, 0, sizeof(lock));
    lock.version         = NV_ENC_LOCK_BITSTREAM_VER;
    lock.outputBitstream = eng->bitstream_buf;
    st = eng->nv.nvEncLockBitstream(eng->encoder, &lock);
    eng->nv.nvEncUnmapInputResource(eng->encoder, map.mappedResource);

    if (st != NV_ENC_SUCCESS) {
        fprintf(stderr, "[server] nvEncLockBitstream failed: %d\n", (int)st);
        return QR_CAP_ERROR;
    }
    eng->bitstream_locked = true;

    uint64_t t2 = qpc_now_us(eng->qpc_freq);

    out_frame->bitstream     = (const uint8_t *)lock.bitstreamBufferPtr;
    out_frame->bitstream_len = lock.bitstreamSizeInBytes;
    out_frame->capture_us    = (uint32_t)(t1 - t0);
    out_frame->encode_us     = (uint32_t)(t2 - t1);
    out_frame->is_idr        = (lock.pictureType == NV_ENC_PIC_TYPE_IDR);
    return QR_CAP_OK_FRAME;
}

void qr_engine_unlock_bitstream(QrServerEngine *eng) {
    if (!eng || !eng->bitstream_locked) return;
    eng->nv.nvEncUnlockBitstream(eng->encoder, eng->bitstream_buf);
    eng->bitstream_locked = false;
}

QrCaptureStatus qr_engine_encode_current_staging(QrServerEngine *eng, bool force_idr, QrEncodedFrame *out_frame) {
    if (!eng || !eng->encoder || !eng->staging_valid || !drain_late_picture(eng, 50)) return QR_CAP_ERROR;
    if (eng->bitstream_locked) qr_engine_unlock_bitstream(eng);

    uint64_t t1 = qpc_now_us(eng->qpc_freq);
    NV_ENC_MAP_INPUT_RESOURCE map;
    memset(&map, 0, sizeof(map));
    map.version            = NV_ENC_MAP_INPUT_RESOURCE_VER;
    map.registeredResource = eng->reg_res;
    if (eng->nv.nvEncMapInputResource(eng->encoder, &map) != NV_ENC_SUCCESS) return QR_CAP_ERROR;

    NV_ENC_PIC_PARAMS pic;
    memset(&pic, 0, sizeof(pic));
    pic.version         = NV_ENC_PIC_PARAMS_VER;
    pic.inputWidth      = eng->width;
    pic.inputHeight     = eng->height;
    pic.inputPitch      = eng->width;
    pic.inputBuffer     = map.mappedResource;
    pic.bufferFmt       = map.mappedBufferFmt;
    pic.outputBitstream = eng->bitstream_buf;
    pic.completionEvent = eng->completion_event;
    pic.pictureStruct   = NV_ENC_PIC_STRUCT_FRAME;
    pic.frameIdx        = eng->frame_idx++;
    if (force_idr || eng->frame_idx == 1) {
        pic.encodePicFlags = NV_ENC_PIC_FLAG_FORCEIDR | NV_ENC_PIC_FLAG_OUTPUT_SPSPPS;
    }

    if (eng->nv.nvEncEncodePicture(eng->encoder, &pic) != NV_ENC_SUCCESS) {
        eng->nv.nvEncUnmapInputResource(eng->encoder, map.mappedResource);
        return QR_CAP_ERROR;
    }
    if (WaitForSingleObject(eng->completion_event, 200) != WAIT_OBJECT_0) {
        eng->pending_input = map.mappedResource;
        return QR_CAP_ERROR;
    }

    NV_ENC_LOCK_BITSTREAM lock;
    memset(&lock, 0, sizeof(lock));
    lock.version         = NV_ENC_LOCK_BITSTREAM_VER;
    lock.outputBitstream = eng->bitstream_buf;
    NVENCSTATUS st = eng->nv.nvEncLockBitstream(eng->encoder, &lock);
    eng->nv.nvEncUnmapInputResource(eng->encoder, map.mappedResource);
    if (st != NV_ENC_SUCCESS) return QR_CAP_ERROR;
    eng->bitstream_locked = true;

    out_frame->bitstream     = (const uint8_t *)lock.bitstreamBufferPtr;
    out_frame->bitstream_len = lock.bitstreamSizeInBytes;
    out_frame->capture_us    = 0;
    out_frame->encode_us     = (uint32_t)(qpc_now_us(eng->qpc_freq) - t1);
    out_frame->is_idr        = (lock.pictureType == NV_ENC_PIC_TYPE_IDR);
    return QR_CAP_OK_FRAME;
}

void qr_win_boost_input_thread(void) {
    DWORD task_idx = 0;
    HANDLE av = AvSetMmThreadCharacteristicsA("Pro Audio", &task_idx);
    if (av) {
        AvSetMmThreadPriority(av, AVRT_PRIORITY_CRITICAL);
    }
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    SetThreadPriorityBoost(GetCurrentThread(), FALSE);
}

void qr_win_wake_display(void) {
    // Wake monitor out of Windows Display Sleep (VIDEOIDLE / Lock-screen DPMS) and nudge DWM to emit a fresh frame
    SetThreadExecutionState(ES_DISPLAY_REQUIRED | ES_SYSTEM_REQUIRED);
    qr_win_switch_input_desktop();

    // Non-blocking monitor power-on broadcast (returns immediately without waiting on hung windows)
    SendNotifyMessageA(HWND_BROADCAST, WM_SYSCOMMAND, SC_MONITORPOWER, (LPARAM)-1);

    // Send a single non-zero 1px mouse nudge alternating +/-1 across calls.
    // (A single batched +1/-1 SendInput(2) has net delta 0 and is ignored by Win11 VIDEOIDLE!)
    static volatile LONG wake_toggle = 0;
    LONG step = (InterlockedIncrement(&wake_toggle) & 1) ? 1 : -1;
    INPUT in;
    memset(&in, 0, sizeof(in));
    in.type       = INPUT_MOUSE;
    in.mi.dx      = step;
    in.mi.dy      = 0;
    in.mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_MOVE_NOCOALESCE;
    SendInput(1, &in, sizeof(INPUT));

    // Gently invalidate desktop (no erase) so a completely static Lock/Desktop screen composes a DXGI frame
    InvalidateRect(NULL, NULL, FALSE);
}

void qr_win_set_display_awake(bool awake) {
    if (awake) {
        SetThreadExecutionState(ES_CONTINUOUS | ES_DISPLAY_REQUIRED | ES_SYSTEM_REQUIRED);
    } else {
        SetThreadExecutionState(ES_CONTINUOUS);
    }
}

void qr_win_sleep_us(uint32_t us) {
    if (us == 0) return;
    // High-resolution Waitable Timer (zero CPU spin, ~0.5ms accuracy on Win11)
    static __thread HANDLE h_timer = NULL;
    if (!h_timer) {
        h_timer = CreateWaitableTimerExA(NULL, NULL, 0x00000002 /* CREATE_WAITABLE_TIMER_HIGH_RESOLUTION */, TIMER_ALL_ACCESS);
        if (!h_timer) h_timer = CreateWaitableTimerA(NULL, TRUE, NULL);
    }
    if (h_timer) {
        LARGE_INTEGER due;
        due.QuadPart = -((LONGLONG)us * 10LL);
        if (SetWaitableTimer(h_timer, &due, 0, NULL, NULL, FALSE)) {
            WaitForSingleObject(h_timer, 50);
            return;
        }
    }
    Sleep((us + 999) / 1000);
}

// ---------------------------------------------------------------------------
// Input Injection (Win32 SendInput with auto desktop re-attach on switch)
// ---------------------------------------------------------------------------

static void send_input_checked(INPUT *in) {
    if (SendInput(1, in, sizeof(INPUT)) == 1) return;
    // Desktop may have switched (Default <-> Winlogon <-> UAC): re-attach & retry once!
    if (qr_win_switch_input_desktop()) {
        if (SendInput(1, in, sizeof(INPUT)) == 1) return;
    }
    static uint32_t err_count = 0;
    if (err_count < 10) {
        err_count++;
        fprintf(stderr, "[server] SendInput failed (type=%lu, err=%lu)\n", (unsigned long)in->type, GetLastError());
    }
}

void qr_win_inject_mouse_abs(int32_t norm_x, int32_t norm_y) {
    INPUT in;
    memset(&in, 0, sizeof(in));
    in.type       = INPUT_MOUSE;
    in.mi.dx      = norm_x;
    in.mi.dy      = norm_y;
    in.mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE;
    send_input_checked(&in);
}

void qr_win_inject_mouse_rel(int32_t dx, int32_t dy) {
    INPUT in;
    memset(&in, 0, sizeof(in));
    in.type       = INPUT_MOUSE;
    in.mi.dx      = dx;
    in.mi.dy      = dy;
    in.mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_MOVE_NOCOALESCE;
    send_input_checked(&in);
}

void qr_win_inject_mouse_button(uint16_t button_mask, bool down) {
    qr_win_inject_mouse_button_at(button_mask, down, false, 0, 0);
}

void qr_win_inject_mouse_button_at(uint16_t button_mask, bool down, bool has_abs, int32_t norm_x, int32_t norm_y) {
    DWORD btn_flag = 0;
    DWORD mouse_data = 0;
    if (button_mask & 1)       btn_flag = down ? MOUSEEVENTF_LEFTDOWN   : MOUSEEVENTF_LEFTUP;
    else if (button_mask & 2)  btn_flag = down ? MOUSEEVENTF_RIGHTDOWN  : MOUSEEVENTF_RIGHTUP;
    else if (button_mask & 4)  btn_flag = down ? MOUSEEVENTF_MIDDLEDOWN : MOUSEEVENTF_MIDDLEUP;
    else if (button_mask & 8)  { btn_flag = down ? MOUSEEVENTF_XDOWN : MOUSEEVENTF_XUP; mouse_data = XBUTTON1; }
    else if (button_mask & 16) { btn_flag = down ? MOUSEEVENTF_XDOWN : MOUSEEVENTF_XUP; mouse_data = XBUTTON2; }
    else return;
    if (has_abs) {
        INPUT ins[2];
        memset(ins, 0, sizeof(ins));
        ins[0].type         = INPUT_MOUSE;
        ins[0].mi.dx        = norm_x;
        ins[0].mi.dy        = norm_y;
        ins[0].mi.dwFlags   = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE;
        ins[1].type         = INPUT_MOUSE;
        ins[1].mi.dwFlags   = btn_flag;
        ins[1].mi.mouseData = mouse_data;
        if (SendInput(2, ins, sizeof(INPUT)) == 2) return;
        if (qr_win_switch_input_desktop()) {
            if (SendInput(2, ins, sizeof(INPUT)) == 2) return;
        }
        static uint32_t err_count = 0;
        if (err_count < 10) {
            err_count++;
            fprintf(stderr, "[server] SendInput(2) failed (err=%lu)\n", GetLastError());
        }
    } else {
        INPUT in;
        memset(&in, 0, sizeof(in));
        in.type         = INPUT_MOUSE;
        in.mi.dwFlags   = btn_flag;
        in.mi.mouseData = mouse_data;
        send_input_checked(&in);
    }
}

void qr_win_inject_mouse_wheel(int32_t delta_y, int32_t delta_x) {
    if (delta_y != 0) {
        INPUT in;
        memset(&in, 0, sizeof(in));
        in.type         = INPUT_MOUSE;
        in.mi.dwFlags   = MOUSEEVENTF_WHEEL;
        in.mi.mouseData = (DWORD)delta_y;
        send_input_checked(&in);
    }
    if (delta_x != 0) {
        INPUT in;
        memset(&in, 0, sizeof(in));
        in.type         = INPUT_MOUSE;
        in.mi.dwFlags   = MOUSEEVENTF_HWHEEL;
        in.mi.mouseData = (DWORD)delta_x;
        send_input_checked(&in);
    }
}

void qr_win_inject_key_scancode(uint16_t scancode, bool extended, bool down) {
    INPUT in;
    memset(&in, 0, sizeof(in));
    in.type       = INPUT_KEYBOARD;
    in.ki.wScan   = scancode;
    in.ki.dwFlags = KEYEVENTF_SCANCODE | (extended ? KEYEVENTF_EXTENDEDKEY : 0) | (down ? 0 : KEYEVENTF_KEYUP);
    send_input_checked(&in);
}

bool qr_win_get_cursor_info(int16_t *out_x, int16_t *out_y, bool *out_visible) {
    POINT pt;
    if (!GetCursorPos(&pt)) return false;
    if (out_x) *out_x = (int16_t)pt.x;
    if (out_y) *out_y = (int16_t)pt.y;
    if (out_visible) {
        CURSORINFO ci;
        ci.cbSize = sizeof(ci);
        // On Win11 with SendInput-only motion, flags can be 0 while cursor is still active
        if (GetCursorInfo(&ci)) {
            *out_visible = ((ci.flags & CURSOR_SHOWING) != 0) || (ci.hCursor != NULL) || (ci.flags == 0);
        } else {
            *out_visible = true;
        }
    }
    return true;
}

void qr_win_note_mouse_motion(void) {
    if (InterlockedCompareExchange(&g_dxgi_cur_visible, 0, 0) == 0) {
        LONG v = InterlockedIncrement(&g_hidden_motion_streak);
        if (v > 64) InterlockedExchange(&g_hidden_motion_streak, 64);
    } else {
        InterlockedExchange(&g_hidden_motion_streak, 0);
    }
}

bool qr_win_is_cursor_locked(void) {
    int scr_w = GetSystemMetrics(SM_CXSCREEN);
    int scr_h = GetSystemMetrics(SM_CYSCREEN);
    if (scr_w <= 0) scr_w = 1680;
    if (scr_h <= 0) scr_h = 1050;

    bool dxgi_hidden = (InterlockedCompareExchange(&g_dxgi_cur_visible, 0, 0) == 0);

    RECT clip;
    if (GetClipCursor(&clip)) {
        int cw = clip.right - clip.left;
        int ch = clip.bottom - clip.top;
        // 1. Tiny center-pin lock box (Unity, Unreal, Source, Minecraft, VRChat, etc.)
        if (cw > 0 && ch > 0 && cw <= 64 && ch <= 64) {
            return true;
        }
        // 2. Window/viewport ClipCursor strictly smaller than full screen AND DXGI GPU cursor hidden
        if (cw > 0 && ch > 0 && (cw < scr_w - 8 || ch < scr_h - 8) && dxgi_hidden) {
            return true;
        }
    }

    // 3. Borderless/Fullscreen 3D game (e.g. VRChat): DXGI GPU cursor stays hidden across >=3
    //    mouse motion inputs while a fullscreen window is focused. (On desktop, DWM immediately
    //    restores DXGI cursor visibility on the first mouse motion -> zero false positives!)
    if (dxgi_hidden && InterlockedCompareExchange(&g_hidden_motion_streak, 0, 0) >= 3) {
        HWND fg = GetForegroundWindow();
        if (fg) {
            RECT wr;
            if (GetWindowRect(fg, &wr)) {
                int ww = wr.right - wr.left;
                int wh = wr.bottom - wr.top;
                if (ww >= (scr_w * 90) / 100 && wh >= (scr_h * 90) / 100) {
                    return true;
                }
            }
        }
    }
    return false;
}

// ---------------------------------------------------------------------------
// Minimal Winsock2 UDP Wrapper
// ---------------------------------------------------------------------------

struct QrUdpSocket {
    SOCKET          s;
    LPFN_WSASENDMSG wsa_sendmsg;
    bool            uso_tried;
    bool            uso_supported;
};

QrUdpSocket *qr_udp_bind(uint16_t port) {
    static bool wsa_init = false;
    if (!wsa_init) {
        WSADATA wd;
        if (WSAStartup(MAKEWORD(2, 2), &wd) != 0) return NULL;
        wsa_init = true;
    }

    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) return NULL;

    int buf_sz = 4 * 1024 * 1024;
    setsockopt(s, SOL_SOCKET, SO_SNDBUF, (const char *)&buf_sz, sizeof(buf_sz));
    setsockopt(s, SOL_SOCKET, SO_RCVBUF, (const char *)&buf_sz, sizeof(buf_sz));

    // Disable ICMP Port Unreachable WSAECONNRESET errors on UDP
    DWORD bytes_ret = 0;
    BOOL new_behavior = FALSE;
    WSAIoctl(s, SIO_UDP_CONNRESET, &new_behavior, sizeof(new_behavior), NULL, 0, &bytes_ret, NULL, NULL);

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family      = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port        = htons(port);

    if (bind(s, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        closesocket(s);
        return NULL;
    }

    // Set non-blocking mode so batch drain (timeout_ms == 0) skips select() syscall overhead!
    u_long nb = 1;
    ioctlsocket(s, FIONBIO, &nb);

    QrUdpSocket *u = (QrUdpSocket *)calloc(1, sizeof(QrUdpSocket));
    u->s = s;
    GUID sendmsg_guid = WSAID_WSASENDMSG;
    DWORD out_bytes = 0;
    if (WSAIoctl(s, SIO_GET_EXTENSION_FUNCTION_POINTER, &sendmsg_guid, sizeof(sendmsg_guid),
                 &u->wsa_sendmsg, sizeof(u->wsa_sendmsg), &out_bytes, NULL, NULL) != 0) {
        u->wsa_sendmsg = NULL;
    }
    return u;
}

void qr_udp_close(QrUdpSocket *sock) {
    if (!sock) return;
    closesocket(sock->s);
    free(sock);
}

int32_t qr_udp_recv_from(QrUdpSocket *sock, uint8_t *buf, uint32_t cap, uint32_t timeout_ms, QrPeerAddr *out_peer) {
    if (timeout_ms > 0) {
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(sock->s, &rfds);
        struct timeval tv;
        tv.tv_sec  = (long)(timeout_ms / 1000);
        tv.tv_usec = (long)((timeout_ms % 1000) * 1000);
        int r = select(0, &rfds, NULL, NULL, &tv);
        if (r <= 0) return 0;
    }

    struct sockaddr_in from;
    int from_len = sizeof(from);
    int n = recvfrom(sock->s, (char *)buf, (int)cap, 0, (struct sockaddr *)&from, &from_len);
    if (n <= 0) return 0;
    if (out_peer) {
        out_peer->ipv4_be = from.sin_addr.s_addr;
        out_peer->port_be = from.sin_port;
    }
    return (int32_t)n;
}

int32_t qr_udp_send_to(QrUdpSocket *sock, const uint8_t *buf, uint32_t len, const QrPeerAddr *peer) {
    struct sockaddr_in to;
    memset(&to, 0, sizeof(to));
    to.sin_family      = AF_INET;
    to.sin_addr.s_addr = peer->ipv4_be;
    to.sin_port        = peer->port_be;
    return (int32_t)sendto(sock->s, (const char *)buf, (int)len, 0, (struct sockaddr *)&to, sizeof(to));
}

int32_t qr_udp_send_uso_batch(QrUdpSocket *sock, const uint8_t *buf, uint32_t pkt_len, uint32_t pkt_count, const QrPeerAddr *peer) {
    if (!sock || !buf || pkt_len == 0 || pkt_count == 0 || !peer) return -1;
    if (pkt_count == 1) return qr_udp_send_to(sock, buf, pkt_len, peer);

    struct sockaddr_in to;
    memset(&to, 0, sizeof(to));
    to.sin_family      = AF_INET;
    to.sin_addr.s_addr = peer->ipv4_be;
    to.sin_port        = peer->port_be;

    if (sock->wsa_sendmsg && (!sock->uso_tried || sock->uso_supported)) {
        WSABUF wbuf;
        wbuf.buf = (CHAR *)buf;
        wbuf.len = pkt_len * pkt_count;

        char ctrl_buf[WSA_CMSG_SPACE(sizeof(DWORD))];
        memset(ctrl_buf, 0, sizeof(ctrl_buf));

        WSAMSG msg;
        memset(&msg, 0, sizeof(msg));
        msg.name        = (LPSOCKADDR)&to;
        msg.namelen     = sizeof(to);
        msg.lpBuffers   = &wbuf;
        msg.dwBufferCount = 1;
        msg.Control.buf = ctrl_buf;
        msg.Control.len = sizeof(ctrl_buf);

        WSACMSGHDR *cmsg = WSA_CMSG_FIRSTHDR(&msg);
        cmsg->cmsg_level = IPPROTO_UDP;
        cmsg->cmsg_type  = UDP_SEND_MSG_SIZE;
        cmsg->cmsg_len   = WSA_CMSG_LEN(sizeof(DWORD));
        *(DWORD *)WSA_CMSG_DATA(cmsg) = (DWORD)pkt_len;

        DWORD sent = 0;
        if (sock->wsa_sendmsg(sock->s, &msg, 0, &sent, NULL, NULL) == 0) {
            if (!sock->uso_tried) {
                sock->uso_tried = true;
                sock->uso_supported = true;
                fprintf(stderr, "[server] Windows USO (UDP_SEND_MSG_SIZE) active: 1-syscall segmented bursts!\n");
            }
            if (sent >= wbuf.len) return (int32_t)sent;
            // Partial USO send: transmit any remaining complete segments via per-packet sendto
            uint32_t done_pkts = sent / pkt_len;
            int32_t total_partial = (int32_t)sent;
            for (uint32_t i = done_pkts; i < pkt_count; i++) {
                int r = sendto(sock->s, (const char *)(buf + (size_t)i * pkt_len), (int)pkt_len, 0, (struct sockaddr *)&to, sizeof(to));
                if (r > 0) total_partial += r;
            }
            return total_partial;
        }
        int werr = WSAGetLastError();
        if (!sock->uso_tried) {
            sock->uso_tried = true;
            sock->uso_supported = false;
            fprintf(stderr, "[server] Windows USO unavailable on this interface (err=%d); using per-packet sendto\n", werr);
        } else if (werr == WSAEWOULDBLOCK) {
            qr_win_sleep_us(50);
        }
    }

    int32_t total = 0;
    uint32_t failed = 0;
    for (uint32_t i = 0; i < pkt_count; i++) {
        int r = sendto(sock->s, (const char *)(buf + (size_t)i * pkt_len), (int)pkt_len, 0, (struct sockaddr *)&to, sizeof(to));
        if (r < 0 && WSAGetLastError() == WSAEWOULDBLOCK) {
            qr_win_sleep_us(50);
            r = sendto(sock->s, (const char *)(buf + (size_t)i * pkt_len), (int)pkt_len, 0, (struct sockaddr *)&to, sizeof(to));
        }
        if (r > 0) total += r;
        else failed++;
    }
    return (failed == pkt_count) ? -1 : total;
}

bool qr_udp_parse_ipv4(const char *ipv4_str, uint16_t port, QrPeerAddr *out_peer) {
    if (!ipv4_str || !out_peer) return false;
    struct in_addr addr;
    if (inet_pton(AF_INET, ipv4_str, &addr) != 1) return false;
    out_peer->ipv4_be = addr.s_addr;
    out_peer->port_be = htons(port);
    return true;
}
