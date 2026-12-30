/*
 * fastcontrol: Native Windows Zero-Copy D3D11 + DXGI Desktop Duplication Capture Pipeline
 * Targets 60-144 FPS with < 5 ms GPU capture+encode on NVIDIA GTX 1660 Ti (zero CPU copy),
 * GPU VideoProcessor crop/scale/NV12 when needed, fast DXGI_ERROR_ACCESS_LOST recovery,
 * and strict 0.0% idle dormancy when no client is connected.
 *
 * Copyright (c) 2026 Siraj Qazi
 * MIT License
 */

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <audioclient.h>
#include <avrt.h>
#include <d3d11.h>
#include <d3d11_1.h>
#include <dxgi1_2.h>
#include <endpointvolume.h>
#include <mmdeviceapi.h>
#include <mmsystem.h>
#include <objbase.h>
#include <process.h>
#include <propsys.h>

#include "md_win_internal.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwctype>
#include <string>
#include <vector>

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

template <typename T>
static void safe_release(T *&p) {
    if (p != nullptr) {
        p->Release();
        p = nullptr;
    }
}

static uint16_t align_even_u16(double val, uint16_t min_v, uint16_t max_v) {
    if (val < (double)min_v) val = (double)min_v;
    if (val > (double)max_v) val = (double)max_v;
    uint16_t u = (uint16_t)(val + 0.5);
    u = (uint16_t)(u & ~1u);
    if (u < min_v) u = (uint16_t)((min_v + 1u) & ~1u);
    if (u > max_v) u = (uint16_t)(max_v & ~1u);
    return u;
}

static uint16_t clamp_win_fps(uint32_t fps) {
    if (fps < 10u) return 10u;
    if (fps > 144u) return 144u;
    return (uint16_t)fps;
}

static uint32_t clamp_win_kbps(uint32_t kbps) {
    if (kbps < 500u) return 500u;
    if (kbps > 65000u) return 65000u;
    return kbps;
}

static HANDLE create_high_res_timer(void) {
    typedef HANDLE (WINAPI *PFN_CreateWaitableTimerExW)(
        LPSECURITY_ATTRIBUTES, LPCWSTR, DWORD, DWORD);
    HMODULE k32 = GetModuleHandleW(L"kernel32.dll");
    if (k32 != nullptr) {
        auto fn = reinterpret_cast<PFN_CreateWaitableTimerExW>(
            reinterpret_cast<void *>(GetProcAddress(k32, "CreateWaitableTimerExW")));
        if (fn != nullptr) {
            HANDLE h = fn(nullptr, nullptr,
                          CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                          TIMER_ALL_ACCESS);
            if (h != nullptr) {
                return h;
            }
        }
    }
    return CreateWaitableTimerW(nullptr, FALSE, nullptr);
}

static void boost_gpu_priority(ID3D11Device *dev) {
    if (!dev) return;
    IDXGIDevice *dxgi_dev = nullptr;
    if (SUCCEEDED(dev->QueryInterface(__uuidof(IDXGIDevice),
                                      reinterpret_cast<void **>(&dxgi_dev))) &&
        dxgi_dev != nullptr) {
        (void)dxgi_dev->SetGPUThreadPriority(7);
        dxgi_dev->Release();
    }
}

static void enable_multithread_protect(ID3D11Device *dev) {
    if (!dev) return;
    ID3D10Multithread *mt = nullptr;
    if (SUCCEEDED(dev->QueryInterface(__uuidof(ID3D10Multithread),
                                      reinterpret_cast<void **>(&mt))) &&
        mt != nullptr) {
        mt->SetMultithreadProtected(TRUE);
        mt->Release();
    }
}

struct CaptureGpuResources {
    /* Capture adapter + device (owns primary IDXGIOutput1) */
    IDXGIFactory1 *factory = nullptr;
    IDXGIAdapter1 *cap_adapter = nullptr;
    IDXGIOutput1 *output1 = nullptr;
    RECT output_rect{0, 0, 1920, 1080};
    uint16_t desk_w = 1920u;
    uint16_t desk_h = 1080u;

    ID3D11Device *cap_dev = nullptr;
    ID3D11DeviceContext *cap_ctx = nullptr;
    IDXGIOutputDuplication *dupl = nullptr;

    /* Encoder adapter + device (identical to cap_dev on single/MUX GPU; NVIDIA dGPU on Optimus) */
    ID3D11Device *enc_dev = nullptr;
    ID3D11DeviceContext *enc_ctx = nullptr;
    bool cross_adapter = false;

    /* Persistent capture BGRA surface (pristine desktop) + hardware-cursor composited copy */
    ID3D11Texture2D *bgra_copy_tex = nullptr;
    ID3D11Texture2D *cursor_composited_tex = nullptr;
    ID3D11Texture2D *patch_staging_tex = nullptr;
    uint32_t patch_w = 0u;
    uint32_t patch_h = 0u;
    std::vector<uint8_t> cursor_shape_buf;
    DXGI_OUTDUPL_POINTER_SHAPE_INFO cursor_shape_info{};
    POINT cursor_pos{0, 0};
    bool cursor_visible = false;
    bool has_cursor_shape = false;
    bool cursor_composited_dirty = true;
    bool has_cached_frame = false;

    /* GPU VideoProcessor (used for scaling, window cropping, or NV12 conversion for MFT/cross-GPU) */
    ID3D11VideoDevice *video_dev = nullptr;
    ID3D11VideoContext *video_ctx = nullptr;
    ID3D11VideoProcessorEnumerator *vp_enum = nullptr;
    ID3D11VideoProcessor *vp = nullptr;
    ID3D11VideoProcessorInputView *vp_in_view = nullptr;
    ID3D11VideoProcessorOutputView *vp_out_view = nullptr;
    ID3D11Texture2D *nv12_tex = nullptr;

    /* Cross-adapter bridge (Optimus hybrid laptops only) */
    ID3D11Texture2D *shared_enc_tex = nullptr;
    IDXGIKeyedMutex *cap_keyed_mutex = nullptr;
    IDXGIKeyedMutex *enc_keyed_mutex = nullptr;
    ID3D11Texture2D *bridge_staging = nullptr;
    ID3D11Texture2D *enc_upload_tex = nullptr;
    DXGI_FORMAT enc_surface_fmt = DXGI_FORMAT_NV12;
    bool copy_bgra_direct = false;

    /* Client-side 0 ms hardware cursor tracking */
    uint32_t last_sent_cursor_hash = 0u;
    bool last_sent_cursor_vis = false;
    bool has_sent_cursor = false;

    /* Hardware encoder */
    MdWinEncoder *encoder = nullptr;
    bool use_direct_bgra = false;
    bool bgra_verified = false;

    /* Effective output geometry */
    uint16_t out_w = 1920u;
    uint16_t out_h = 1080u;
    RECT src_rect{0, 0, 1920, 1080};
    bool effective_cropped = false;
    uint32_t effective_wid = 0u;

    void release_vp_and_encoder(void) {
        if (encoder != nullptr) {
            md_win_encoder_destroy(encoder);
            encoder = nullptr;
        }
        safe_release(enc_upload_tex);
        safe_release(bridge_staging);
        safe_release(enc_keyed_mutex);
        safe_release(cap_keyed_mutex);
        safe_release(shared_enc_tex);
        safe_release(vp_out_view);
        safe_release(vp_in_view);
        safe_release(nv12_tex);
        safe_release(vp);
        safe_release(vp_enum);
        safe_release(video_ctx);
        safe_release(video_dev);
        use_direct_bgra = false;
        copy_bgra_direct = false;
        enc_surface_fmt = DXGI_FORMAT_NV12;
        bgra_verified = false;
    }

    void release_all(void) {
        release_vp_and_encoder();
        safe_release(patch_staging_tex);
        safe_release(cursor_composited_tex);
        safe_release(bgra_copy_tex);
        safe_release(dupl);
        if (enc_ctx != nullptr && enc_ctx != cap_ctx) {
            enc_ctx->ClearState();
            enc_ctx->Flush();
        }
        if (cap_ctx != nullptr) {
            cap_ctx->ClearState();
            cap_ctx->Flush();
        }
        safe_release(enc_ctx);
        safe_release(enc_dev);
        safe_release(cap_ctx);
        safe_release(cap_dev);
        safe_release(output1);
        safe_release(cap_adapter);
        safe_release(factory);
        patch_w = 0u;
        patch_h = 0u;
        cursor_shape_buf.clear();
        std::memset(&cursor_shape_info, 0, sizeof(cursor_shape_info));
        cursor_pos = POINT{0, 0};
        cursor_visible = false;
        has_cursor_shape = false;
        cursor_composited_dirty = true;
        cross_adapter = false;
        has_cached_frame = false;
    }
};

struct MdCapturePipeline {
    CRITICAL_SECTION lock;
    CRITICAL_SECTION audio_sync_lock;
    HANDLE stop_event = nullptr;
    HANDLE wake_event = nullptr;
    HANDLE ready_event = nullptr;
    HANDLE op_done_event = nullptr;
    HANDLE worker_thread = nullptr;

    MdEncodedFrameCallback cb = nullptr;
    void *cb_ctx = nullptr;

    /* Requested config (protected by lock) */
    MdVideoCodec codec = MD_CODEC_HEVC;
    uint16_t target_width = 0u;
    uint16_t target_height = 0u;
    uint16_t fps = 60u;
    uint32_t bitrate_kbps = 65000u;
    uint32_t focus_window_id = 0u;
    bool crop_to_window = false;
    bool prefer_nvenc = true;
    bool chroma_444 = false;
    bool client_cursor = false;
    MdWinCursorShapeCallback cursor_cb = nullptr;
    void *cursor_cb_ctx = nullptr;
    bool capture_audio = false;
    MdWinAudioCallback audio_cb = nullptr;
    void *audio_cb_ctx = nullptr;
    HANDLE audio_thread = nullptr;
    HANDLE audio_stop_event = nullptr;
    std::atomic<uint32_t> next_audio_seq{0u};

    /* Worker startup handshake */
    MdStatus start_status = MD_ERR_IO;

    /* Lock-free atomic state */
    std::atomic<bool> running{false};
    std::atomic<bool> resources_held{false};
    std::atomic<bool> continuous_mode{false};
    std::atomic<bool> force_idr{true};
    std::atomic<bool> bitrate_dirty{false};
    std::atomic<bool> reconfig_dirty{false};
    std::atomic<bool> focus_dirty{false};
    std::atomic<bool> cursor_resend{false};
    std::atomic<uint32_t> next_frame_id{1u};

    /* Lock-free published effective state */
    std::atomic<uint32_t> eff_focus_window_id{0u};
    std::atomic<bool> eff_crop_to_window{false};
    std::atomic<int> eff_codec{(int)MD_CODEC_HEVC};
    std::atomic<int> eff_backend{(int)MD_WIN_ENC_NONE};
    std::atomic<uint16_t> eff_out_w{0u};
    std::atomic<uint16_t> eff_out_h{0u};
};

static void win_audio_sync_thread(MdCapturePipeline *pipe);

static uint32_t alloc_frame_id(MdCapturePipeline *pipe) {
    uint32_t id = pipe->next_frame_id.fetch_add(1u, std::memory_order_acq_rel);
    if (id == 0u) {
        id = pipe->next_frame_id.fetch_add(1u, std::memory_order_acq_rel);
    }
    return id;
}

static bool init_d3d_devices(CaptureGpuResources &r, bool prefer_nvenc) {
    HRESULT hr = CreateDXGIFactory1(__uuidof(IDXGIFactory1),
                                    reinterpret_cast<void **>(&r.factory));
    if (FAILED(hr) || !r.factory) {
        return false;
    }

    IDXGIAdapter1 *primary_adapter = nullptr;
    IDXGIOutput *primary_output = nullptr;
    IDXGIAdapter1 *nv_adapter = nullptr;
    bool primary_is_nv = false;

    for (UINT ai = 0u;; ++ai) {
        IDXGIAdapter1 *adapter = nullptr;
        if (FAILED(r.factory->EnumAdapters1(ai, &adapter)) || adapter == nullptr) {
            break;
        }
        DXGI_ADAPTER_DESC1 adesc{};
        adapter->GetDesc1(&adesc);
        bool is_sw = ((adesc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0u);
        bool is_nv = (!is_sw && adesc.VendorId == 0x10DEu);
        if (is_nv && nv_adapter == nullptr) {
            nv_adapter = adapter;
            nv_adapter->AddRef();
        }

        for (UINT oi = 0u;; ++oi) {
            IDXGIOutput *out = nullptr;
            if (FAILED(adapter->EnumOutputs(oi, &out)) || out == nullptr) {
                break;
            }
            DXGI_OUTPUT_DESC odesc{};
            if (SUCCEEDED(out->GetDesc(&odesc)) && odesc.AttachedToDesktop) {
                bool contains_origin = (odesc.DesktopCoordinates.left <= 0 &&
                                        odesc.DesktopCoordinates.right > 0 &&
                                        odesc.DesktopCoordinates.top <= 0 &&
                                        odesc.DesktopCoordinates.bottom > 0);
                if (primary_output == nullptr || contains_origin) {
                    safe_release(primary_output);
                    safe_release(primary_adapter);
                    primary_output = out;
                    primary_output->AddRef();
                    primary_adapter = adapter;
                    primary_adapter->AddRef();
                    r.output_rect = odesc.DesktopCoordinates;
                    primary_is_nv = is_nv;
                }
            }
            out->Release();
            if (primary_output != nullptr &&
                r.output_rect.left <= 0 && r.output_rect.right > 0 &&
                r.output_rect.top <= 0 && r.output_rect.bottom > 0) {
                break;
            }
        }
        adapter->Release();
    }

    if (!primary_adapter || !primary_output) {
        safe_release(nv_adapter);
        safe_release(primary_output);
        safe_release(primary_adapter);
        return false;
    }

    r.cap_adapter = primary_adapter;
    hr = primary_output->QueryInterface(__uuidof(IDXGIOutput1),
                                        reinterpret_cast<void **>(&r.output1));
    primary_output->Release();
    if (FAILED(hr) || !r.output1) {
        safe_release(nv_adapter);
        return false;
    }

    LONG dw = r.output_rect.right - r.output_rect.left;
    LONG dh = r.output_rect.bottom - r.output_rect.top;
    if (dw < 64 || dh < 64) {
        safe_release(nv_adapter);
        return false;
    }
    r.desk_w = (uint16_t)std::min<LONG>(dw, 8192);
    r.desk_h = (uint16_t)std::min<LONG>(dh, 4320);

    static const D3D_FEATURE_LEVEL kLevels[] = {
        D3D_FEATURE_LEVEL_11_1,
        D3D_FEATURE_LEVEL_11_0
    };
    UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
    hr = D3D11CreateDevice(r.cap_adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr, flags,
                           kLevels, 2u, D3D11_SDK_VERSION,
                           &r.cap_dev, nullptr, &r.cap_ctx);
    if (FAILED(hr)) {
        hr = D3D11CreateDevice(r.cap_adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                               D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                               kLevels, 2u, D3D11_SDK_VERSION,
                               &r.cap_dev, nullptr, &r.cap_ctx);
    }
    if (FAILED(hr) || !r.cap_dev || !r.cap_ctx) {
        safe_release(nv_adapter);
        return false;
    }
    enable_multithread_protect(r.cap_dev);
    boost_gpu_priority(r.cap_dev);

    /* Create persistent pristine desktop BGRA texture + cursor-composited copy. */
    D3D11_TEXTURE2D_DESC bgra_desc{};
    bgra_desc.Width = r.desk_w;
    bgra_desc.Height = r.desk_h;
    bgra_desc.MipLevels = 1u;
    bgra_desc.ArraySize = 1u;
    bgra_desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    bgra_desc.SampleDesc.Count = 1u;
    bgra_desc.Usage = D3D11_USAGE_DEFAULT;
    bgra_desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(r.cap_dev->CreateTexture2D(&bgra_desc, nullptr, &r.bgra_copy_tex)) || !r.bgra_copy_tex) {
        safe_release(nv_adapter);
        return false;
    }
    if (FAILED(r.cap_dev->CreateTexture2D(&bgra_desc, nullptr, &r.cursor_composited_tex)) ||
        !r.cursor_composited_tex) {
        safe_release(nv_adapter);
        return false;
    }

    /* Choose encoder device: same device on single/MUX GPU; NVIDIA dGPU on Optimus laptops. */
    if (!primary_is_nv && prefer_nvenc && nv_adapter != nullptr) {
        hr = D3D11CreateDevice(nv_adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr, flags,
                               kLevels, 2u, D3D11_SDK_VERSION,
                               &r.enc_dev, nullptr, &r.enc_ctx);
        if (SUCCEEDED(hr) && r.enc_dev && r.enc_ctx) {
            enable_multithread_protect(r.enc_dev);
            boost_gpu_priority(r.enc_dev);
            r.cross_adapter = true;
        } else {
            safe_release(r.enc_ctx);
            safe_release(r.enc_dev);
        }
    }
    safe_release(nv_adapter);

    if (!r.enc_dev) {
        r.enc_dev = r.cap_dev;
        r.enc_ctx = r.cap_ctx;
        r.enc_dev->AddRef();
        r.enc_ctx->AddRef();
        r.cross_adapter = false;
    }

    hr = r.output1->DuplicateOutput(r.cap_dev, &r.dupl);
    if (FAILED(hr) || !r.dupl) {
        return false;
    }
    return true;
}

static bool compute_crop_and_output_geometry(const CaptureGpuResources &r,
                                             uint16_t target_w,
                                             uint16_t target_h,
                                             uint32_t focus_wid,
                                             bool want_crop,
                                             RECT *out_src,
                                             uint16_t *out_w,
                                             uint16_t *out_h,
                                             bool *out_cropped,
                                             uint32_t *out_wid) {
    RECT src{0, 0, (LONG)r.desk_w, (LONG)r.desk_h};
    bool cropped = false;
    uint32_t eff_wid = 0u;

    if (want_crop && focus_wid != 0u) {
        int32_t wl = 0, wt = 0, wr = 0, wb = 0;
        if (md_win_get_window_bounds(focus_wid, &wl, &wt, &wr, &wb)) {
            LONG rl = std::max<LONG>(0, (LONG)wl - r.output_rect.left);
            LONG rt = std::max<LONG>(0, (LONG)wt - r.output_rect.top);
            LONG rr = std::min<LONG>((LONG)r.desk_w, (LONG)wr - r.output_rect.left);
            LONG rb = std::min<LONG>((LONG)r.desk_h, (LONG)wb - r.output_rect.top);
            if ((rr - rl) >= 64 && (rb - rt) >= 64) {
                src.left = rl;
                src.top = rt;
                src.right = rr;
                src.bottom = rb;
                cropped = true;
                eff_wid = focus_wid;
            }
        }
    }

    double src_w = (double)(src.right - src.left);
    double src_h = (double)(src.bottom - src.top);
    uint16_t ow = 0u;
    uint16_t oh = 0u;

    if (target_w == 0u || target_h == 0u) {
        ow = align_even_u16(src_w, 320u, 8192u);
        oh = align_even_u16(src_h, 240u, 4320u);
    } else if (!cropped && (uint16_t)r.desk_w == target_w && (uint16_t)r.desk_h == target_h &&
               (r.desk_w % 2u) == 0u && (r.desk_h % 2u) == 0u) {
        /* Exact 1:1 native full-screen match (e.g. 1920x1080 -> 1920x1080). */
        ow = r.desk_w;
        oh = r.desk_h;
    } else {
        double aspect = (src_h > 0.0) ? (src_w / src_h) : (16.0 / 9.0);
        double dw = std::min(src_w, (double)target_w);
        double dh = dw / aspect;
        if (dh > (double)target_h) {
            dh = (double)target_h;
            dw = dh * aspect;
        }
        /* Allow downscaling or matching target viewport within aspect ratio. */
        if (!cropped && (double)target_w < src_w) {
            dw = (double)target_w;
            dh = dw / aspect;
            if (dh > (double)target_h) {
                dh = (double)target_h;
                dw = dh * aspect;
            }
        }
        ow = align_even_u16(dw, 320u, 8192u);
        oh = align_even_u16(dh, 240u, 4320u);
    }

    *out_src = src;
    *out_w = ow;
    *out_h = oh;
    *out_cropped = cropped;
    *out_wid = eff_wid;
    return true;
}

static bool init_video_processor(CaptureGpuResources &r) {
    DXGI_FORMAT out_fmt = r.encoder ? (DXGI_FORMAT)md_win_encoder_preferred_dxgi_format(r.encoder)
                                    : DXGI_FORMAT_NV12;
    r.enc_surface_fmt = out_fmt;
    bool unscaled_bgra = (out_fmt == DXGI_FORMAT_B8G8R8A8_UNORM &&
                          !r.effective_cropped &&
                          r.out_w == r.desk_w &&
                          r.out_h == r.desk_h);
    r.copy_bgra_direct = unscaled_bgra;

    D3D11_TEXTURE2D_DESC out_desc{};
    out_desc.Width = r.out_w;
    out_desc.Height = r.out_h;
    out_desc.MipLevels = 1u;
    out_desc.ArraySize = 1u;
    out_desc.Format = out_fmt;
    out_desc.SampleDesc.Count = 1u;
    out_desc.Usage = D3D11_USAGE_DEFAULT;
    out_desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;

    bool used_nt_handle = false;
    if (r.cross_adapter) {
        /* Prefer WDDM 2.x NT shared handle + KeyedMutex for deterministic zero-CPU GPU transfer. */
        out_desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;
        if (SUCCEEDED(r.cap_dev->CreateTexture2D(&out_desc, nullptr, &r.nv12_tex)) && r.nv12_tex) {
            used_nt_handle = true;
        } else {
            out_desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED;
            if (FAILED(r.cap_dev->CreateTexture2D(&out_desc, nullptr, &r.nv12_tex)) || !r.nv12_tex) {
                out_desc.MiscFlags = 0u;
                if (FAILED(r.cap_dev->CreateTexture2D(&out_desc, nullptr, &r.nv12_tex)) || !r.nv12_tex) {
                    return false;
                }
            }
        }
    } else {
        if (FAILED(r.cap_dev->CreateTexture2D(&out_desc, nullptr, &r.nv12_tex)) || !r.nv12_tex) {
            return false;
        }
    }

    if (!unscaled_bgra) {
        if (FAILED(r.cap_dev->QueryInterface(__uuidof(ID3D11VideoDevice),
                                             reinterpret_cast<void **>(&r.video_dev))) || !r.video_dev) {
            return false;
        }
        if (FAILED(r.cap_ctx->QueryInterface(__uuidof(ID3D11VideoContext),
                                             reinterpret_cast<void **>(&r.video_ctx))) || !r.video_ctx) {
            return false;
        }

        D3D11_VIDEO_PROCESSOR_CONTENT_DESC cdesc{};
        cdesc.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
        cdesc.InputWidth = r.desk_w;
        cdesc.InputHeight = r.desk_h;
        cdesc.OutputWidth = r.out_w;
        cdesc.OutputHeight = r.out_h;
        cdesc.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;

        if (FAILED(r.video_dev->CreateVideoProcessorEnumerator(&cdesc, &r.vp_enum)) || !r.vp_enum) {
            return false;
        }
        if (FAILED(r.video_dev->CreateVideoProcessor(r.vp_enum, 0u, &r.vp)) || !r.vp) {
            return false;
        }

        D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC ivd{};
        ivd.FourCC = 0u;
        ivd.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
        ivd.Texture2D.MipSlice = 0u;
        ivd.Texture2D.ArraySlice = 0u;
        if (FAILED(r.video_dev->CreateVideoProcessorInputView(
                r.cursor_composited_tex, r.vp_enum, &ivd, &r.vp_in_view)) || !r.vp_in_view) {
            return false;
        }

        D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ovd{};
        ovd.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
        ovd.Texture2D.MipSlice = 0u;
        if (FAILED(r.video_dev->CreateVideoProcessorOutputView(
                r.nv12_tex, r.vp_enum, &ovd, &r.vp_out_view)) || !r.vp_out_view) {
            return false;
        }

        r.video_ctx->VideoProcessorSetStreamAutoProcessingMode(r.vp, 0u, FALSE);
        r.video_ctx->VideoProcessorSetStreamFrameFormat(r.vp, 0u, D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);

        /* Exact sRGB Full (0-255) -> BT.709 Studio NV12 (or RGB Full BGRA for 4:4:4). */
        ID3D11VideoContext1 *vctx1 = nullptr;
        if (SUCCEEDED(r.video_ctx->QueryInterface(__uuidof(ID3D11VideoContext1),
                                                  reinterpret_cast<void **>(&vctx1))) &&
            vctx1 != nullptr) {
            vctx1->VideoProcessorSetStreamColorSpace1(r.vp, 0u, DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
            vctx1->VideoProcessorSetOutputColorSpace1(
                r.vp,
                (out_fmt == DXGI_FORMAT_B8G8R8A8_UNORM)
                    ? DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709
                    : DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709);
            vctx1->Release();
        } else {
            D3D11_VIDEO_PROCESSOR_COLOR_SPACE in_cs{};
            in_cs.Usage = 0u;
            in_cs.RGB_Range = 0u;
            in_cs.YCbCr_Matrix = 1u;
            in_cs.YCbCr_xvYCC = 0u;
            in_cs.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255;
            r.video_ctx->VideoProcessorSetStreamColorSpace(r.vp, 0u, &in_cs);

            D3D11_VIDEO_PROCESSOR_COLOR_SPACE out_cs{};
            out_cs.Usage = 0u;
            out_cs.RGB_Range = (out_fmt == DXGI_FORMAT_B8G8R8A8_UNORM) ? 0u : 1u;
            out_cs.YCbCr_Matrix = 1u;
            out_cs.YCbCr_xvYCC = 0u;
            out_cs.Nominal_Range = (out_fmt == DXGI_FORMAT_B8G8R8A8_UNORM)
                                       ? D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255
                                       : D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
            r.video_ctx->VideoProcessorSetOutputColorSpace(r.vp, &out_cs);
        }

        RECT dst_rect{0, 0, (LONG)r.out_w, (LONG)r.out_h};
        r.video_ctx->VideoProcessorSetStreamSourceRect(r.vp, 0u, TRUE, &r.src_rect);
        r.video_ctx->VideoProcessorSetStreamDestRect(r.vp, 0u, TRUE, &dst_rect);
        r.video_ctx->VideoProcessorSetOutputTargetRect(r.vp, TRUE, &dst_rect);
    }

    if (r.cross_adapter) {
        bool shared_ok = false;
        if (used_nt_handle) {
            IDXGIResource1 *res1 = nullptr;
            ID3D11Device1 *enc_dev1 = nullptr;
            if (SUCCEEDED(r.nv12_tex->QueryInterface(__uuidof(IDXGIResource1),
                                                     reinterpret_cast<void **>(&res1))) && res1 &&
                SUCCEEDED(r.enc_dev->QueryInterface(__uuidof(ID3D11Device1),
                                                    reinterpret_cast<void **>(&enc_dev1))) && enc_dev1) {
                HANDLE nt_h = nullptr;
                if (SUCCEEDED(res1->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ, nullptr, &nt_h)) && nt_h) {
                    if (SUCCEEDED(enc_dev1->OpenSharedResource1(
                            nt_h, __uuidof(ID3D11Texture2D),
                            reinterpret_cast<void **>(&r.shared_enc_tex))) && r.shared_enc_tex) {
                        (void)r.nv12_tex->QueryInterface(__uuidof(IDXGIKeyedMutex),
                                                         reinterpret_cast<void **>(&r.cap_keyed_mutex));
                        (void)r.shared_enc_tex->QueryInterface(__uuidof(IDXGIKeyedMutex),
                                                               reinterpret_cast<void **>(&r.enc_keyed_mutex));
                        if (r.cap_keyed_mutex && r.enc_keyed_mutex) {
                            shared_ok = true;
                        } else {
                            safe_release(r.enc_keyed_mutex);
                            safe_release(r.cap_keyed_mutex);
                            safe_release(r.shared_enc_tex);
                        }
                    }
                    CloseHandle(nt_h);
                }
            }
            safe_release(enc_dev1);
            safe_release(res1);
        }
        if (!shared_ok && !used_nt_handle) {
            IDXGIResource *dxgi_res = nullptr;
            if (SUCCEEDED(r.nv12_tex->QueryInterface(__uuidof(IDXGIResource),
                                                     reinterpret_cast<void **>(&dxgi_res))) &&
                dxgi_res != nullptr) {
                HANDLE sh_handle = nullptr;
                if (SUCCEEDED(dxgi_res->GetSharedHandle(&sh_handle)) && sh_handle != nullptr) {
                    if (SUCCEEDED(r.enc_dev->OpenSharedResource(
                            sh_handle, __uuidof(ID3D11Texture2D),
                            reinterpret_cast<void **>(&r.shared_enc_tex))) &&
                        r.shared_enc_tex != nullptr) {
                        shared_ok = true;
                    }
                }
                dxgi_res->Release();
            }
        }
        if (!shared_ok) {
            D3D11_TEXTURE2D_DESC st_desc{};
            st_desc.Width = r.out_w;
            st_desc.Height = r.out_h;
            st_desc.MipLevels = 1u;
            st_desc.ArraySize = 1u;
            st_desc.Format = out_fmt;
            st_desc.SampleDesc.Count = 1u;
            st_desc.Usage = D3D11_USAGE_STAGING;
            st_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            if (FAILED(r.cap_dev->CreateTexture2D(&st_desc, nullptr, &r.bridge_staging))) {
                return false;
            }
            D3D11_TEXTURE2D_DESC up_desc{};
            up_desc.Width = r.out_w;
            up_desc.Height = r.out_h;
            up_desc.MipLevels = 1u;
            up_desc.ArraySize = 1u;
            up_desc.Format = out_fmt;
            up_desc.SampleDesc.Count = 1u;
            up_desc.Usage = D3D11_USAGE_DEFAULT;
            up_desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            if (FAILED(r.enc_dev->CreateTexture2D(&up_desc, nullptr, &r.enc_upload_tex))) {
                return false;
            }
        }
    }
    return true;
}

static bool setup_encoder_and_vp(MdCapturePipeline *pipe, CaptureGpuResources &r) {
    r.release_vp_and_encoder();

    MdVideoCodec codec;
    uint16_t tw, th, fps;
    uint32_t kbps, fwid;
    bool crop, prefer_nvenc, want_444;

    EnterCriticalSection(&pipe->lock);
    codec = pipe->codec;
    tw = pipe->target_width;
    th = pipe->target_height;
    fps = pipe->fps;
    kbps = pipe->bitrate_kbps;
    fwid = pipe->focus_window_id;
    crop = pipe->crop_to_window;
    prefer_nvenc = pipe->prefer_nvenc;
    want_444 = pipe->chroma_444 && (codec == MD_CODEC_HEVC);
    LeaveCriticalSection(&pipe->lock);

    compute_crop_and_output_geometry(r, tw, th, fwid, crop,
                                     &r.src_rect, &r.out_w, &r.out_h,
                                     &r.effective_cropped, &r.effective_wid);

    MdStatus est = md_win_encoder_create_ex(r.enc_dev, r.enc_ctx, codec,
                                            r.out_w, r.out_h, fps, kbps, prefer_nvenc, want_444,
                                            pipe->cb, pipe->cb_ctx, &r.encoder);
    if (est != MD_OK && (r.out_w > 3840u || r.out_h > 2160u)) {
        /* Fallback only if this specific GPU or codec rejects dimensions above 4K. */
        double scale = std::min(3840.0 / (double)r.out_w, 2160.0 / (double)r.out_h);
        uint16_t fb_w = align_even_u16((double)r.out_w * scale, 320u, 3840u);
        uint16_t fb_h = align_even_u16((double)r.out_h * scale, 240u, 2160u);
        est = md_win_encoder_create_ex(r.enc_dev, r.enc_ctx, codec,
                                       fb_w, fb_h, fps, kbps, prefer_nvenc, want_444,
                                       pipe->cb, pipe->cb_ctx, &r.encoder);
        if (est == MD_OK && r.encoder) {
            r.out_w = fb_w;
            r.out_h = fb_h;
        }
    }
    if (est != MD_OK && r.cross_adapter) {
        /* Fallback to capture adapter hardware MFT if discrete NVENC init failed. */
        safe_release(r.enc_ctx);
        safe_release(r.enc_dev);
        r.enc_dev = r.cap_dev;
        r.enc_ctx = r.cap_ctx;
        r.enc_dev->AddRef();
        r.enc_ctx->AddRef();
        r.cross_adapter = false;
        est = md_win_encoder_create_ex(r.enc_dev, r.enc_ctx, codec,
                                       r.out_w, r.out_h, fps, kbps, false, false,
                                       pipe->cb, pipe->cb_ctx, &r.encoder);
        if (est != MD_OK && (r.out_w > 3840u || r.out_h > 2160u)) {
            double scale = std::min(3840.0 / (double)r.out_w, 2160.0 / (double)r.out_h);
            uint16_t fb_w = align_even_u16((double)r.out_w * scale, 320u, 3840u);
            uint16_t fb_h = align_even_u16((double)r.out_h * scale, 240u, 2160u);
            est = md_win_encoder_create_ex(r.enc_dev, r.enc_ctx, codec,
                                           fb_w, fb_h, fps, kbps, false, false,
                                           pipe->cb, pipe->cb_ctx, &r.encoder);
            if (est == MD_OK && r.encoder) {
                r.out_w = fb_w;
                r.out_h = fb_h;
            }
        }
    }
    if (est != MD_OK || !r.encoder) {
        return false;
    }

    bool is_unscaled_fullscreen = (!r.effective_cropped && !r.cross_adapter &&
                                   r.out_w == r.desk_w && r.out_h == r.desk_h);
    if (is_unscaled_fullscreen &&
        md_win_encoder_preferred_dxgi_format(r.encoder) == (uint32_t)DXGI_FORMAT_B8G8R8A8_UNORM) {
        r.use_direct_bgra = true;
        r.enc_surface_fmt = DXGI_FORMAT_B8G8R8A8_UNORM;
    } else {
        r.use_direct_bgra = false;
        if (!init_video_processor(r)) {
            if (is_unscaled_fullscreen && md_win_encoder_supports_bgra(r.encoder)) {
                r.use_direct_bgra = true;
            } else {
                r.release_vp_and_encoder();
                return false;
            }
        }
    }

    pipe->eff_focus_window_id.store(r.effective_wid, std::memory_order_release);
    pipe->eff_crop_to_window.store(r.effective_cropped, std::memory_order_release);
    pipe->eff_codec.store((int)codec, std::memory_order_release);
    pipe->eff_backend.store((int)md_win_encoder_backend(r.encoder), std::memory_order_release);
    pipe->eff_out_w.store(r.out_w, std::memory_order_release);
    pipe->eff_out_h.store(r.out_h, std::memory_order_release);
    return true;
}

static bool ensure_cursor_patch_staging(CaptureGpuResources &r, uint32_t need_w, uint32_t need_h) {
    if (r.patch_staging_tex != nullptr && r.patch_w >= need_w && r.patch_h >= need_h) {
        return true;
    }
    safe_release(r.patch_staging_tex);
    r.patch_w = 0u;
    r.patch_h = 0u;

    uint32_t alloc_w = std::max<uint32_t>(128u, need_w);
    uint32_t alloc_h = std::max<uint32_t>(128u, need_h);
    D3D11_TEXTURE2D_DESC sd{};
    sd.Width = alloc_w;
    sd.Height = alloc_h;
    sd.MipLevels = 1u;
    sd.ArraySize = 1u;
    sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    sd.SampleDesc.Count = 1u;
    sd.Usage = D3D11_USAGE_STAGING;
    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ | D3D11_CPU_ACCESS_WRITE;
    if (FAILED(r.cap_dev->CreateTexture2D(&sd, nullptr, &r.patch_staging_tex)) ||
        !r.patch_staging_tex) {
        return false;
    }
    r.patch_w = alloc_w;
    r.patch_h = alloc_h;
    return true;
}

static void composite_cursor_onto_tex(CaptureGpuResources &r) {
    if (!r.bgra_copy_tex || !r.cursor_composited_tex || !r.cap_ctx) {
        return;
    }
    /* Copy pristine desktop on GPU (~0.04 ms); bgra_copy_tex stays clean for cursor-only moves. */
    r.cap_ctx->CopyResource(r.cursor_composited_tex, r.bgra_copy_tex);
    r.cursor_composited_dirty = false;

    if (!r.cursor_visible || !r.has_cursor_shape || r.cursor_shape_buf.empty()) {
        return;
    }

    const UINT stype = r.cursor_shape_info.Type;
    const int32_t shape_w = (int32_t)r.cursor_shape_info.Width;
    const int32_t shape_h = (stype == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MONOCHROME)
                                ? (int32_t)(r.cursor_shape_info.Height / 2u)
                                : (int32_t)r.cursor_shape_info.Height;
    const uint32_t shape_pitch = r.cursor_shape_info.Pitch;
    if (shape_w <= 0 || shape_h <= 0 || shape_pitch == 0u) {
        return;
    }

    int32_t dx0 = std::max<int32_t>(0, (int32_t)r.cursor_pos.x);
    int32_t dy0 = std::max<int32_t>(0, (int32_t)r.cursor_pos.y);
    int32_t dx1 = std::min<int32_t>((int32_t)r.desk_w, (int32_t)r.cursor_pos.x + shape_w);
    int32_t dy1 = std::min<int32_t>((int32_t)r.desk_h, (int32_t)r.cursor_pos.y + shape_h);
    if (dx1 <= dx0 || dy1 <= dy0) {
        return;
    }

    uint32_t cw = (uint32_t)(dx1 - dx0);
    uint32_t ch = (uint32_t)(dy1 - dy0);
    int32_t sx0 = dx0 - (int32_t)r.cursor_pos.x;
    int32_t sy0 = dy0 - (int32_t)r.cursor_pos.y;

    if (!ensure_cursor_patch_staging(r, cw, ch)) {
        return;
    }

    /* Transfer ONLY the tiny cursor bounding box (~4 KB for 32x32) -- zero full-frame readback. */
    D3D11_BOX src_box{(UINT)dx0, (UINT)dy0, 0u, (UINT)dx1, (UINT)dy1, 1u};
    r.cap_ctx->CopySubresourceRegion(r.patch_staging_tex, 0u, 0u, 0u, 0u,
                                     r.bgra_copy_tex, 0u, &src_box);

    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(r.cap_ctx->Map(r.patch_staging_tex, 0u, D3D11_MAP_READ_WRITE, 0u, &mapped)) ||
        mapped.pData == nullptr) {
        return;
    }

    const uint8_t *sbuf = r.cursor_shape_buf.data();
    const size_t sbuf_sz = r.cursor_shape_buf.size();
    uint8_t *dst_base = reinterpret_cast<uint8_t *>(mapped.pData);

    for (uint32_t y = 0u; y < ch; ++y) {
        uint32_t *drow = reinterpret_cast<uint32_t *>(dst_base + (size_t)y * mapped.RowPitch);
        uint32_t sy = (uint32_t)(sy0 + (int32_t)y);

        if (stype == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MONOCHROME) {
            size_t and_off = (size_t)sy * shape_pitch;
            size_t xor_off = (size_t)(sy + (uint32_t)shape_h) * shape_pitch;
            if (xor_off + ((size_t)(sx0 + (int32_t)cw + 7) >> 3u) > sbuf_sz) {
                continue;
            }
            for (uint32_t x = 0u; x < cw; ++x) {
                uint32_t sx = (uint32_t)(sx0 + (int32_t)x);
                uint8_t bit = (uint8_t)(0x80u >> (sx & 7u));
                bool and_set = (sbuf[and_off + (sx >> 3u)] & bit) != 0u;
                bool xor_set = (sbuf[xor_off + (sx >> 3u)] & bit) != 0u;
                uint32_t dpx = drow[x] & 0x00FFFFFFu;
                dpx = (dpx & (and_set ? 0x00FFFFFFu : 0x00000000u)) ^
                      (xor_set ? 0x00FFFFFFu : 0x00000000u);
                drow[x] = dpx | 0xFF000000u;
            }
        } else if (stype == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_COLOR) {
            size_t row_off = (size_t)sy * shape_pitch;
            if (row_off + (size_t)(sx0 + (int32_t)cw) * 4u > sbuf_sz) {
                continue;
            }
            const uint32_t *srow = reinterpret_cast<const uint32_t *>(sbuf + row_off);
            for (uint32_t x = 0u; x < cw; ++x) {
                uint32_t spx = srow[(uint32_t)(sx0 + (int32_t)x)];
                uint32_t sa = (spx >> 24u) & 0xFFu;
                if (sa == 0u) {
                    continue;
                }
                if (sa == 255u) {
                    drow[x] = spx | 0xFF000000u;
                } else {
                    uint32_t dpx = drow[x];
                    uint32_t inv = 255u - sa;
                    uint32_t sb = spx & 0xFFu;
                    uint32_t sg = (spx >> 8u) & 0xFFu;
                    uint32_t sr = (spx >> 16u) & 0xFFu;
                    uint32_t db = dpx & 0xFFu;
                    uint32_t dg = (dpx >> 8u) & 0xFFu;
                    uint32_t dr = (dpx >> 16u) & 0xFFu;
                    uint32_t ob = (sb * sa + db * inv + 127u) / 255u;
                    uint32_t og = (sg * sa + dg * inv + 127u) / 255u;
                    uint32_t or_ = (sr * sa + dr * inv + 127u) / 255u;
                    drow[x] = ob | (og << 8u) | (or_ << 16u) | 0xFF000000u;
                }
            }
        } else if (stype == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MASKED_COLOR) {
            size_t row_off = (size_t)sy * shape_pitch;
            if (row_off + (size_t)(sx0 + (int32_t)cw) * 4u > sbuf_sz) {
                continue;
            }
            const uint32_t *srow = reinterpret_cast<const uint32_t *>(sbuf + row_off);
            for (uint32_t x = 0u; x < cw; ++x) {
                uint32_t spx = srow[(uint32_t)(sx0 + (int32_t)x)];
                uint32_t mask = (spx >> 24u) & 0xFFu;
                if (mask != 0u) {
                    drow[x] = ((drow[x] ^ spx) & 0x00FFFFFFu) | 0xFF000000u;
                } else {
                    drow[x] = (spx & 0x00FFFFFFu) | 0xFF000000u;
                }
            }
        }
    }

    r.cap_ctx->Unmap(r.patch_staging_tex, 0u);

    D3D11_BOX patch_box{0u, 0u, 0u, cw, ch, 1u};
    r.cap_ctx->CopySubresourceRegion(r.cursor_composited_tex, 0u,
                                     (UINT)dx0, (UINT)dy0, 0u,
                                     r.patch_staging_tex, 0u, &patch_box);
}

static uint32_t fnv1a_32(const uint8_t *data, size_t len, uint32_t seed) {
    uint32_t h = seed;
    for (size_t i = 0u; i < len; ++i) {
        h ^= (uint32_t)data[i];
        h *= 16777619u;
    }
    return h;
}

static void emit_client_cursor_shape(MdCapturePipeline *pipe, CaptureGpuResources &r, bool force_emit) {
    MdWinCursorShapeCallback ccb = nullptr;
    void *cctx = nullptr;
    bool cc_on = false;
    EnterCriticalSection(&pipe->lock);
    cc_on = pipe->client_cursor;
    ccb = pipe->cursor_cb;
    cctx = pipe->cursor_cb_ctx;
    LeaveCriticalSection(&pipe->lock);
    if (!cc_on || !ccb) return;

    if (!r.cursor_visible) {
        if (force_emit || !r.has_sent_cursor || r.last_sent_cursor_vis) {
            r.has_sent_cursor = true;
            r.last_sent_cursor_vis = false;
            ccb(cctx, false, 0u, 0u, 0u, 0u, 0u, 0u, nullptr, 0u);
        }
        return;
    }
    if (!r.has_cursor_shape || r.cursor_shape_buf.empty()) return;

    const UINT stype = r.cursor_shape_info.Type;
    uint32_t sw = r.cursor_shape_info.Width;
    uint32_t sh = (stype == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MONOCHROME)
                      ? (r.cursor_shape_info.Height / 2u)
                      : r.cursor_shape_info.Height;
    uint32_t pitch = r.cursor_shape_info.Pitch;
    if (sw == 0u || sh == 0u || sw > 128u || sh > 128u || pitch == 0u) return;

    std::vector<uint8_t> bgra((size_t)sw * (size_t)sh * 4u, 0u);
    const uint8_t *sbuf = r.cursor_shape_buf.data();
    const size_t sbuf_sz = r.cursor_shape_buf.size();

    if (stype == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MONOCHROME) {
        std::vector<uint8_t> xor_mask((size_t)sw * (size_t)sh, 0u);
        for (uint32_t y = 0u; y < sh; ++y) {
            size_t and_off = (size_t)y * pitch;
            size_t xor_off = (size_t)(y + sh) * pitch;
            if (xor_off + ((size_t)(sw + 7u) >> 3u) > sbuf_sz) continue;
            uint32_t *drow = reinterpret_cast<uint32_t *>(bgra.data() + (size_t)y * sw * 4u);
            for (uint32_t x = 0u; x < sw; ++x) {
                uint8_t bit = (uint8_t)(0x80u >> (x & 7u));
                bool a = (sbuf[and_off + (x >> 3u)] & bit) != 0u;
                bool b = (sbuf[xor_off + (x >> 3u)] & bit) != 0u;
                if (!a && !b) {
                    drow[x] = 0xFF000000u; /* opaque black */
                } else if (!a && b) {
                    drow[x] = 0xFFFFFFFFu; /* opaque white */
                } else if (a && b) {
                    /* XOR invert pixel (classic I-beam): crisp white stroke + outline below. */
                    drow[x] = 0xFFFFFFFFu;
                    xor_mask[(size_t)y * sw + x] = 1u;
                } else {
                    drow[x] = 0x00000000u; /* transparent */
                }
            }
        }
        /* Add 1px dark contrast halo around pure XOR pixels so I-beam is readable on light & dark themes. */
        for (uint32_t y = 0u; y < sh; ++y) {
            for (uint32_t x = 0u; x < sw; ++x) {
                uint32_t *px = reinterpret_cast<uint32_t *>(bgra.data() + ((size_t)y * sw + x) * 4u);
                if (*px != 0u) continue;
                bool adj = false;
                for (int dy = -1; dy <= 1 && !adj; ++dy) {
                    int ny = (int)y + dy;
                    if (ny < 0 || ny >= (int)sh) continue;
                    for (int dx = -1; dx <= 1; ++dx) {
                        int nx = (int)x + dx;
                        if (nx < 0 || nx >= (int)sw) continue;
                        if (xor_mask[(size_t)ny * sw + (size_t)nx]) { adj = true; break; }
                    }
                }
                if (adj) *px = 0xCC121212u;
            }
        }
    } else if (stype == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_COLOR) {
        for (uint32_t y = 0u; y < sh; ++y) {
            size_t row_off = (size_t)y * pitch;
            if (row_off + (size_t)sw * 4u > sbuf_sz) continue;
            std::memcpy(bgra.data() + (size_t)y * sw * 4u, sbuf + row_off, (size_t)sw * 4u);
        }
    } else if (stype == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MASKED_COLOR) {
        for (uint32_t y = 0u; y < sh; ++y) {
            size_t row_off = (size_t)y * pitch;
            if (row_off + (size_t)sw * 4u > sbuf_sz) continue;
            const uint32_t *srow = reinterpret_cast<const uint32_t *>(sbuf + row_off);
            uint32_t *drow = reinterpret_cast<uint32_t *>(bgra.data() + (size_t)y * sw * 4u);
            for (uint32_t x = 0u; x < sw; ++x) {
                uint32_t spx = srow[x];
                uint32_t m = (spx >> 24u) & 0xFFu;
                if (m == 0u) {
                    drow[x] = (spx & 0x00FFFFFFu) | 0xFF000000u;
                } else if ((spx & 0x00FFFFFFu) != 0u) {
                    drow[x] = 0xFFFFFFFFu;
                } else {
                    drow[x] = 0x00000000u;
                }
            }
        }
    } else {
        return;
    }

    uint16_t hx = (uint16_t)std::min<uint32_t>(r.cursor_shape_info.HotSpot.x, sw - 1u);
    uint16_t hy = (uint16_t)std::min<uint32_t>(r.cursor_shape_info.HotSpot.y, sh - 1u);
    uint32_t h = fnv1a_32(bgra.data(), bgra.size(), 2166136261u);
    uint16_t meta[4] = {(uint16_t)sw, (uint16_t)sh, hx, hy};
    h = fnv1a_32(reinterpret_cast<const uint8_t *>(meta), sizeof(meta), h);
    if (h == 0u) h = 1u;

    if (!force_emit && r.has_sent_cursor && r.last_sent_cursor_vis && r.last_sent_cursor_hash == h) {
        return;
    }
    r.has_sent_cursor = true;
    r.last_sent_cursor_vis = true;
    r.last_sent_cursor_hash = h;
    ccb(cctx, true, 1u, (uint16_t)sw, (uint16_t)sh, hx, hy, h, bgra.data(), bgra.size());
}

static ID3D11Texture2D *prepare_encoder_input_texture(CaptureGpuResources &r,
                                                      bool client_cursor_mode,
                                                      bool *out_enc_mutex_locked) {
    if (out_enc_mutex_locked) *out_enc_mutex_locked = false;
    ID3D11Texture2D *src_bgra = r.bgra_copy_tex;
    if (!client_cursor_mode) {
        if (r.cursor_composited_dirty) {
            composite_cursor_onto_tex(r);
        }
        src_bgra = r.cursor_composited_tex;
    } else if (!r.copy_bgra_direct && !r.use_direct_bgra && r.cursor_composited_tex) {
        /* VideoProcessor input view binds cursor_composited_tex; fast GPU copy without CPU cursor patch. */
        r.cap_ctx->CopyResource(r.cursor_composited_tex, r.bgra_copy_tex);
        src_bgra = r.cursor_composited_tex;
    }

    if (r.use_direct_bgra) {
        return src_bgra;
    }

    if (r.cap_keyed_mutex) {
        if (FAILED(r.cap_keyed_mutex->AcquireSync(0u, 100u))) {
            return nullptr;
        }
    }

    bool prod_ok = false;
    if (r.copy_bgra_direct && r.nv12_tex) {
        r.cap_ctx->CopyResource(r.nv12_tex, src_bgra);
        prod_ok = true;
    } else if (r.video_ctx && r.vp && r.vp_in_view && r.vp_out_view) {
        D3D11_VIDEO_PROCESSOR_STREAM stream{};
        stream.Enable = TRUE;
        stream.pInputSurface = r.vp_in_view;
        prod_ok = SUCCEEDED(r.video_ctx->VideoProcessorBlt(r.vp, r.vp_out_view, 0u, 1u, &stream));
    }

    if (r.cap_keyed_mutex) {
        (void)r.cap_keyed_mutex->ReleaseSync(prod_ok ? 1u : 0u);
    }
    if (!prod_ok) {
        return nullptr;
    }

    if (!r.cross_adapter) {
        return r.nv12_tex;
    }

    if (r.shared_enc_tex != nullptr) {
        if (r.enc_keyed_mutex) {
            if (FAILED(r.enc_keyed_mutex->AcquireSync(1u, 100u))) {
                return nullptr;
            }
            if (out_enc_mutex_locked) *out_enc_mutex_locked = true;
        } else {
            r.cap_ctx->Flush();
        }
        return r.shared_enc_tex;
    }

    if (r.bridge_staging != nullptr && r.enc_upload_tex != nullptr) {
        r.cap_ctx->CopyResource(r.bridge_staging, r.nv12_tex);
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (SUCCEEDED(r.cap_ctx->Map(r.bridge_staging, 0u, D3D11_MAP_READ, 0u, &mapped))) {
            r.enc_ctx->UpdateSubresource(r.enc_upload_tex, 0u, nullptr,
                                         mapped.pData, mapped.RowPitch, 0u);
            r.cap_ctx->Unmap(r.bridge_staging, 0u);
            return r.enc_upload_tex;
        }
    }
    return nullptr;
}

static unsigned __stdcall capture_worker_main(void *arg) {
    MdCapturePipeline *pipe = static_cast<MdCapturePipeline *>(arg);

    HRESULT com_hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    bool com_init = SUCCEEDED(com_hr);

    /* Active-stream priority boost -- strictly reverted before this thread exits! */
    MMRESULT mm_res = timeBeginPeriod(1u);
    DWORD avrt_task_idx = 0u;
    HANDLE avrt_handle = AvSetMmThreadCharacteristicsA("Games", &avrt_task_idx);
    if (avrt_handle != nullptr) {
        (void)AvSetMmThreadPriority(avrt_handle, AVRT_PRIORITY_CRITICAL);
    }
    (void)SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);

    HANDLE pacing_timer = create_high_res_timer();

    bool prefer_nv = true;
    EnterCriticalSection(&pipe->lock);
    prefer_nv = pipe->prefer_nvenc;
    LeaveCriticalSection(&pipe->lock);

    CaptureGpuResources res;
    bool init_ok = init_d3d_devices(res, prefer_nv) && setup_encoder_and_vp(pipe, res);
    if (!init_ok) {
        res.release_all();
        pipe->start_status = MD_ERR_IO;
        pipe->running.store(false, std::memory_order_release);
        pipe->resources_held.store(false, std::memory_order_release);
        SetEvent(pipe->ready_event);
        if (pacing_timer) CloseHandle(pacing_timer);
        if (avrt_handle) AvRevertMmThreadCharacteristics(avrt_handle);
        if (mm_res == TIMERR_NOERROR) timeEndPeriod(1u);
        if (com_init) CoUninitialize();
        return 0u;
    }

    pipe->resources_held.store(true, std::memory_order_release);
    pipe->running.store(true, std::memory_order_release);
    pipe->start_status = MD_OK;
    SetEvent(pipe->ready_event);

    uint32_t dupl_retry_ms = 10u;
    uint64_t next_frame_us = md_now_us();
    uint64_t last_encoded_us = 0u;

    while (pipe->running.load(std::memory_order_acquire)) {
        /* 1. Service live reconfigure / focus / bitrate requests synchronously. */
        if (pipe->reconfig_dirty.exchange(false, std::memory_order_acq_rel) ||
            pipe->focus_dirty.exchange(false, std::memory_order_acq_rel)) {
            if (!setup_encoder_and_vp(pipe, res)) {
                /* Retry once after full device rebuild if graphics device reset. */
                EnterCriticalSection(&pipe->lock);
                prefer_nv = pipe->prefer_nvenc;
                LeaveCriticalSection(&pipe->lock);
                res.release_all();
                if (!init_d3d_devices(res, prefer_nv) || !setup_encoder_and_vp(pipe, res)) {
                    SetEvent(pipe->op_done_event);
                    break;
                }
            }
            res.cursor_composited_dirty = true;
            pipe->force_idr.store(true, std::memory_order_release);
            SetEvent(pipe->op_done_event);
        }

        if (pipe->bitrate_dirty.exchange(false, std::memory_order_acq_rel)) {
            uint32_t kbps = 0u;
            uint16_t fps = 60u;
            EnterCriticalSection(&pipe->lock);
            kbps = pipe->bitrate_kbps;
            fps = pipe->fps;
            LeaveCriticalSection(&pipe->lock);
            if (res.encoder != nullptr) {
                (void)md_win_encoder_reconfigure(res.encoder, kbps, fps);
            }
        }

        /* 2. Recover DXGI_ERROR_ACCESS_LOST smoothly without dropping UDP transport. */
        if (res.dupl == nullptr) {
            HRESULT dhr = res.output1 ? res.output1->DuplicateOutput(res.cap_dev, &res.dupl) : E_FAIL;
            if (SUCCEEDED(dhr) && res.dupl != nullptr) {
                dupl_retry_ms = 10u;
                res.has_cached_frame = false;
                res.cursor_composited_dirty = true;
                pipe->force_idr.store(true, std::memory_order_release);
                next_frame_us = md_now_us();
            } else {
                if (dhr == DXGI_ERROR_DEVICE_REMOVED || dhr == DXGI_ERROR_DEVICE_RESET) {
                    EnterCriticalSection(&pipe->lock);
                    prefer_nv = pipe->prefer_nvenc;
                    LeaveCriticalSection(&pipe->lock);
                    res.release_all();
                    if (init_d3d_devices(res, prefer_nv) && setup_encoder_and_vp(pipe, res)) {
                        dupl_retry_ms = 10u;
                        pipe->force_idr.store(true, std::memory_order_release);
                        next_frame_us = md_now_us();
                        continue;
                    }
                }
                DWORD wr = WaitForSingleObject(pipe->stop_event, dupl_retry_ms);
                if (wr == WAIT_OBJECT_0) {
                    break;
                }
                if (dupl_retry_ms < 50u) {
                    dupl_retry_ms = std::min<uint32_t>(50u, dupl_retry_ms + 15u);
                }
                continue;
            }
        }

        /* 3. High-resolution pacing wait (interruptible instantly by stop or force_idr). */
        uint16_t target_fps = 60u;
        EnterCriticalSection(&pipe->lock);
        target_fps = pipe->fps;
        LeaveCriticalSection(&pipe->lock);
        uint64_t period_us = 1000000ULL / (uint64_t)(target_fps > 0u ? target_fps : 60u);

        uint64_t now_us = md_now_us();
        bool is_continuous = pipe->continuous_mode.load(std::memory_order_acquire);
        bool immediate_idr = pipe->force_idr.load(std::memory_order_acquire) && res.has_cached_frame;
        if (!immediate_idr && res.has_cached_frame && now_us < next_frame_us) {
            uint64_t wait_us = next_frame_us - now_us;
            if (pacing_timer != nullptr && wait_us > 500ULL) {
                LARGE_INTEGER due{};
                /* Negative 100ns relative interval; leave 350us margin for QPC settle. */
                due.QuadPart = -((LONGLONG)(wait_us - 350ULL) * 10LL);
                SetWaitableTimer(pacing_timer, &due, 0, nullptr, nullptr, FALSE);
                HANDLE wait_handles[3] = {pipe->stop_event, pipe->wake_event, pacing_timer};
                DWORD wr = WaitForMultipleObjects(3u, wait_handles, FALSE, (DWORD)(wait_us / 1000ULL + 10ULL));
                if (wr == WAIT_OBJECT_0) {
                    break;
                }
                if (wr == WAIT_OBJECT_0 + 1u) {
                    if (pipe->reconfig_dirty.load(std::memory_order_acquire) ||
                        pipe->focus_dirty.load(std::memory_order_acquire) ||
                        pipe->bitrate_dirty.load(std::memory_order_acquire)) {
                        continue;
                    }
                }
            } else if (wait_us > 1500ULL) {
                HANDLE wait_handles[2] = {pipe->stop_event, pipe->wake_event};
                DWORD wr = WaitForMultipleObjects(2u, wait_handles, FALSE, (DWORD)(wait_us / 1000ULL));
                if (wr == WAIT_OBJECT_0) {
                    break;
                }
            }

            if (!pipe->force_idr.load(std::memory_order_acquire)) {
                while (pipe->running.load(std::memory_order_acquire) && md_now_us() < next_frame_us) {
                    SwitchToThread();
                }
            }
            if (!pipe->running.load(std::memory_order_acquire)) {
                break;
            }
        }

        /* 4. Damage-driven DXGI acquire: AcquireNextFrame(4) returns immediately (<0.05 ms)
         * whenever DWM presents a new frame or updates the hardware cursor, and sleeps calmly
         * inside DXGI (~0% CPU) when the desktop is static so Wi-Fi queues never bloat. */
        UINT acq_timeout = !res.has_cached_frame ? 50u : (is_continuous ? 0u : 4u);

        DXGI_OUTDUPL_FRAME_INFO finfo{};
        IDXGIResource *desktop_res = nullptr;
        HRESULT ahr = res.dupl->AcquireNextFrame(acq_timeout, &finfo, &desktop_res);
        uint64_t capture_start_us = md_now_us();
        bool frame_dirty = false;

        if (SUCCEEDED(ahr) && desktop_res != nullptr) {
            bool pixels_updated = (finfo.LastPresentTime.QuadPart != 0 ||
                                   finfo.AccumulatedFrames > 0u ||
                                   !res.has_cached_frame);
            bool cursor_updated = false;

            if (finfo.LastMouseUpdateTime.QuadPart != 0) {
                bool new_vis = (finfo.PointerPosition.Visible != FALSE);
                if (new_vis != res.cursor_visible ||
                    finfo.PointerPosition.Position.x != res.cursor_pos.x ||
                    finfo.PointerPosition.Position.y != res.cursor_pos.y) {
                    res.cursor_visible = new_vis;
                    res.cursor_pos = finfo.PointerPosition.Position;
                    cursor_updated = true;
                }
            }
            if (finfo.PointerShapeBufferSize > 0u) {
                res.cursor_shape_buf.resize(finfo.PointerShapeBufferSize);
                UINT req_sz = 0u;
                DXGI_OUTDUPL_POINTER_SHAPE_INFO sinfo{};
                HRESULT shr = res.dupl->GetFramePointerShape(
                    finfo.PointerShapeBufferSize,
                    res.cursor_shape_buf.data(),
                    &req_sz,
                    &sinfo);
                if (SUCCEEDED(shr) && req_sz > 0u) {
                    res.cursor_shape_buf.resize(req_sz);
                    res.cursor_shape_info = sinfo;
                    res.has_cursor_shape = true;
                    cursor_updated = true;
                }
            }

            if (pixels_updated) {
                ID3D11Texture2D *desk_tex = nullptr;
                if (SUCCEEDED(desktop_res->QueryInterface(__uuidof(ID3D11Texture2D),
                                                          reinterpret_cast<void **>(&desk_tex))) &&
                    desk_tex != nullptr) {
                    res.cap_ctx->CopyResource(res.bgra_copy_tex, desk_tex);
                    res.has_cached_frame = true;
                    desk_tex->Release();
                }
            }
            desktop_res->Release();
            (void)res.dupl->ReleaseFrame();

            bool cc_mode = false;
            EnterCriticalSection(&pipe->lock);
            cc_mode = pipe->client_cursor;
            LeaveCriticalSection(&pipe->lock);

            if (cc_mode) {
                bool resend = pipe->cursor_resend.exchange(false, std::memory_order_acq_rel);
                if (cursor_updated || resend || !res.has_sent_cursor) {
                    emit_client_cursor_shape(pipe, res, resend);
                }
                if (pixels_updated) {
                    frame_dirty = true;
                }
            } else if (pixels_updated || cursor_updated) {
                res.cursor_composited_dirty = true;
                frame_dirty = true;
            }
        } else if (ahr == DXGI_ERROR_WAIT_TIMEOUT) {
            if (!res.has_cached_frame) {
                next_frame_us = md_now_us() + 5000ULL;
                continue;
            }
        } else if (ahr == DXGI_ERROR_ACCESS_LOST || ahr == DXGI_ERROR_INVALID_CALL || ahr == E_ACCESSDENIED) {
            safe_release(res.dupl);
            dupl_retry_ms = 10u;
            continue;
        } else if (ahr == DXGI_ERROR_DEVICE_REMOVED || ahr == DXGI_ERROR_DEVICE_RESET) {
            EnterCriticalSection(&pipe->lock);
            prefer_nv = pipe->prefer_nvenc;
            LeaveCriticalSection(&pipe->lock);
            res.release_all();
            if (!init_d3d_devices(res, prefer_nv) || !setup_encoder_and_vp(pipe, res)) {
                safe_release(res.dupl);
                dupl_retry_ms = 50u;
            } else {
                pipe->force_idr.store(true, std::memory_order_release);
            }
            continue;
        } else {
            if (!res.has_cached_frame) {
                continue;
            }
        }

        /* Skip encoding when desktop and cursor are completely static, except on explicit
         * IDR requests, continuous benchmark mode, or a gentle 1 Hz keepalive frame. */
        bool pending_idr = pipe->force_idr.load(std::memory_order_acquire);
        bool heartbeat_due = (last_encoded_us == 0u) ||
                             (capture_start_us >= last_encoded_us + 1000000ULL);
        bool should_encode = res.has_cached_frame &&
                             (frame_dirty || pending_idr || is_continuous || heartbeat_due);
        if (!should_encode) {
            next_frame_us = md_now_us();
            continue;
        }

        /* 5. Update cropped window rect dynamically if user moved/resized the focused window. */
        if (res.effective_cropped && res.effective_wid != 0u && res.vp != nullptr) {
            int32_t wl = 0, wt = 0, wr = 0, wb = 0;
            if (md_win_get_window_bounds(res.effective_wid, &wl, &wt, &wr, &wb)) {
                RECT nsrc{};
                nsrc.left = std::max<LONG>(0, (LONG)wl - res.output_rect.left);
                nsrc.top = std::max<LONG>(0, (LONG)wt - res.output_rect.top);
                nsrc.right = std::min<LONG>((LONG)res.desk_w, (LONG)wr - res.output_rect.left);
                nsrc.bottom = std::min<LONG>((LONG)res.desk_h, (LONG)wb - res.output_rect.top);
                if ((nsrc.right - nsrc.left) >= 64 && (nsrc.bottom - nsrc.top) >= 64 &&
                    std::memcmp(&nsrc, &res.src_rect, sizeof(RECT)) != 0) {
                    res.src_rect = nsrc;
                    res.video_ctx->VideoProcessorSetStreamSourceRect(res.vp, 0u, TRUE, &res.src_rect);
                }
            }
        }

        /* 6. Zero-copy GPU encode (HEVC 4:4:4 BGRA or BT.709 NV12 -> NVENC/MFT). */
        bool cc_encode = false;
        EnterCriticalSection(&pipe->lock);
        cc_encode = pipe->client_cursor;
        LeaveCriticalSection(&pipe->lock);

        bool enc_mutex_locked = false;
        ID3D11Texture2D *enc_tex = prepare_encoder_input_texture(res, cc_encode, &enc_mutex_locked);
        if (enc_tex != nullptr && res.encoder != nullptr) {
            bool want_idr = pipe->force_idr.exchange(false, std::memory_order_acq_rel);
            uint32_t fid = alloc_frame_id(pipe);
            MdStatus enc_st = md_win_encoder_encode_texture(
                res.encoder, enc_tex, fid, capture_start_us, capture_start_us, want_idr);
            if (enc_mutex_locked && res.enc_keyed_mutex) {
                (void)res.enc_keyed_mutex->ReleaseSync(0u);
                enc_mutex_locked = false;
            }
            if (enc_st != MD_OK && !res.bgra_verified) {
                if (md_win_encoder_is_chroma_444(res.encoder)) {
                    EnterCriticalSection(&pipe->lock);
                    pipe->chroma_444 = false;
                    LeaveCriticalSection(&pipe->lock);
                    if (setup_encoder_and_vp(pipe, res)) {
                        ID3D11Texture2D *nv12_in = prepare_encoder_input_texture(res, cc_encode, &enc_mutex_locked);
                        if (nv12_in != nullptr) {
                            enc_st = md_win_encoder_encode_texture(
                                res.encoder, nv12_in, fid, capture_start_us, capture_start_us, true);
                        }
                        if (enc_mutex_locked && res.enc_keyed_mutex) {
                            (void)res.enc_keyed_mutex->ReleaseSync(0u);
                            enc_mutex_locked = false;
                        }
                    }
                } else if (res.use_direct_bgra) {
                    res.use_direct_bgra = false;
                    if (init_video_processor(res)) {
                        ID3D11Texture2D *nv12_in = prepare_encoder_input_texture(res, cc_encode, &enc_mutex_locked);
                        if (nv12_in != nullptr) {
                            enc_st = md_win_encoder_encode_texture(
                                res.encoder, nv12_in, fid, capture_start_us, capture_start_us, true);
                        }
                        if (enc_mutex_locked && res.enc_keyed_mutex) {
                            (void)res.enc_keyed_mutex->ReleaseSync(0u);
                            enc_mutex_locked = false;
                        }
                    }
                }
            }
            if (enc_st == MD_OK) {
                last_encoded_us = capture_start_us;
                if (res.use_direct_bgra || md_win_encoder_is_chroma_444(res.encoder)) {
                    res.bgra_verified = true;
                }
            } else if (want_idr) {
                pipe->force_idr.store(true, std::memory_order_release);
            }
        } else if (enc_mutex_locked && res.enc_keyed_mutex) {
            (void)res.enc_keyed_mutex->ReleaseSync(0u);
        }

        /* 7. Advance pacing deadline cleanly without catchup bursts. */
        uint64_t after_us = md_now_us();
        if (!is_continuous && next_frame_us < capture_start_us) {
            next_frame_us = capture_start_us + period_us;
        } else {
            next_frame_us += period_us;
            if (next_frame_us + period_us * 2ULL < after_us) {
                next_frame_us = after_us + period_us;
            }
        }
    }

    /* Strict zero-resource teardown before worker exits. */
    res.release_all();
    pipe->running.store(false, std::memory_order_release);
    pipe->resources_held.store(false, std::memory_order_release);
    pipe->eff_backend.store((int)MD_WIN_ENC_NONE, std::memory_order_release);
    SetEvent(pipe->op_done_event);

    if (pacing_timer != nullptr) {
        CloseHandle(pacing_timer);
    }
    if (avrt_handle != nullptr) {
        (void)AvRevertMmThreadCharacteristics(avrt_handle);
    }
    if (mm_res == TIMERR_NOERROR) {
        (void)timeEndPeriod(1u);
    }
    if (com_init) {
        CoUninitialize();
    }
    return 0u;
}

extern "C" {

MdHostPermissions md_host_check_permissions(void) {
    MdHostPermissions perms{};
    DWORD sid = 0u;
    bool interactive = (ProcessIdToSessionId(GetCurrentProcessId(), &sid) != FALSE && sid > 0u);
    perms.screen_recording = interactive;
    perms.accessibility = interactive;
    return perms;
}

void md_host_request_screen_permission(void) {}
void md_host_request_accessibility_permission(void) {}
bool md_host_is_launchagent_installed(void) { return false; }
MdStatus md_host_set_launchagent_enabled(bool enabled, const char *app_exec_path) {
    (void)enabled;
    (void)app_exec_path;
    return MD_ERR_UNSUPPORTED;
}

MdStatus md_capture_create(MdVideoCodec codec,
                           uint16_t width,
                           uint16_t height,
                           uint16_t fps,
                           uint32_t bitrate_kbps,
                           MdEncodedFrameCallback cb,
                           void *cb_ctx,
                           MdCapturePipeline **out_pipe) {
    if (!out_pipe || !cb) {
        return MD_ERR_INVALID_ARG;
    }
    if (codec != MD_CODEC_HEVC && codec != MD_CODEC_H264) {
        return MD_ERR_UNSUPPORTED;
    }

    md_win_input_init();

    MdCapturePipeline *pipe = new (std::nothrow) MdCapturePipeline();
    if (!pipe) {
        return MD_ERR_NOMEM;
    }
    InitializeCriticalSection(&pipe->lock);
    InitializeCriticalSection(&pipe->audio_sync_lock);
    pipe->stop_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    pipe->wake_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    pipe->ready_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    pipe->op_done_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!pipe->stop_event || !pipe->wake_event || !pipe->ready_event || !pipe->op_done_event) {
        if (pipe->stop_event) CloseHandle(pipe->stop_event);
        if (pipe->wake_event) CloseHandle(pipe->wake_event);
        if (pipe->ready_event) CloseHandle(pipe->ready_event);
        if (pipe->op_done_event) CloseHandle(pipe->op_done_event);
        DeleteCriticalSection(&pipe->audio_sync_lock);
        DeleteCriticalSection(&pipe->lock);
        delete pipe;
        return MD_ERR_NOMEM;
    }

    pipe->cb = cb;
    pipe->cb_ctx = cb_ctx;
    pipe->codec = codec;
    if (width == 0u || height == 0u) {
        pipe->target_width = 0u;
        pipe->target_height = 0u;
    } else {
        pipe->target_width = (width >= 320u) ? width : 320u;
        pipe->target_height = (height >= 240u) ? height : 240u;
    }
    pipe->fps = clamp_win_fps(fps);
    pipe->bitrate_kbps = (bitrate_kbps > 0u) ? clamp_win_kbps(bitrate_kbps) : 65000u;
    pipe->focus_window_id = 0u;
    pipe->crop_to_window = false;
    pipe->prefer_nvenc = true;
    pipe->eff_codec.store((int)codec, std::memory_order_relaxed);
    pipe->eff_focus_window_id.store(0u, std::memory_order_relaxed);
    pipe->eff_crop_to_window.store(false, std::memory_order_relaxed);
    pipe->eff_backend.store((int)MD_WIN_ENC_NONE, std::memory_order_relaxed);

    *out_pipe = pipe;
    return MD_OK;
}

MdStatus md_capture_start(MdCapturePipeline *pipe) {
    if (!pipe) {
        return MD_ERR_INVALID_ARG;
    }
    if (pipe->running.load(std::memory_order_acquire)) {
        return MD_OK;
    }
    if (pipe->worker_thread != nullptr) {
        md_capture_stop(pipe);
    }

    ResetEvent(pipe->stop_event);
    ResetEvent(pipe->wake_event);
    ResetEvent(pipe->ready_event);
    ResetEvent(pipe->op_done_event);
    pipe->force_idr.store(true, std::memory_order_release);
    pipe->bitrate_dirty.store(false, std::memory_order_release);
    pipe->reconfig_dirty.store(false, std::memory_order_release);
    pipe->focus_dirty.store(false, std::memory_order_release);
    pipe->start_status = MD_ERR_IO;

    uintptr_t th = _beginthreadex(nullptr, 0u, capture_worker_main, pipe, 0u, nullptr);
    if (th == 0u) {
        return MD_ERR_IO;
    }
    pipe->worker_thread = reinterpret_cast<HANDLE>(th);

    DWORD wr = WaitForSingleObject(pipe->ready_event, 3000u);
    if (wr != WAIT_OBJECT_0 || pipe->start_status != MD_OK) {
        md_capture_stop(pipe);
        return (wr == WAIT_TIMEOUT) ? MD_ERR_TIMEOUT : pipe->start_status;
    }
    win_audio_sync_thread(pipe);
    return MD_OK;
}

MdStatus md_capture_set_focus_window(MdCapturePipeline *pipe, uint32_t window_id, bool crop) {
    if (!pipe) {
        return MD_ERR_INVALID_ARG;
    }
    bool want_crop = crop && (window_id != 0u);
    uint32_t wid = want_crop ? window_id : 0u;

    EnterCriticalSection(&pipe->lock);
    pipe->focus_window_id = wid;
    pipe->crop_to_window = want_crop;
    LeaveCriticalSection(&pipe->lock);

    if (!pipe->running.load(std::memory_order_acquire)) {
        pipe->eff_focus_window_id.store(wid, std::memory_order_release);
        pipe->eff_crop_to_window.store(want_crop, std::memory_order_release);
        return MD_OK;
    }

    ResetEvent(pipe->op_done_event);
    pipe->focus_dirty.store(true, std::memory_order_release);
    SetEvent(pipe->wake_event);
    (void)WaitForSingleObject(pipe->op_done_event, 2000u);
    return MD_OK;
}

MdStatus md_capture_force_keyframe(MdCapturePipeline *pipe) {
    if (!pipe) {
        return MD_ERR_INVALID_ARG;
    }
    pipe->force_idr.store(true, std::memory_order_release);
    SetEvent(pipe->wake_event);
    return MD_OK;
}

MdStatus md_capture_set_bitrate(MdCapturePipeline *pipe, uint32_t bitrate_kbps, uint32_t fps) {
    if (!pipe) {
        return MD_ERR_INVALID_ARG;
    }
    EnterCriticalSection(&pipe->lock);
    if (bitrate_kbps >= 500u) {
        pipe->bitrate_kbps = clamp_win_kbps(bitrate_kbps);
    }
    if (fps >= 10u && fps <= 144u) {
        pipe->fps = clamp_win_fps(fps);
    }
    LeaveCriticalSection(&pipe->lock);

    if (pipe->running.load(std::memory_order_acquire)) {
        pipe->bitrate_dirty.store(true, std::memory_order_release);
        SetEvent(pipe->wake_event);
    }
    return MD_OK;
}

MdStatus md_capture_reconfigure(MdCapturePipeline *pipe,
                                MdVideoCodec codec,
                                uint16_t width,
                                uint16_t height,
                                uint16_t fps,
                                uint32_t bitrate_kbps) {
    if (!pipe) {
        return MD_ERR_INVALID_ARG;
    }
    if (codec != MD_CODEC_HEVC && codec != MD_CODEC_H264) {
        return MD_ERR_UNSUPPORTED;
    }

    bool need_rebuild = false;
    EnterCriticalSection(&pipe->lock);
    uint16_t new_w = pipe->target_width;
    uint16_t new_h = pipe->target_height;
    if (width == 0u && height == 0u) {
        new_w = 0u;
        new_h = 0u;
    } else if (width >= 320u && height >= 240u) {
        new_w = width;
        new_h = height;
    }
    uint16_t new_fps = (fps >= 10u && fps <= 144u) ? clamp_win_fps(fps) : pipe->fps;
    uint32_t new_kbps = (bitrate_kbps >= 500u) ? clamp_win_kbps(bitrate_kbps) : pipe->bitrate_kbps;

    need_rebuild = (pipe->codec != codec || pipe->target_width != new_w || pipe->target_height != new_h);
    pipe->codec = codec;
    pipe->target_width = new_w;
    pipe->target_height = new_h;
    pipe->fps = new_fps;
    pipe->bitrate_kbps = new_kbps;
    LeaveCriticalSection(&pipe->lock);

    if (!pipe->running.load(std::memory_order_acquire)) {
        pipe->eff_codec.store((int)codec, std::memory_order_release);
        return MD_OK;
    }

    if (need_rebuild) {
        ResetEvent(pipe->op_done_event);
        pipe->reconfig_dirty.store(true, std::memory_order_release);
        SetEvent(pipe->wake_event);
        (void)WaitForSingleObject(pipe->op_done_event, 2000u);
    } else {
        pipe->bitrate_dirty.store(true, std::memory_order_release);
        pipe->force_idr.store(true, std::memory_order_release);
        SetEvent(pipe->wake_event);
    }
    return MD_OK;
}

bool md_capture_is_running(const MdCapturePipeline *pipe) {
    return pipe != nullptr && pipe->running.load(std::memory_order_acquire);
}

void md_capture_get_effective_focus(const MdCapturePipeline *pipe,
                                    uint32_t *out_window_id,
                                    bool *out_cropped) {
    if (!pipe) {
        if (out_window_id) *out_window_id = 0u;
        if (out_cropped) *out_cropped = false;
        return;
    }
    bool cropped = pipe->eff_crop_to_window.load(std::memory_order_acquire);
    uint32_t wid = cropped ? pipe->eff_focus_window_id.load(std::memory_order_acquire) : 0u;
    if (out_window_id) *out_window_id = wid;
    if (out_cropped) *out_cropped = cropped && (wid != 0u);
}

MdVideoCodec md_capture_get_effective_codec(const MdCapturePipeline *pipe) {
    if (!pipe) return MD_CODEC_HEVC;
    return (pipe->eff_codec.load(std::memory_order_acquire) == (int)MD_CODEC_H264)
               ? MD_CODEC_H264
               : MD_CODEC_HEVC;
}

static inline int16_t win_clamp_f32_to_i16(float v) {
    if (v >= 1.0f) return 32767;
    if (v <= -1.0f) return -32768;
    return (int16_t)(v * 32767.0f);
}

/* =========================================================================
 * Automatic Host Speaker Silencing Via Virtual Audio Sink + Crash-Safe Restore
 * ========================================================================= */

/* PKEY_Device_FriendlyName = {a45c254e-df1c-4efd-8020-67d146a850e0}, 14
 * Defined locally without <initguid.h> or propsys.lib to avoid LNK2005/LNK2019. */
static const PROPERTYKEY kFcPkeyDeviceFriendlyName = {
    {0xa45c254eu, 0xdf1cu, 0x4efdu, {0x80u, 0x20u, 0x67u, 0xd1u, 0x46u, 0xa8u, 0x50u, 0xe0u}},
    14u
};

static const CLSID kFcClsidPolicyConfigClient = {
    0x870af99cu, 0x171du, 0x4f9eu, {0xafu, 0x0du, 0xe6u, 0x3du, 0xf4u, 0x0cu, 0x2bu, 0xc9u}
};
static const IID kFcIidPolicyConfig = {
    0xf8679f50u, 0x850au, 0x41cfu, {0x9cu, 0x72u, 0x43u, 0x0fu, 0x29u, 0x02u, 0x90u, 0xc8u}
};

struct FcPolicyConfig : public IUnknown {
    virtual HRESULT STDMETHODCALLTYPE GetMixFormat(PCWSTR, WAVEFORMATEX **) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetDeviceFormat(PCWSTR, INT, WAVEFORMATEX **) = 0;
    virtual HRESULT STDMETHODCALLTYPE ResetDeviceFormat(PCWSTR) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetDeviceFormat(PCWSTR, WAVEFORMATEX *, WAVEFORMATEX *) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetProcessingPeriod(PCWSTR, INT, PINT64, PINT64) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetProcessingPeriod(PCWSTR, PINT64) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetShareMode(PCWSTR, void *) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetShareMode(PCWSTR, void *) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetPropertyValue(PCWSTR, const PROPERTYKEY &, PROPVARIANT *) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetPropertyValue(PCWSTR, const PROPERTYKEY &, PROPVARIANT *) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetDefaultEndpoint(PCWSTR wszDeviceId, ERole role) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetEndpointVisibility(PCWSTR, INT) = 0;
};

static INIT_ONCE g_audio_route_once = INIT_ONCE_STATIC_INIT;
static CRITICAL_SECTION g_audio_route_cs;
static bool g_audio_routed = false;
static std::wstring g_saved_console_id;
static std::wstring g_saved_media_id;
static std::wstring g_active_virtual_id;

static BOOL CALLBACK audio_route_init_cb(PINIT_ONCE /*once*/, PVOID /*param*/, PVOID * /*ctx*/) {
    InitializeCriticalSection(&g_audio_route_cs);
    return TRUE;
}

static void ensure_audio_route_init(void) {
    (void)InitOnceExecuteOnce(&g_audio_route_once, audio_route_init_cb, nullptr, nullptr);
}

static std::string audio_w2u(const std::wstring &ws) {
    if (ws.empty()) return std::string();
    int n = WideCharToMultiByte(CP_UTF8, 0u, ws.c_str(), (int)ws.size(), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return std::string();
    std::string out((size_t)n, '\0');
    (void)WideCharToMultiByte(CP_UTF8, 0u, ws.c_str(), (int)ws.size(), out.data(), n, nullptr, nullptr);
    return out;
}

static std::wstring audio_u2w(const std::string &us) {
    if (us.empty()) return std::wstring();
    int n = MultiByteToWideChar(CP_UTF8, 0u, us.c_str(), (int)us.size(), nullptr, 0);
    if (n <= 0) return std::wstring();
    std::wstring out((size_t)n, L'\0');
    (void)MultiByteToWideChar(CP_UTF8, 0u, us.c_str(), (int)us.size(), out.data(), n);
    return out;
}

static std::wstring audio_to_lower_w(const std::wstring &s) {
    std::wstring out;
    out.reserve(s.size());
    for (wchar_t ch : s) {
        out.push_back((wchar_t)std::towlower(ch));
    }
    return out;
}

static int win_virtual_sink_rank(const std::wstring &friendly_name) {
    std::wstring low = audio_to_lower_w(friendly_name);
    if (low.find(L"cable input") != std::wstring::npos ||
        low.find(L"vb-audio virtual cable") != std::wstring::npos) {
        return 1;
    }
    if (low.find(L"steam streaming speakers") != std::wstring::npos ||
        low.find(L"parsec virtual audio") != std::wstring::npos) {
        return 2;
    }
    if (low.find(L"voicemeeter") != std::wstring::npos) {
        return 3;
    }
    if (low.find(L"virtual audio") != std::wstring::npos ||
        low.find(L"virtual cable") != std::wstring::npos) {
        return 4;
    }
    return 0;
}

static std::wstring audio_restore_file_path(void) {
    wchar_t base[MAX_PATH]{};
    DWORD n = GetEnvironmentVariableW(L"USERPROFILE", base, MAX_PATH);
    if (n == 0u || n >= MAX_PATH) {
        n = GetEnvironmentVariableW(L"HOME", base, MAX_PATH);
    }
    if (n == 0u || n >= MAX_PATH) {
        n = GetEnvironmentVariableW(L"TEMP", base, MAX_PATH);
    }
    if (n == 0u || n >= MAX_PATH) {
        return std::wstring();
    }
    std::wstring dir(base, n);
    while (!dir.empty() && (dir.back() == L'\\' || dir.back() == L'/')) {
        dir.pop_back();
    }
    dir += L"\\.fastcontrol";
    (void)CreateDirectoryW(dir.c_str(), nullptr);
    return dir + L"\\audio_restore.txt";
}

static bool audio_write_restore_file(const std::wstring &con_id, const std::wstring &med_id) {
    if (con_id.empty()) return false;
    std::wstring path = audio_restore_file_path();
    if (path.empty()) return false;
    std::wstring tmp_path = path + L".tmp";

    std::string payload = audio_w2u(con_id) + "\n";
    if (!med_id.empty() && med_id != con_id) {
        payload += audio_w2u(med_id) + "\n";
    }

    HANDLE fh = CreateFileW(tmp_path.c_str(), GENERIC_WRITE, 0u, nullptr,
                            CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (fh == INVALID_HANDLE_VALUE) return false;
    DWORD written = 0u;
    BOOL ok = WriteFile(fh, payload.data(), (DWORD)payload.size(), &written, nullptr);
    CloseHandle(fh);
    if (ok == FALSE || written != (DWORD)payload.size()) {
        (void)DeleteFileW(tmp_path.c_str());
        return false;
    }
    if (MoveFileExW(tmp_path.c_str(), path.c_str(),
                    MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) == FALSE) {
        (void)DeleteFileW(tmp_path.c_str());
        return false;
    }
    return true;
}

static bool audio_read_restore_file(std::wstring &out_con_id, std::wstring &out_med_id) {
    out_con_id.clear();
    out_med_id.clear();
    std::wstring path = audio_restore_file_path();
    if (path.empty()) return false;

    HANDLE fh = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (fh == INVALID_HANDLE_VALUE) return false;
    char buf[1024]{};
    DWORD got = 0u;
    BOOL ok = ReadFile(fh, buf, (DWORD)(sizeof(buf) - 1u), &got, nullptr);
    CloseHandle(fh);
    if (ok == FALSE || got == 0u) return false;
    buf[got] = '\0';

    std::string text(buf, got);
    size_t nl = text.find('\n');
    std::string line1 = (nl == std::string::npos) ? text : text.substr(0u, nl);
    while (!line1.empty() && (line1.back() == '\r' || line1.back() == ' ' || line1.back() == '\t')) {
        line1.pop_back();
    }
    std::string line2;
    if (nl != std::string::npos && nl + 1u < text.size()) {
        size_t nl2 = text.find('\n', nl + 1u);
        line2 = (nl2 == std::string::npos) ? text.substr(nl + 1u) : text.substr(nl + 1u, nl2 - nl - 1u);
        while (!line2.empty() && (line2.back() == '\r' || line2.back() == ' ' || line2.back() == '\t')) {
            line2.pop_back();
        }
    }

    out_con_id = audio_u2w(line1);
    out_med_id = line2.empty() ? out_con_id : audio_u2w(line2);
    return !out_con_id.empty();
}

static void audio_delete_restore_file(void) {
    std::wstring path = audio_restore_file_path();
    if (!path.empty()) {
        (void)DeleteFileW(path.c_str());
    }
}

static std::wstring audio_get_device_id(IMMDevice *dev) {
    if (!dev) return std::wstring();
    LPWSTR wid = nullptr;
    std::wstring out;
    if (SUCCEEDED(dev->GetId(&wid)) && wid != nullptr) {
        out = wid;
        CoTaskMemFree(wid);
    }
    return out;
}

static std::wstring audio_get_friendly_name(IMMDevice *dev) {
    if (!dev) return std::wstring();
    IPropertyStore *ps = nullptr;
    std::wstring out;
    if (SUCCEEDED(dev->OpenPropertyStore(STGM_READ, &ps)) && ps != nullptr) {
        PROPVARIANT pv;
        PropVariantInit(&pv);
        if (SUCCEEDED(ps->GetValue(kFcPkeyDeviceFriendlyName, &pv)) && pv.vt == VT_LPWSTR && pv.pwszVal) {
            out = pv.pwszVal;
        }
        (void)PropVariantClear(&pv);
        ps->Release();
    }
    return out;
}

static std::wstring audio_get_default_id(IMMDeviceEnumerator *en, ERole role, std::wstring *out_name) {
    if (out_name) out_name->clear();
    if (!en) return std::wstring();
    IMMDevice *dev = nullptr;
    std::wstring id;
    if (SUCCEEDED(en->GetDefaultAudioEndpoint(eRender, role, &dev)) && dev != nullptr) {
        id = audio_get_device_id(dev);
        if (out_name) *out_name = audio_get_friendly_name(dev);
        dev->Release();
    }
    return id;
}

static bool audio_is_device_active(IMMDeviceEnumerator *en, const std::wstring &dev_id) {
    if (!en || dev_id.empty()) return false;
    IMMDevice *dev = nullptr;
    bool active = false;
    if (SUCCEEDED(en->GetDevice(dev_id.c_str(), &dev)) && dev != nullptr) {
        DWORD state = 0u;
        if (SUCCEEDED(dev->GetState(&state)) && state == DEVICE_STATE_ACTIVE) {
            active = true;
        }
        dev->Release();
    }
    return active;
}

static bool audio_find_endpoints(IMMDeviceEnumerator *en,
                                 std::wstring *out_best_virtual_id,
                                 std::wstring *out_first_physical_id) {
    if (out_best_virtual_id) out_best_virtual_id->clear();
    if (out_first_physical_id) out_first_physical_id->clear();
    if (!en) return false;

    IMMDeviceCollection *col = nullptr;
    if (FAILED(en->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &col)) || !col) {
        return false;
    }

    UINT count = 0u;
    (void)col->GetCount(&count);
    int best_rank = 1000;
    for (UINT i = 0u; i < count; ++i) {
        IMMDevice *dev = nullptr;
        if (FAILED(col->Item(i, &dev)) || !dev) continue;
        std::wstring id = audio_get_device_id(dev);
        std::wstring name = audio_get_friendly_name(dev);
        dev->Release();
        if (id.empty()) continue;

        int rank = win_virtual_sink_rank(name);
        if (rank > 0) {
            if (rank < best_rank && out_best_virtual_id) {
                best_rank = rank;
                *out_best_virtual_id = id;
            }
        } else if (out_first_physical_id && out_first_physical_id->empty()) {
            *out_first_physical_id = id;
        }
    }

    col->Release();
    return (out_best_virtual_id && !out_best_virtual_id->empty());
}

static void audio_ensure_virtual_sink_unmuted(IMMDeviceEnumerator *en, const std::wstring &virt_id) {
    if (!en || virt_id.empty()) return;
    IMMDevice *dev = nullptr;
    if (FAILED(en->GetDevice(virt_id.c_str(), &dev)) || !dev) return;

    IAudioEndpointVolume *epv = nullptr;
    if (SUCCEEDED(dev->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr,
                                reinterpret_cast<void **>(&epv))) && epv != nullptr) {
        BOOL muted = FALSE;
        if (SUCCEEDED(epv->GetMute(&muted)) && muted != FALSE) {
            (void)epv->SetMute(FALSE, nullptr);
        }
        float vol = 1.0f;
        if (SUCCEEDED(epv->GetMasterVolumeLevelScalar(&vol)) && vol < 0.5f) {
            (void)epv->SetMasterVolumeLevelScalar(1.0f, nullptr);
        }
        epv->Release();
    }
    dev->Release();
}

static bool win_audio_route_activate(IMMDeviceEnumerator *en,
                                     std::wstring *out_virtual_id) {
    if (out_virtual_id) out_virtual_id->clear();
    if (!en) return false;
    ensure_audio_route_init();

    EnterCriticalSection(&g_audio_route_cs);

    std::wstring virt_id;
    std::wstring phys_fallback_id;
    if (!audio_find_endpoints(en, &virt_id, &phys_fallback_id) || virt_id.empty()) {
        LeaveCriticalSection(&g_audio_route_cs);
        return false;
    }

    std::wstring cur_con_name, cur_med_name;
    std::wstring cur_con_id = audio_get_default_id(en, eConsole, &cur_con_name);
    std::wstring cur_med_id = audio_get_default_id(en, eMultimedia, &cur_med_name);

    if (!g_audio_routed) {
        if (!cur_con_id.empty() && win_virtual_sink_rank(cur_con_name) == 0) {
            g_saved_console_id = cur_con_id;
            g_saved_media_id = (!cur_med_id.empty() && win_virtual_sink_rank(cur_med_name) == 0)
                                   ? cur_med_id
                                   : cur_con_id;
            (void)audio_write_restore_file(g_saved_console_id, g_saved_media_id);
        } else {
            /* Already on virtual sink (e.g. crash leftover): recover saved physical endpoint. */
            if (!audio_read_restore_file(g_saved_console_id, g_saved_media_id) &&
                !phys_fallback_id.empty()) {
                g_saved_console_id = phys_fallback_id;
                g_saved_media_id = phys_fallback_id;
                (void)audio_write_restore_file(g_saved_console_id, g_saved_media_id);
            }
        }
    }

    bool switched = false;
    FcPolicyConfig *pc = nullptr;
    if (SUCCEEDED(CoCreateInstance(kFcClsidPolicyConfigClient, nullptr, CLSCTX_ALL,
                                   kFcIidPolicyConfig,
                                   reinterpret_cast<void **>(&pc))) && pc != nullptr) {
        HRESULT hr_con = pc->SetDefaultEndpoint(virt_id.c_str(), eConsole);
        HRESULT hr_med = pc->SetDefaultEndpoint(virt_id.c_str(), eMultimedia);
        if (SUCCEEDED(hr_con) || SUCCEEDED(hr_med)) {
            switched = true;
        }
        pc->Release();
    }

    if (switched) {
        audio_ensure_virtual_sink_unmuted(en, virt_id);
        g_active_virtual_id = virt_id;
        g_audio_routed = true;
        if (out_virtual_id) *out_virtual_id = virt_id;
    }

    LeaveCriticalSection(&g_audio_route_cs);
    return switched;
}

static void win_audio_route_restore(IMMDeviceEnumerator *opt_en) {
    ensure_audio_route_init();

    EnterCriticalSection(&g_audio_route_cs);

    std::wstring con_id = g_saved_console_id;
    std::wstring med_id = g_saved_media_id;
    bool need_restore = g_audio_routed;

    if (!need_restore) {
        std::wstring path = audio_restore_file_path();
        if (path.empty() || GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) {
            LeaveCriticalSection(&g_audio_route_cs);
            return;
        }
        if (audio_read_restore_file(con_id, med_id)) {
            need_restore = true;
        } else {
            audio_delete_restore_file();
            LeaveCriticalSection(&g_audio_route_cs);
            return;
        }
    }

    if (need_restore) {
        HRESULT co_hr = E_FAIL;
        bool co_init = false;
        IMMDeviceEnumerator *en = opt_en;
        bool own_en = false;

        if (!en) {
            co_hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
            co_init = SUCCEEDED(co_hr);
            if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                           __uuidof(IMMDeviceEnumerator),
                                           reinterpret_cast<void **>(&en))) && en != nullptr) {
                own_en = true;
            }
        }

        if (en != nullptr) {
            std::wstring phys_fallback;
            (void)audio_find_endpoints(en, nullptr, &phys_fallback);
            if (!audio_is_device_active(en, con_id)) {
                con_id = phys_fallback;
            }
            if (!audio_is_device_active(en, med_id)) {
                med_id = con_id;
            }

            if (!con_id.empty()) {
                FcPolicyConfig *pc = nullptr;
                if (SUCCEEDED(CoCreateInstance(kFcClsidPolicyConfigClient, nullptr, CLSCTX_ALL,
                                               kFcIidPolicyConfig,
                                               reinterpret_cast<void **>(&pc))) && pc != nullptr) {
                    (void)pc->SetDefaultEndpoint(con_id.c_str(), eConsole);
                    (void)pc->SetDefaultEndpoint(med_id.empty() ? con_id.c_str() : med_id.c_str(),
                                                 eMultimedia);
                    pc->Release();
                }
            }
            if (own_en) en->Release();
        }
        if (co_init) {
            CoUninitialize();
        }

        audio_delete_restore_file();
        g_audio_routed = false;
        g_saved_console_id.clear();
        g_saved_media_id.clear();
        g_active_virtual_id.clear();
    }

    LeaveCriticalSection(&g_audio_route_cs);
}

static void audio_decode_frame_stereo(const BYTE *data,
                                      UINT32 frame_idx,
                                      uint16_t ch,
                                      uint16_t bits,
                                      bool is_float,
                                      float *out_l,
                                      float *out_r) {
    float l = 0.0f;
    float r = 0.0f;
    if (is_float && bits == 32u) {
        const float *f = reinterpret_cast<const float *>(data) + (size_t)frame_idx * ch;
        l = f[0];
        r = (ch >= 2u) ? f[1] : l;
        if (ch >= 6u) {
            /* Mix center and surround gently into stereo so 5.1/7.1 dialogue is preserved. */
            float c = f[2] * 0.707f;
            l += c + f[4] * 0.5f;
            r += c + f[5] * 0.5f;
        }
    } else if (bits == 16u) {
        const int16_t *s = reinterpret_cast<const int16_t *>(data) + (size_t)frame_idx * ch;
        l = (float)s[0] / 32768.0f;
        r = (ch >= 2u) ? ((float)s[1] / 32768.0f) : l;
    } else if (bits == 32u) {
        const int32_t *s = reinterpret_cast<const int32_t *>(data) + (size_t)frame_idx * ch;
        l = (float)((double)s[0] / 2147483648.0);
        r = (ch >= 2u) ? (float)((double)s[1] / 2147483648.0) : l;
    } else if (bits == 24u) {
        const uint8_t *p = data + (size_t)frame_idx * ch * 3u;
        auto read_s24 = [](const uint8_t *b) -> float {
            int32_t v = ((int32_t)b[0]) | ((int32_t)b[1] << 8) | ((int32_t)(int8_t)b[2] << 16);
            return (float)v / 8388608.0f;
        };
        l = read_s24(p);
        r = (ch >= 2u) ? read_s24(p + 3u) : l;
    }
    *out_l = l;
    *out_r = r;
}

static void audio_topup_silent_keepalive(IAudioClient *ka_client,
                                         IAudioRenderClient *ka_render,
                                         UINT32 ka_buf_frames) {
    if (!ka_client || !ka_render || ka_buf_frames == 0u) return;
    UINT32 padding = 0u;
    if (FAILED(ka_client->GetCurrentPadding(&padding)) || padding >= ka_buf_frames) {
        return;
    }
    UINT32 avail = ka_buf_frames - padding;
    if (avail == 0u) return;
    BYTE *buf = nullptr;
    if (SUCCEEDED(ka_render->GetBuffer(avail, &buf))) {
        (void)ka_render->ReleaseBuffer(avail, AUDCLNT_BUFFERFLAGS_SILENT);
    }
}

static unsigned __stdcall win_audio_loopback_thread(void *arg) {
    MdCapturePipeline *pipe = static_cast<MdCapturePipeline *>(arg);
    if (!pipe) return 0u;

    HRESULT co_hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    bool co_init = SUCCEEDED(co_hr);

    DWORD task_idx = 0u;
    HANDLE mmcss = AvSetMmThreadCharacteristicsW(L"Pro Audio", &task_idx);

    constexpr uint32_t kOutSr = 48000u;
    constexpr uint32_t kPktFrames = 240u; /* 5 ms @ 48 kHz = 960 bytes stereo PCM16 */
    int16_t accum[kPktFrames * 2u];
    uint32_t accum_frames = 0u;
    uint32_t silent_chunks = 0u;

    while (WaitForSingleObject(pipe->audio_stop_event, 0u) == WAIT_TIMEOUT) {
        IMMDeviceEnumerator *enumerator = nullptr;
        IMMDevice *device = nullptr;
        IAudioClient *client = nullptr;
        IAudioCaptureClient *cap = nullptr;
        IAudioClient *ka_client = nullptr;
        IAudioRenderClient *ka_render = nullptr;
        UINT32 ka_buf_frames = 0u;
        WAVEFORMATEX *mix_fmt = nullptr;
        bool mix_is_float = false;
        uint32_t src_sr = kOutSr;
        uint16_t src_ch = 2u;
        uint16_t src_bits = 32u;
        bool using_virtual_sink = false;
        std::wstring captured_dev_id;

        HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                      __uuidof(IMMDeviceEnumerator),
                                      reinterpret_cast<void **>(&enumerator));
        if (SUCCEEDED(hr) && enumerator) {
            std::wstring virt_id;
            if (win_audio_route_activate(enumerator, &virt_id) && !virt_id.empty()) {
                hr = enumerator->GetDevice(virt_id.c_str(), &device);
                if (SUCCEEDED(hr) && device) {
                    using_virtual_sink = true;
                    captured_dev_id = virt_id;
                }
            }
            if (!device) {
                hr = enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device);
                if (SUCCEEDED(hr) && device) {
                    captured_dev_id = audio_get_device_id(device);
                }
            }
        }
        if (SUCCEEDED(hr) && device) {
            hr = device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                  reinterpret_cast<void **>(&client));
        }
        if (SUCCEEDED(hr) && client) {
            /* Always initialize loopback with native GetMixFormat (never AUTOCONVERTPCM | LOOPBACK)
             * and convert/resample cleanly in software to 48000 Hz stereo PCM16. */
            hr = client->GetMixFormat(&mix_fmt);
            if (SUCCEEDED(hr) && mix_fmt) {
                hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED,
                                        AUDCLNT_STREAMFLAGS_LOOPBACK,
                                        200000, 0, mix_fmt, nullptr);
                if (SUCCEEDED(hr)) {
                    src_sr = mix_fmt->nSamplesPerSec ? mix_fmt->nSamplesPerSec : kOutSr;
                    src_ch = mix_fmt->nChannels ? mix_fmt->nChannels : 2u;
                    src_bits = mix_fmt->wBitsPerSample;
                    if (mix_fmt->wFormatTag == WAVE_FORMAT_IEEE_FLOAT) {
                        mix_is_float = true;
                    } else if (mix_fmt->wFormatTag == WAVE_FORMAT_EXTENSIBLE &&
                               mix_fmt->cbSize >= 22u) {
                        const WAVEFORMATEXTENSIBLE *ext =
                            reinterpret_cast<const WAVEFORMATEXTENSIBLE *>(mix_fmt);
                        mix_is_float =
                            (IsEqualGUID(ext->SubFormat, KSDATAFORMAT_SUBTYPE_IEEE_FLOAT) != 0);
                    }
                }
            }
        }
        if (SUCCEEDED(hr) && client) {
            hr = client->GetService(__uuidof(IAudioCaptureClient),
                                    reinterpret_cast<void **>(&cap));
        }
        if (SUCCEEDED(hr) && using_virtual_sink && device && mix_fmt) {
            /* Open silent shared-mode render keepalive on the virtual sink (0.000 dB total silence)
             * so WASAPI keeps the mixer clock warm and captures brief UI chimes from sample 0. */
            if (SUCCEEDED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                           reinterpret_cast<void **>(&ka_client))) && ka_client) {
                if (SUCCEEDED(ka_client->Initialize(AUDCLNT_SHAREMODE_SHARED, 0u,
                                                    1000000, 0, mix_fmt, nullptr)) &&
                    SUCCEEDED(ka_client->GetBufferSize(&ka_buf_frames)) &&
                    SUCCEEDED(ka_client->GetService(__uuidof(IAudioRenderClient),
                                                    reinterpret_cast<void **>(&ka_render))) &&
                    ka_render) {
                    audio_topup_silent_keepalive(ka_client, ka_render, ka_buf_frames);
                    (void)ka_client->Start();
                } else {
                    safe_release(ka_render);
                    safe_release(ka_client);
                    ka_buf_frames = 0u;
                }
            }
        }
        if (SUCCEEDED(hr) && client && cap) {
            hr = client->Start();
        }
        if (FAILED(hr) || !client || !cap) {
            if (ka_client) (void)ka_client->Stop();
            safe_release(ka_render);
            safe_release(ka_client);
            if (mix_fmt) CoTaskMemFree(mix_fmt);
            safe_release(cap);
            safe_release(client);
            safe_release(device);
            safe_release(enumerator);
            (void)WaitForSingleObject(pipe->audio_stop_event, 300u);
            continue;
        }

        accum_frames = 0u;
        float rs_prev_l = 0.0f;
        float rs_prev_r = 0.0f;
        bool rs_has_prev = false;
        double rs_phase = 0.0;
        const double rs_step = (double)src_sr / (double)kOutSr;
        ULONGLONG last_dev_check_ms = GetTickCount64();

        auto emit_sample = [&](float fl, float fr, uint64_t now_us) {
            accum[accum_frames * 2u + 0u] = win_clamp_f32_to_i16(fl);
            accum[accum_frames * 2u + 1u] = win_clamp_f32_to_i16(fr);
            accum_frames++;
            if (accum_frames == kPktFrames) {
                bool all_zero = true;
                for (size_t k = 0u; k < kPktFrames * 2u; ++k) {
                    if (accum[k] != 0) {
                        all_zero = false;
                        break;
                    }
                }
                if (all_zero) {
                    if (silent_chunks < 1000u) silent_chunks++;
                } else {
                    silent_chunks = 0u;
                }
                if (silent_chunks <= 60u) {
                    MdWinAudioCallback acb = nullptr;
                    void *actx = nullptr;
                    bool active = false;
                    EnterCriticalSection(&pipe->lock);
                    active = pipe->capture_audio;
                    acb = pipe->audio_cb;
                    actx = pipe->audio_cb_ctx;
                    LeaveCriticalSection(&pipe->lock);
                    if (active && acb) {
                        uint32_t seq = pipe->next_audio_seq.fetch_add(1u, std::memory_order_acq_rel) + 1u;
                        acb(actx,
                            reinterpret_cast<const uint8_t *>(accum),
                            sizeof(accum),
                            seq,
                            now_us,
                            kOutSr,
                            2u,
                            MD_AUDIO_FMT_PCM16,
                            (uint16_t)kPktFrames);
                    }
                }
                accum_frames = 0u;
            }
        };

        while (WaitForSingleObject(pipe->audio_stop_event, 4u) == WAIT_TIMEOUT) {
            if (ka_client && ka_render) {
                audio_topup_silent_keepalive(ka_client, ka_render, ka_buf_frames);
            }

            /* Periodically check default endpoint changes (fallback mode) or device removal. */
            ULONGLONG now_tick = GetTickCount64();
            if (now_tick >= last_dev_check_ms + 500u) {
                last_dev_check_ms = now_tick;
                if (!using_virtual_sink) {
                    std::wstring cur_def = audio_get_default_id(enumerator, eConsole, nullptr);
                    if (!cur_def.empty() && cur_def != captured_dev_id) {
                        break;
                    }
                } else if (!audio_is_device_active(enumerator, captured_dev_id)) {
                    break;
                }
            }

            UINT32 pkt_frames = 0u;
            HRESULT p_hr = cap->GetNextPacketSize(&pkt_frames);
            if (FAILED(p_hr)) {
                break;
            }
            while (pkt_frames > 0u) {
                BYTE *data = nullptr;
                UINT32 num_frames = 0u;
                DWORD bflags = 0u;
                p_hr = cap->GetBuffer(&data, &num_frames, &bflags, nullptr, nullptr);
                if (FAILED(p_hr)) {
                    pkt_frames = 0u;
                    break;
                }

                if (num_frames > 0u) {
                    bool is_silent_buf = ((bflags & AUDCLNT_BUFFERFLAGS_SILENT) != 0u) || (data == nullptr);
                    uint64_t now_us = md_now_us();

                    if (src_sr == kOutSr) {
                        for (UINT32 i = 0u; i < num_frames; ++i) {
                            float fl = 0.0f, fr = 0.0f;
                            if (!is_silent_buf) {
                                audio_decode_frame_stereo(data, i, src_ch, src_bits, mix_is_float, &fl, &fr);
                            }
                            emit_sample(fl, fr, now_us);
                        }
                    } else {
                        for (UINT32 i = 0u; i < num_frames; ++i) {
                            float cur_l = 0.0f, cur_r = 0.0f;
                            if (!is_silent_buf) {
                                audio_decode_frame_stereo(data, i, src_ch, src_bits, mix_is_float, &cur_l, &cur_r);
                            }
                            if (!rs_has_prev) {
                                rs_prev_l = cur_l;
                                rs_prev_r = cur_r;
                                rs_has_prev = true;
                            }
                            while (rs_phase < 1.0) {
                                float alpha = (float)rs_phase;
                                float ol = rs_prev_l + (cur_l - rs_prev_l) * alpha;
                                float or_ = rs_prev_r + (cur_r - rs_prev_r) * alpha;
                                emit_sample(ol, or_, now_us);
                                rs_phase += rs_step;
                            }
                            rs_phase -= 1.0;
                            rs_prev_l = cur_l;
                            rs_prev_r = cur_r;
                        }
                    }
                }

                (void)cap->ReleaseBuffer(num_frames);
                if (FAILED(cap->GetNextPacketSize(&pkt_frames))) {
                    p_hr = AUDCLNT_E_DEVICE_INVALIDATED;
                    break;
                }
            }
            if (p_hr == AUDCLNT_E_DEVICE_INVALIDATED) {
                break;
            }
        }

        if (ka_client) (void)ka_client->Stop();
        safe_release(ka_render);
        safe_release(ka_client);
        (void)client->Stop();
        if (mix_fmt) CoTaskMemFree(mix_fmt);
        safe_release(cap);
        safe_release(client);
        safe_release(device);
        safe_release(enumerator);
        if (WaitForSingleObject(pipe->audio_stop_event, 0u) == WAIT_TIMEOUT) {
            (void)WaitForSingleObject(pipe->audio_stop_event, 200u);
        }
    }

    /* Always restore the user's original physical playback device when loopback ends. */
    win_audio_route_restore(nullptr);

    if (mmcss) AvRevertMmThreadCharacteristics(mmcss);
    if (co_init) CoUninitialize();
    return 0u;
}

extern "C" void md_win_audio_restore_if_pending(void);
extern "C" void md_win_audio_restore_if_pending(void) {
    win_audio_route_restore(nullptr);
}

static void win_audio_sync_thread(MdCapturePipeline *pipe) {
    if (!pipe) return;
    /* Serialize audio thread start/stop (lock order: audio_sync_lock -> pipe->lock).
     * Never taken by win_audio_loopback_thread, so joining INFINITE here is deadlock-free
     * and guarantees pipe/audio_stop_event/lock stay alive until the thread exits. */
    EnterCriticalSection(&pipe->audio_sync_lock);
    bool want = false;
    EnterCriticalSection(&pipe->lock);
    want = pipe->capture_audio && pipe->audio_cb != nullptr && pipe->running.load(std::memory_order_acquire);
    HANDLE cur_thread = pipe->audio_thread;
    if (want && cur_thread == nullptr) {
        if (pipe->audio_stop_event == nullptr) {
            pipe->audio_stop_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        } else {
            ResetEvent(pipe->audio_stop_event);
        }
        if (pipe->audio_stop_event != nullptr) {
            uintptr_t th = _beginthreadex(nullptr, 0u, win_audio_loopback_thread, pipe, 0u, nullptr);
            if (th != 0u) {
                pipe->audio_thread = reinterpret_cast<HANDLE>(th);
            }
        }
        LeaveCriticalSection(&pipe->lock);
        LeaveCriticalSection(&pipe->audio_sync_lock);
        return;
    }
    if (!want && cur_thread != nullptr) {
        pipe->audio_thread = nullptr;
        HANDLE stop_ev = pipe->audio_stop_event;
        LeaveCriticalSection(&pipe->lock);
        if (stop_ev) SetEvent(stop_ev);
        (void)WaitForSingleObject(cur_thread, INFINITE);
        CloseHandle(cur_thread);
        win_audio_route_restore(nullptr);
        LeaveCriticalSection(&pipe->audio_sync_lock);
        return;
    }
    LeaveCriticalSection(&pipe->lock);
    if (!want) {
        win_audio_route_restore(nullptr);
    }
    LeaveCriticalSection(&pipe->audio_sync_lock);
}

void md_capture_stop(MdCapturePipeline *pipe) {
    if (!pipe) {
        return;
    }
    pipe->running.store(false, std::memory_order_release);
    win_audio_sync_thread(pipe);
    SetEvent(pipe->stop_event);
    SetEvent(pipe->wake_event);
    if (pipe->worker_thread != nullptr) {
        (void)WaitForSingleObject(pipe->worker_thread, INFINITE);
        CloseHandle(pipe->worker_thread);
        pipe->worker_thread = nullptr;
    }
}

void md_capture_destroy(MdCapturePipeline *pipe) {
    if (!pipe) {
        return;
    }
    md_capture_stop(pipe);
    if (pipe->audio_stop_event) CloseHandle(pipe->audio_stop_event);
    if (pipe->stop_event) CloseHandle(pipe->stop_event);
    if (pipe->wake_event) CloseHandle(pipe->wake_event);
    if (pipe->ready_event) CloseHandle(pipe->ready_event);
    if (pipe->op_done_event) CloseHandle(pipe->op_done_event);
    DeleteCriticalSection(&pipe->audio_sync_lock);
    DeleteCriticalSection(&pipe->lock);
    delete pipe;
}

const char *md_win_capture_get_backend_name(const MdCapturePipeline *pipe) {
    if (!pipe) return "none";
    int b = pipe->eff_backend.load(std::memory_order_acquire);
    if (b == (int)MD_WIN_ENC_NVENC) return "nvenc";
    if (b == (int)MD_WIN_ENC_MFT) return "mft";
    return "none";
}

bool md_win_capture_has_retained_resources(const MdCapturePipeline *pipe) {
    if (!pipe) return false;
    return pipe->resources_held.load(std::memory_order_acquire) ||
           pipe->worker_thread != nullptr;
}

void md_win_capture_set_prefer_nvenc(MdCapturePipeline *pipe, bool prefer_nvenc) {
    if (!pipe) return;
    EnterCriticalSection(&pipe->lock);
    pipe->prefer_nvenc = prefer_nvenc;
    LeaveCriticalSection(&pipe->lock);
}

void md_win_capture_set_continuous_mode(MdCapturePipeline *pipe, bool continuous) {
    if (!pipe) return;
    pipe->continuous_mode.store(continuous, std::memory_order_release);
    if (pipe->wake_event != nullptr) {
        SetEvent(pipe->wake_event);
    }
}

void md_win_capture_set_chroma_444(MdCapturePipeline *pipe, bool chroma_444) {
    if (!pipe) return;
    bool changed = false;
    EnterCriticalSection(&pipe->lock);
    if (pipe->chroma_444 != chroma_444) {
        pipe->chroma_444 = chroma_444;
        changed = true;
    }
    LeaveCriticalSection(&pipe->lock);
    if (changed && pipe->running.load(std::memory_order_acquire)) {
        pipe->reconfig_dirty.store(true, std::memory_order_release);
        if (pipe->wake_event != nullptr) SetEvent(pipe->wake_event);
    }
}

void md_win_capture_set_client_cursor(MdCapturePipeline *pipe,
                                      bool client_cursor,
                                      MdWinCursorShapeCallback cb,
                                      void *cb_ctx) {
    if (!pipe) return;
    EnterCriticalSection(&pipe->lock);
    pipe->client_cursor = client_cursor;
    pipe->cursor_cb = cb;
    pipe->cursor_cb_ctx = cb_ctx;
    LeaveCriticalSection(&pipe->lock);
    if (client_cursor) {
        pipe->cursor_resend.store(true, std::memory_order_release);
    }
    if (pipe->wake_event != nullptr) SetEvent(pipe->wake_event);
}

void md_win_capture_set_audio(MdCapturePipeline *pipe,
                              bool enabled,
                              MdWinAudioCallback cb,
                              void *cb_ctx) {
    if (!pipe) return;
    EnterCriticalSection(&pipe->lock);
    pipe->capture_audio = enabled;
    pipe->audio_cb = cb;
    pipe->audio_cb_ctx = cb_ctx;
    LeaveCriticalSection(&pipe->lock);
    win_audio_sync_thread(pipe);
}

bool md_win_capture_get_output_size(const MdCapturePipeline *pipe,
                                    uint16_t *out_w,
                                    uint16_t *out_h) {
    if (!pipe) return false;
    uint16_t w = pipe->eff_out_w.load(std::memory_order_acquire);
    uint16_t h = pipe->eff_out_h.load(std::memory_order_acquire);
    if (out_w) *out_w = w;
    if (out_h) *out_h = h;
    return (w > 0u && h > 0u);
}

} /* extern "C" */
