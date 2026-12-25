// Repeatable Offscreen Multi-Renderer Flicker Benchmark (Step 4a / 4b).
//
// Evaluates the exact shipping reconstruction paths for all three renderers:
//   1. CPU       : UniversalTeacherEngine::compose_edit_rgba16f (with stabilize_async_display_edit)
//   2. DX12      : Dx12Hybrid (shipping HLSL ps/csProxy offscreen composition swapchain)
//   3. Vulkan    : ApexRenderer (shipping SPIR-V vk_apex_reconstruct.frag verify readback)
//
// Scenes (100% deterministic, zero external assets, works locked or unlocked):
//   - still        : textured static world with realistic async NPU keyframe DC + micro shimmer
//   - pan          : smooth horizontal camera pan (+240 px/s) -> surface-attached temporal RMS
//   - moving_obj   : static background + moving bright green-sleeve object -> bg flicker + wake trail MAE
//   - light_change : real +0.18 scene+edit exposure step at t=250 ms -> settling lag (ms to 90% step)
//   - hard_cut     : abrupt full-scene cut at t=250 ms -> frame-0 cut error vs fresh target
//
// Evaluates NPU correction rates 12.5, 25.0, and 42.0 Hz at 120 FPS display rate, plus
// 30 FPS display rate to expose the FPS-dependence of CPU's per-displayed-frame filter.
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11_4.h>
#include <d3d12.h>
#include <d3d11on12.h>
#include <d3dcompiler.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>
using Microsoft::WRL::ComPtr;

#include "gpu_readback.hpp"
#include "hybrid_shader.hpp"
#define HEXEN_DX12_REPLAY
#include "dx12_hybrid.hpp"
#include "vulkan_apex.hpp"
#include "universal_teacher_engine.hpp"
#include "gpu_antiflicker.hpp"
#include "third_party/json.hpp"

using Json = nlohmann::json;

namespace {

constexpr int kW = 960;
constexpr int kH = 540;
constexpr int kGW = 384;
constexpr int kGH = 224;
constexpr double kDurationMs = 800.0;

struct Settings {
    int width, height, out_width, out_height, action, hdr;
    float white;
    int rounded;
};
struct Pose {
    float x, y, gain, age;
    int cx, cy, lock, regional;
};

inline float f16_to_f32(uint16_t h) {
    uint32_t s = uint32_t(h & 0x8000u) << 16;
    uint32_t e = (h >> 10) & 0x1Fu;
    uint32_t m = h & 0x3FFu;
    uint32_t o = 0;
    if (e == 0) {
        if (m == 0) o = s;
        else {
            int k = -14;
            while ((m & 0x400u) == 0) { m <<= 1; --k; }
            m &= 0x3FFu;
            o = s | (uint32_t(k + 127) << 23) | (m << 13);
        }
    } else if (e == 31) {
        o = s | 0x7F800000u | (m << 13);
    } else {
        o = s | ((e + 112u) << 23) | (m << 13);
    }
    float f = 0.0f;
    std::memcpy(&f, &o, 4);
    return f;
}

inline uint16_t f32_to_f16(float f) {
    uint32_t x = 0;
    std::memcpy(&x, &f, 4);
    uint32_t s = (x >> 16) & 0x8000u;
    int32_t e = int32_t((x >> 23) & 0xFFu) - 127 + 15;
    uint32_t m = x & 0x7FFFFFu;
    if (e <= 0) return uint16_t(s);
    if (e >= 31) return uint16_t(s | 0x7C00u);
    return uint16_t(s | (uint32_t(e) << 10) | (m >> 13));
}

inline float hash_signed(uint32_t a, uint32_t b, uint32_t c) {
    uint32_t h = a * 73856093u ^ b * 19349663u ^ c * 83492791u;
    h ^= h >> 16;
    h *= 0x7feb352du;
    h ^= h >> 15;
    return (float(h & 0xFFFFu) / 32767.5f) - 1.0f;
}

double qpc_ms() {
    static double scale = [] {
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        return 1000.0 / double(f.QuadPart);
    }();
    LARGE_INTEGER t{};
    QueryPerformanceCounter(&t);
    return double(t.QuadPart) * scale;
}

enum class SceneKind { Still, Pan, MovingObj, LightChange, HardCut };

const char* scene_name(SceneKind k) {
    switch (k) {
        case SceneKind::Still:       return "still";
        case SceneKind::Pan:         return "pan";
        case SceneKind::MovingObj:   return "moving_obj";
        case SceneKind::LightChange: return "light_change";
        case SceneKind::HardCut:     return "hard_cut";
        default:                     return "unknown";
    }
}

// Generate deterministic HDR FP16 linear scene pixel at (x, y) for time t_ms.
void synth_frame_f16(SceneKind scene, double t_ms, double step_t_ms, std::vector<uint16_t>& out_rgba16f,
                     float& out_world_pan_px, int& out_obj_x0) {
    out_rgba16f.resize(size_t(kW) * size_t(kH) * 4u);
    out_world_pan_px = (scene == SceneKind::Pan) ? float(t_ms * 0.24) : 0.0f;  // +240 px/s
    out_obj_x0 = (scene == SceneKind::MovingObj) ? int(140.0 + t_ms * 0.36) : -1000;
    const bool after_step = (t_ms >= step_t_ms - 0.01);
    const float light_gain = (scene == SceneKind::LightChange && after_step) ? 1.55f : 1.0f;
    const bool cut_b = (scene == SceneKind::HardCut && after_step);

    for (int y = 0; y < kH; ++y) {
        uint16_t* row = out_rgba16f.data() + size_t(y) * size_t(kW) * 4u;
        const float ny = float(y) / float(kH);
        for (int x = 0; x < kW; ++x) {
            float wx = float(x) + out_world_pan_px;
            float nx = std::fmod(wx, float(kW)) / float(kW);
            float r, g, b;
            if (!cut_b) {
                // Warm forest/stone world with foliage texture and depth shading
                const float foli = 0.06f * std::sin(wx * 0.085f) * std::cos(float(y) * 0.095f);
                const float band = (((int(wx) / 48) + (y / 48)) & 1) ? 0.045f : -0.025f;
                r = (0.20f + 0.30f * nx + foli + band) * light_gain;
                g = (0.18f + 0.26f * ny + 0.8f * foli + band) * light_gain;
                b = (0.14f + 0.16f * (1.0f - nx) - 0.5f * foli) * light_gain;
                // Moving bright green-sleeve character box (128x144)
                if (scene == SceneKind::MovingObj &&
                    x >= out_obj_x0 && x < out_obj_x0 + 128 &&
                    y >= 190 && y < 334) {
                    const float lx = float(x - out_obj_x0) / 128.0f;
                    const float ly = float(y - 190) / 144.0f;
                    r = 0.10f + 0.08f * lx;
                    g = 0.52f + 0.18f * ly;
                    b = 0.12f + 0.06f * (1.0f - lx);
                }
            } else {
                // Scene B after hard cut: cool moonlit courtyard with totally distinct structure
                const float tile = (((x / 32) ^ (y / 32)) & 1) ? 0.08f : 0.0f;
                r = 0.09f + 0.10f * (1.0f - ny) + 0.4f * tile;
                g = 0.16f + 0.20f * (1.0f - nx) + 0.6f * tile;
                b = 0.34f + 0.28f * ny + tile;
            }
            r = std::max(0.01f, r);
            g = std::max(0.01f, g);
            b = std::max(0.01f, b);
            row[x * 4 + 0] = f32_to_f16(r);
            row[x * 4 + 1] = f32_to_f16(g);
            row[x * 4 + 2] = f32_to_f16(b);
            row[x * 4 + 3] = f32_to_f16(1.0f);
        }
    }
}

// Synthesize an async NPU edit grid (RGB float32, kGW*kGH*3) for a captured keyframe.
// Includes both deterministic world-locked relighting AND realistic post-decode neural
// flicker (global DC breath + per-cell micro shimmer) when add_noise == true.
void synth_npu_edit(SceneKind scene, double key_t_ms, double step_t_ms, uint32_t key_idx,
                    const std::vector<float>& key_proxy, bool add_noise,
                    std::vector<float>& out_edit) {
    out_edit.resize(size_t(kGW) * size_t(kGH) * 3u);
    const bool after_step = (key_t_ms >= step_t_ms - 0.01);
    const bool cut_b = (scene == SceneKind::HardCut && after_step);
    const float pan_cells = (scene == SceneKind::Pan) ? (float(key_t_ms * 0.24) * float(kGW) / float(kW)) : 0.0f;

    // Realistic async keyframe global DC flicker (alternating warm/cool exposure breath)
    const float dc_sign = (key_idx & 1u) ? 1.0f : -1.0f;
    const float dc_r = add_noise ? (0.015f * dc_sign + 0.004f * hash_signed(key_idx, 1u, 11u)) : 0.0f;
    const float dc_g = add_noise ? (0.014f * dc_sign + 0.004f * hash_signed(key_idx, 2u, 22u)) : 0.0f;
    const float dc_b = add_noise ? (0.012f * dc_sign + 0.004f * hash_signed(key_idx, 3u, 33u)) : 0.0f;

    for (int gy = 0; gy < kGH; ++gy) {
        const float ny = float(gy) / float(kGH);
        for (int gx = 0; gx < kGW; ++gx) {
            const size_t i = (size_t(gy) * size_t(kGW) + size_t(gx)) * 3u;
            const float pr = key_proxy[i + 0];
            const float pg = key_proxy[i + 1];
            const float pb = key_proxy[i + 2];
            const float wx = float(gx) + pan_cells;
            float er, eg, eb;
            if (!cut_b) {
                // World-locked warm sunlit bounce + subtle AO
                const float bounce = 0.055f + 0.045f * std::sin(wx * 0.06f) * std::cos(ny * 3.14159f);
                er = bounce + 0.025f;
                eg = bounce + 0.010f;
                eb = bounce - 0.020f;
                // Distinct cool-rim edit on the bright green moving object so wake trails are measurable!
                if (scene == SceneKind::MovingObj && pg > pr + 0.14f && pg > pb + 0.14f) {
                    er = -0.05f;
                    eg = +0.09f;
                    eb = -0.04f;
                }
                if (scene == SceneKind::LightChange && after_step) {
                    er += 0.11f;
                    eg += 0.10f;
                    eb += 0.09f;
                }
            } else {
                // Scene B cool moonlight edit
                er = -0.06f + 0.02f * ny;
                eg = -0.02f + 0.02f * ny;
                eb = +0.08f + 0.03f * (1.0f - ny);
            }
            if (add_noise) {
                // Per-cell foliage/detail neural shimmer (correlated over 2x2 cell blocks)
                const uint32_t bx = uint32_t(gx / 2), by = uint32_t(gy / 2);
                const float loc = 0.026f * hash_signed(bx, by, key_idx * 17u + 3u);
                er += dc_r + loc;
                eg += dc_g + loc * 0.92f;
                eb += dc_b + loc * 0.85f;
            }
            out_edit[i + 0] = er;
            out_edit[i + 1] = eg;
            out_edit[i + 2] = eb;
        }
    }
}

void pack_grid_rgba16f(const std::vector<float>& rgb3, std::vector<uint16_t>& out_rgba16f) {
    const int n = kGW * kGH;
    out_rgba16f.resize(size_t(n) * 4u);
#if defined(__aarch64__)
    const float* src = rgb3.data();
    __fp16* dst = reinterpret_cast<__fp16*>(out_rgba16f.data());
    const float16x4_t zero = vdup_n_f16(0.0f);
    int i = 0;
    for (; i + 4 <= n; i += 4) {
        const float32x4x3_t v = vld3q_f32(src + size_t(i) * 3u);
        float16x4x4_t o;
        o.val[0] = vcvt_f16_f32(v.val[0]);
        o.val[1] = vcvt_f16_f32(v.val[1]);
        o.val[2] = vcvt_f16_f32(v.val[2]);
        o.val[3] = zero;
        vst4_f16(dst + size_t(i) * 4u, o);
    }
    for (; i < n; ++i) {
        out_rgba16f[size_t(i) * 4u + 0] = f32_to_f16(rgb3[size_t(i) * 3u + 0]);
        out_rgba16f[size_t(i) * 4u + 1] = f32_to_f16(rgb3[size_t(i) * 3u + 1]);
        out_rgba16f[size_t(i) * 4u + 2] = f32_to_f16(rgb3[size_t(i) * 3u + 2]);
        out_rgba16f[size_t(i) * 4u + 3] = 0;
    }
#else
    for (int i = 0; i < n; ++i) {
        out_rgba16f[size_t(i) * 4u + 0] = f32_to_f16(rgb3[size_t(i) * 3u + 0]);
        out_rgba16f[size_t(i) * 4u + 1] = f32_to_f16(rgb3[size_t(i) * 3u + 1]);
        out_rgba16f[size_t(i) * 4u + 2] = f32_to_f16(rgb3[size_t(i) * 3u + 2]);
        out_rgba16f[size_t(i) * 4u + 3] = f32_to_f16(0.0f);
    }
#endif
}

// Convert FP16 linear output buffer into compact float32 RGB image for exact metric scoring.
void unpack_f16_rgb(const void* src_bytes, int stride_bytes, std::vector<float>& out_rgb) {
    out_rgb.resize(size_t(kW) * size_t(kH) * 3u);
    const auto* base = static_cast<const uint8_t*>(src_bytes);
    for (int y = 0; y < kH; ++y) {
        const auto* row = reinterpret_cast<const uint16_t*>(base + size_t(y) * size_t(stride_bytes));
        float* dst = out_rgb.data() + size_t(y) * size_t(kW) * 3u;
        for (int x = 0; x < kW; ++x) {
            dst[x * 3 + 0] = f16_to_f32(row[x * 4 + 0]);
            dst[x * 3 + 1] = f16_to_f32(row[x * 4 + 1]);
            dst[x * 3 + 2] = f16_to_f32(row[x * 4 + 2]);
        }
    }
}

struct SequenceMetrics {
    double flicker_rms_255 = 0.0;  // temporal surface-attached RMS * 255
    double trail_mae_255 = 0.0;    // moving_obj newly-uncovered wake MAE * 255 vs clean edit
    double light_lag_ms = 0.0;     // light_change ms after t=250ms to reach 90% of steady jump
    double cut_err_f0_255 = 0.0;   // hard_cut frame-0 MAE * 255 vs fresh cut target
    double avg_render_ms = 0.0;
    double avg_af_ms = 0.0;        // extra CPU grid-filter + pack ms when gpu_antiflicker active
};

struct RendererHarness {
    std::unique_ptr<universal_teacher::UniversalTeacherEngine> cpu_eng;
    returnal_fast::ThreadPool pool;
    ComPtr<ID3D11Device> d3d11;
    ComPtr<ID3D11DeviceContext> ctx11;
    ComPtr<ID3D11Texture2D> src_tex;
    ComPtr<IDXGISwapChain1> dx12_chain;
    std::unique_ptr<Dx12Hybrid> dx12;
    HWND vk_hwnd = nullptr;
    std::unique_ptr<AsyncVk> vk;

    void reset_cpu() {
        cpu_eng = std::make_unique<universal_teacher::UniversalTeacherEngine>(
            universal_teacher::UniversalTeacherEngine::CompositorCanvasTag{}, kGW, kGH);
        cpu_eng->configure(kW, kH);
        cpu_eng->set_anti_flicker_temporal(true);
    }

    RendererHarness() : pool(4) {
        reset_cpu();

        Dx12Hybrid::check(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                            D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0,
                                            D3D11_SDK_VERSION, &d3d11, nullptr, &ctx11),
                          "D3D11CreateDevice");
        ComPtr<IDXGIDevice> dxgi;
        Dx12Hybrid::check(d3d11.As(&dxgi), "As(IDXGIDevice)");
        ComPtr<IDXGIAdapter> adapter;
        Dx12Hybrid::check(dxgi->GetAdapter(&adapter), "GetAdapter");
        ComPtr<IDXGIFactory2> factory;
        Dx12Hybrid::check(adapter->GetParent(IID_PPV_ARGS(&factory)), "GetParent(IDXGIFactory2)");

        auto compile = [](const char* entry, const char* profile) {
            std::vector<D3D_SHADER_MACRO> defs{{"HEXEN_LIVE", "1"}, {nullptr, nullptr}};
            if (profile[0] == 'c') defs.insert(defs.begin(), {"HEXEN_COMPUTE_PROXY", "1"});
            ComPtr<ID3DBlob> code, err;
            Dx12Hybrid::check(
                D3DCompile(hexen::gpu::shaders, sizeof(hexen::gpu::shaders) - 1, nullptr, defs.data(), nullptr,
                           entry, profile, D3DCOMPILE_IEEE_STRICTNESS | D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &err),
                entry);
            return code;
        };
        auto vs = compile("vs", "vs_5_0");
        auto ps = compile("ps", "ps_5_0");
        dx12 = std::make_unique<Dx12Hybrid>(
            adapter.Get(), d3d11.Get(), ctx11.Get(), kW, kH, vs.Get(), ps.Get(), nullptr, false, false,
            nullptr, nullptr, nullptr, 0, 0, kGW, kGH, Dx12Hybrid::kGridFmt, nullptr, false, false, false, false);

        DXGI_SWAP_CHAIN_DESC1 sd{};
        sd.Width = kW; sd.Height = kH;
        sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        sd.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        sd.BufferCount = 3;
        sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        sd.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
        sd.SampleDesc.Count = 1;
        Dx12Hybrid::check(factory->CreateSwapChainForComposition(dx12->queue.Get(), &sd, nullptr, &dx12_chain),
                          "CreateSwapChainForComposition");

        D3D11_TEXTURE2D_DESC td{};
        td.Width = kW; td.Height = kH; td.MipLevels = 1; td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R16G16B16A16_FLOAT; td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        Dx12Hybrid::check(d3d11->CreateTexture2D(&td, nullptr, &src_tex), "CreateTexture2D");

        WNDCLASSW wc{};
        wc.lpfnWndProc = DefWindowProcW;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"HexEnFlickerBenchVkWnd";
        RegisterClassW(&wc);
        vk_hwnd = CreateWindowExW(0, wc.lpszClassName, L"HexEnFlickerVk", WS_POPUP,
                                  0, 0, kW, kH, nullptr, nullptr, wc.hInstance, nullptr);
        hexen::vk_apex::Config cfg{};
        cfg.hdr = true;
        cfg.use_qcom_box = true;
        cfg.use_tile_memory = true;
        cfg.use_fifo_latest = true;
        cfg.use_host_image_copy = true;
        cfg.skip_ready_sem = true;
        vk = hexen::vk_apex::make_vulkan_apex(vk_hwnd, d3d11.Get(), kW, kH, 0, 0, kGW, kGH, cfg, /*verify=*/true, 2, nullptr, nullptr, {});
    }

    ~RendererHarness() {
        vk.reset();
        dx12.reset();
        dx12_chain.Reset();
        if (vk_hwnd) DestroyWindow(vk_hwnd);
    }

    void render_frame(const std::string& renderer,
                      const std::vector<uint16_t>& src_f16,
                      const std::vector<float>& cur_proxy,
                      const std::vector<float>& key_proxy,
                      const std::vector<float>& key_edit,
                      const std::vector<uint16_t>& key_guide_f16,
                      const std::vector<uint16_t>& key_edit_f16,
                      uint64_t key_version,
                      float shift_dx_cells, float shift_dy_cells,
                      std::vector<float>& out_rgb,
                      double& render_ms) {
        const double t0 = qpc_ms();
        if (renderer == "cpu") {
            std::vector<uint8_t> dst(size_t(kW) * size_t(kH) * 8u, 0);
            auto hdr = hexen_hdr::HdrSurfaceParams::from_nits(80.0f);
            const int idx_x = int(std::floor(shift_dx_cells));
            const int idx_y = int(std::floor(shift_dy_cells));
            const float sub_x = shift_dx_cells - float(idx_x);
            const float sub_y = shift_dy_cells - float(idx_y);
            universal_teacher::UniversalTeacherEngine::AsyncComposeOpts aopts{
                true, false, 0.78f, cur_proxy.data(), cur_proxy.size()};
            cpu_eng->compose_edit_rgba16f(
                key_edit, key_proxy,
                reinterpret_cast<const uint8_t*>(src_f16.data()), kW * 8,
                dst.data(), kW * 8,
                255.0f, 1.0f, false, idx_x, idx_y, hdr, pool, 0, nullptr, true, nullptr, sub_x, sub_y, aopts);
            render_ms = qpc_ms() - t0;
            unpack_f16_rgb(dst.data(), kW * 8, out_rgb);
        } else if (renderer == "dx12") {
            ctx11->UpdateSubresource(src_tex.Get(), 0, nullptr, src_f16.data(), kW * 8, 0);
            Dx12Hybrid::Lease lease;
            if (!dx12->begin(src_tex.Get(), 0, 0, &lease)) throw std::runtime_error("dx12 begin failed");
            Settings params{kW, kH, kW, kH, 7, 1, 1.0f, 0};
            Pose pose{shift_dx_cells, shift_dy_cells, 1.0f, 1.0f, 0, 0, 1, 8};
            dx12->render(dx12_chain.Get(), params, pose, true, false,
                         key_edit_f16.data(), key_guide_f16.data(), false, lease.image.Get(), key_version);
            lease.release();
            while (dx12->retired() < dx12->serial) Sleep(0);
            render_ms = qpc_ms() - t0;
            unpack_f16_rgb(dx12->pixels, dx12->stride, out_rgb);
        } else if (renderer == "vulkan") {
            ctx11->UpdateSubresource(src_tex.Get(), 0, nullptr, src_f16.data(), kW * 8, 0);
            if (vk->capture(src_tex.Get(), 0, 0, nullptr, {}) < 0) throw std::runtime_error("vk capture failed");
            AsyncVk::Frame f{};
            f.width = kW; f.height = kH; f.outWidth = kW; f.outHeight = kH;
            f.action = 7; f.hdr = 1; f.white = 1.0f; f.rounded = 0;
            f.dx = shift_dx_cells; f.dy = shift_dy_cells; f.gain = 1.0f; f.age = 1.0f;
            f.lock = 1; f.regional = 8;
            f.gridW = kGW; f.gridH = kGH;
            vk->render(f, key_guide_f16.data(), key_edit_f16.data(), key_version);
            vk->present(nullptr, {}, {}, nullptr, false);
            const void* px = vk->checked_output();
            render_ms = qpc_ms() - t0;
            if (!px) throw std::runtime_error("vk checked_output null");
            unpack_f16_rgb(px, kW * 8, out_rgb);
        } else {
            throw std::runtime_error("Unknown renderer: " + renderer);
        }
    }
};

SequenceMetrics evaluate_scene(RendererHarness& h, const std::string& renderer,
                               SceneKind scene, double npu_hz, double disp_fps,
                               uint64_t& version_counter) {
    h.reset_cpu();
    const int n_frames = std::max(8, int(std::round((kDurationMs / 1000.0) * disp_fps)));
    const double dt_ms = 1000.0 / disp_fps;
    const double key_period_ms = 1000.0 / npu_hz;
    // Align step_t_ms onto a keyframe publish boundary near 240 ms so light_lag_ms and cut_err_f0
    // isolate display-filter latency/reset cleanly rather than keyframe-phase quantization.
    const int step_key_idx = std::max(3, int(std::ceil(240.0 / key_period_ms)));
    const double step_t_ms = std::ceil((double(step_key_idx) * key_period_ms) / dt_ms) * dt_ms;
    const bool add_key_noise = (scene != SceneKind::LightChange);

    const std::string base_r = (renderer == "dx12_af") ? "dx12"
                             : (renderer == "vulkan_af") ? "vulkan"
                             : renderer;
    const bool use_gpu_af = (renderer == "dx12_af" || renderer == "vulkan_af");
    hexen::antiflicker::TimeEditFilter gpu_af;
    std::vector<uint16_t> af_edit_f16;
    double af_cpu_ms_sum = 0.0;
    std::vector<uint16_t> src_f16;
    std::vector<float> cur_proxy, key_proxy, key_edit, clean_edit;
    std::vector<uint16_t> key_guide_f16, key_edit_f16, clean_edit_f16;
    double key_t_ms = -1e9;
    float key_pan_px = 0.0f;
    uint32_t key_idx = 0;
    uint64_t cur_ver = 0;

    std::vector<float> prev_rgb, cur_rgb, clean_rgb;
    float prev_pan_px = 0.0f;
    int prev_obj_x0 = -1000;

    double sq_diff_sum = 0.0;
    uint64_t sq_diff_cnt = 0;
    double trail_abs_sum = 0.0;
    uint64_t trail_cnt = 0;
    double cut_err_f0 = 0.0;
    bool cut_measured = false;

    double pre_step_luma_sum = 0.0;
    int pre_step_luma_n = 0;
    std::vector<std::pair<double, double>> post_step_lumas;
    double render_ms_sum = 0.0;

    for (int f = 0; f < n_frames; ++f) {
        const double t_ms = double(f) * dt_ms;
        float pan_px = 0.0f;
        int obj_x0 = -1000;
        synth_frame_f16(scene, t_ms, step_t_ms, src_f16, pan_px, obj_x0);
        h.cpu_eng->downsample_proxy_rgba16f(
            reinterpret_cast<const uint8_t*>(src_f16.data()), kW * 8, cur_proxy, 1.0f, h.pool);

        // Publish a new async NPU keyframe at npu_hz (and always on f == 0).
        const uint32_t desired_key = uint32_t(std::floor((t_ms + 0.01) / key_period_ms));
        if (f == 0 || desired_key > key_idx) {
            key_idx = (f == 0) ? 0u : desired_key;
            key_t_ms = t_ms;
            key_pan_px = pan_px;
            key_proxy = cur_proxy;
            synth_npu_edit(scene, key_t_ms, step_t_ms, key_idx, key_proxy, add_key_noise, key_edit);
            pack_grid_rgba16f(key_proxy, key_guide_f16);
            pack_grid_rgba16f(key_edit, key_edit_f16);
            cur_ver = ++version_counter;
        }

        // Exact camera shift from keyframe -> current display frame in proxy cells.
        // Note: world scrolls left as pan_px increases, so content moved by -(pan_px - key_pan_px).
        const float shift_dx_cells = -(pan_px - key_pan_px) * (float(kGW) / float(kW));
        const std::vector<uint16_t>* upload_edit_f16 = &key_edit_f16;
        uint64_t upload_ver = cur_ver;
        if (use_gpu_af) {
            const double taf0 = qpc_ms();
            bool af_ch = false;
            const float* af_ptr = gpu_af.update(cur_ver, t_ms, kGW, kGH,
                                                key_proxy.data(), key_edit.data(),
                                                shift_dx_cells, 0.0f, &af_ch);
            if (af_ch || af_edit_f16.empty()) {
                pack_grid_rgba16f(gpu_af.filtered_edit(), af_edit_f16);
                (void)af_ptr;
            }
            af_cpu_ms_sum += (qpc_ms() - taf0);
            upload_edit_f16 = &af_edit_f16;
            upload_ver = 1000000ull + gpu_af.output_version();
        }
        double rms_t = 0.0;
        h.render_frame(base_r, src_f16, cur_proxy, key_proxy, key_edit,
                       key_guide_f16, *upload_edit_f16, upload_ver, shift_dx_cells, 0.0f, cur_rgb, rms_t);
        render_ms_sum += rms_t;

        // 1. Surface-attached temporal flicker RMS (interior margin avoids border wrap).
        if (f >= 4) {
            const int dpx = int(std::round(pan_px - prev_pan_px));
            for (int y = 32; y < kH - 32; y += 2) {
                for (int x = 64; x < kW - 64; x += 2) {
                    if (scene == SceneKind::MovingObj) {
                        // Exclude the moving box itself (and its immediate wake) from static bg flicker
                        if (y >= 175 && y < 350 &&
                            ((x >= obj_x0 - 24 && x < obj_x0 + 152) ||
                             (x >= prev_obj_x0 - 24 && x < prev_obj_x0 + 152))) {
                            continue;
                        }
                    }
                    const int px = x + dpx;
                    if (px < 0 || px >= kW) continue;
                    const size_t ci = (size_t(y) * size_t(kW) + size_t(x)) * 3u;
                    const size_t pi = (size_t(y) * size_t(kW) + size_t(px)) * 3u;
                    for (int ch = 0; ch < 3; ++ch) {
                        const double d = double(cur_rgb[ci + ch]) - double(prev_rgb[pi + ch]);
                        sq_diff_sum += d * d;
                        ++sq_diff_cnt;
                    }
                }
            }
        }

        // 2. Moving-object wake trail MAE on newly uncovered pixels behind trailing edge.
        if (scene == SceneKind::MovingObj && f >= 4 && obj_x0 > prev_obj_x0) {
            // Compare newly uncovered strip [prev_obj_x0, obj_x0) against instantaneous noise-free target
            synth_npu_edit(scene, t_ms, step_t_ms, 0u, cur_proxy, /*add_noise=*/false, clean_edit);
            std::vector<uint16_t> cur_guide_f16;
            pack_grid_rgba16f(cur_proxy, cur_guide_f16);
            pack_grid_rgba16f(clean_edit, clean_edit_f16);
            double dummy_ms = 0.0;
            // Use stateless DX12/Vulkan or clean CPU reference (temporarily without display history)
            const std::string ref_r = (base_r == "cpu") ? "dx12" : base_r;
            h.render_frame(ref_r, src_f16, cur_proxy, cur_proxy, clean_edit,
                           cur_guide_f16, clean_edit_f16, ++version_counter, 0.0f, 0.0f, clean_rgb, dummy_ms);
            const int x0 = std::max(0, prev_obj_x0);
            const int x1 = std::min(kW, obj_x0);
            for (int y = 196; y < 328; y += 2) {
                for (int x = x0; x < x1; ++x) {
                    const size_t ci = (size_t(y) * size_t(kW) + size_t(x)) * 3u;
                    for (int ch = 0; ch < 3; ++ch) {
                        trail_abs_sum += std::fabs(double(cur_rgb[ci + ch]) - double(clean_rgb[ci + ch]));
                        ++trail_cnt;
                    }
                }
            }
        }

        // 3. Light-change mean luma trace for settling lag measurement.
        if (scene == SceneKind::LightChange) {
            double lsum = 0.0;
            uint64_t lcnt = 0;
            for (int y = 40; y < kH - 40; y += 4) {
                for (int x = 40; x < kW - 40; x += 4) {
                    const size_t ci = (size_t(y) * size_t(kW) + size_t(x)) * 3u;
                    lsum += 0.2126 * cur_rgb[ci + 0] + 0.7152 * cur_rgb[ci + 1] + 0.0722 * cur_rgb[ci + 2];
                    ++lcnt;
                }
            }
            const double mean_l = lsum / double(std::max<uint64_t>(1, lcnt));
            if (t_ms >= 80.0 && t_ms < step_t_ms - 1.0) {
                pre_step_luma_sum += mean_l;
                ++pre_step_luma_n;
            } else if (t_ms >= step_t_ms - 0.01) {
                post_step_lumas.push_back({t_ms - step_t_ms, mean_l});
            }
        }

        // 4. Hard-cut frame-0 error right when the first post-cut keyframe publishes!
        if (scene == SceneKind::HardCut && !cut_measured && t_ms >= step_t_ms - 0.01 && key_t_ms >= step_t_ms - 0.01) {
            cut_measured = true;
            // Compare cur_rgb against fresh zero-history render of the EXACT SAME post-cut keyframe!
            std::vector<float> fresh_rgb;
            double dummy_ms = 0.0;
            const std::string ref_r = (base_r == "cpu") ? "dx12" : base_r;
            h.render_frame(ref_r, src_f16, cur_proxy, key_proxy, key_edit,
                           key_guide_f16, key_edit_f16, ++version_counter, 0.0f, 0.0f, fresh_rgb, dummy_ms);
            double acc = 0.0;
            uint64_t cnt = 0;
            for (int y = 32; y < kH - 32; y += 4) {
                for (int x = 32; x < kW - 32; x += 4) {
                    const size_t ci = (size_t(y) * size_t(kW) + size_t(x)) * 3u;
                    for (int ch = 0; ch < 3; ++ch) {
                        acc += std::fabs(double(cur_rgb[ci + ch]) - double(fresh_rgb[ci + ch]));
                        ++cnt;
                    }
                }
            }
            cut_err_f0 = (cnt > 0 ? acc / double(cnt) : 0.0) * 255.0;
        }

        prev_rgb.swap(cur_rgb);
        prev_pan_px = pan_px;
        prev_obj_x0 = obj_x0;
    }

    SequenceMetrics m{};
    m.flicker_rms_255 = (sq_diff_cnt > 0 ? std::sqrt(sq_diff_sum / double(sq_diff_cnt)) : 0.0) * 255.0;
    m.trail_mae_255 = (trail_cnt > 0 ? (trail_abs_sum / double(trail_cnt)) : 0.0) * 255.0;
    m.cut_err_f0_255 = cut_err_f0;
    m.avg_render_ms = render_ms_sum / double(n_frames);
    m.avg_af_ms = af_cpu_ms_sum / double(n_frames);
    if (scene == SceneKind::LightChange && pre_step_luma_n > 0 && post_step_lumas.size() >= 4) {
        const double pre_l = pre_step_luma_sum / double(pre_step_luma_n);
        double steady_sum = 0.0;
        int steady_n = 0;
        for (const auto& kv : post_step_lumas) {
            if (kv.first >= 300.0) { steady_sum += kv.second; ++steady_n; }
        }
        const double steady_l = steady_n > 0 ? (steady_sum / double(steady_n)) : post_step_lumas.back().second;
        const double target_l = pre_l + 0.90 * (steady_l - pre_l);
        m.light_lag_ms = post_step_lumas.back().first;
        for (const auto& kv : post_step_lumas) {
            if (kv.second >= target_l) {
                m.light_lag_ms = kv.first;
                break;
            }
        }
    }
    return m;
}

}  // namespace

int main(int argc, char** argv) try {
    std::string out_path;
    for (int i = 1; i < argc; ++i) {
        if (std::string(argv[i]) == "--out" && i + 1 < argc) out_path = argv[++i];
    }

    RendererHarness harness;
    uint64_t version_counter = 10;

    // Sanity parity gate: verify all 3 renderers actively apply the same enhancement magnitude on frame 0!
    {
        std::vector<uint16_t> s0, g0, e0;
        std::vector<float> p0, ed0, src_rgb, out_cpu, out_dx12, out_vk;
        float pan0 = 0.0f; int ox0 = -1000; double tms = 0.0;
        synth_frame_f16(SceneKind::Still, 0.0, 250.0, s0, pan0, ox0);
        unpack_f16_rgb(s0.data(), kW * 8, src_rgb);
        harness.cpu_eng->downsample_proxy_rgba16f(reinterpret_cast<const uint8_t*>(s0.data()), kW * 8, p0, 1.0f, harness.pool);
        synth_npu_edit(SceneKind::Still, 0.0, 250.0, 0u, p0, false, ed0);
        pack_grid_rgba16f(p0, g0);
        pack_grid_rgba16f(ed0, e0);
        harness.reset_cpu();
        harness.render_frame("cpu", s0, p0, p0, ed0, g0, e0, ++version_counter, 0, 0, out_cpu, tms);
        harness.render_frame("dx12", s0, p0, p0, ed0, g0, e0, ++version_counter, 0, 0, out_dx12, tms);
        harness.render_frame("vulkan", s0, p0, p0, ed0, g0, e0, ++version_counter, 0, 0, out_vk, tms);
        auto mean_delta = [&](const std::vector<float>& o) {
            double acc = 0.0;
            for (size_t i = 0; i < o.size(); ++i) acc += std::fabs(double(o[i]) - double(src_rgb[i]));
            return (acc / double(o.size())) * 255.0;
        };
        const double dc = mean_delta(out_cpu), dd = mean_delta(out_dx12), dv = mean_delta(out_vk);
        std::printf("[parity] active edit |out-src|*255: cpu=%.3f  dx12=%.3f  vulkan=%.3f\n", dc, dd, dv);
        if (dc < 5.0 || dd < 5.0 || dv < 5.0 || std::fabs(dc - dd) > 2.5 || std::fabs(dv - dd) > 2.5) {
            throw std::runtime_error("Renderer active-edit parity check failed!");
        }
    }

    const std::vector<std::string> renderers = {"cpu", "dx12", "dx12_af", "vulkan", "vulkan_af"};
    const std::vector<double> rates = {12.5, 25.0, 42.0};
    const std::vector<SceneKind> scenes = {
        SceneKind::Still, SceneKind::Pan, SceneKind::MovingObj, SceneKind::LightChange, SceneKind::HardCut};

    Json report;
    report["resolution"] = {kW, kH};
    report["grid"] = {kGW, kGH};
    report["duration_ms"] = kDurationMs;

    // 1. Primary matrix at 120 FPS display rate across all 3 renderers x 3 NPU rates x 5 scenes
    Json matrix_120 = Json::object();
    std::printf("\n=== MULTI-RENDERER FLICKER BENCHMARK (120 FPS display, 960x540 HDR FP16, 384x224 grid) ===\n");
    std::printf("%-9s %-6s | %-9s | %-8s %-8s %-8s | %-8s %-8s %-8s | %-7s %-6s\n",
                "Renderer", "NPU_Hz", "Flicker*", "still", "pan", "bg_obj", "trailMAE", "lightLag", "cutF0", "ms/frm", "af_ms");
    std::printf("------------------------------------------------------------------------------------------------------------\n");

    for (const auto& r : renderers) {
        Json r_obj = Json::object();
        double rate_headline_sum = 0.0;
        for (double hz : rates) {
            Json hz_obj = Json::object();
            double still_rms = 0, pan_rms = 0, bg_rms = 0, trail = 0, lag = 0, cut0 = 0, avg_ms = 0, avg_af = 0;
            for (SceneKind sc : scenes) {
                const auto m = evaluate_scene(harness, r, sc, hz, 120.0, version_counter);
                hz_obj[scene_name(sc)] = {
                    {"flicker_rms_255", m.flicker_rms_255},
                    {"trail_mae_255", m.trail_mae_255},
                    {"light_lag_ms", m.light_lag_ms},
                    {"cut_err_f0_255", m.cut_err_f0_255},
                    {"avg_render_ms", m.avg_render_ms},
                    {"avg_af_ms", m.avg_af_ms},
                };
                if (sc == SceneKind::Still) still_rms = m.flicker_rms_255;
                if (sc == SceneKind::Pan) pan_rms = m.flicker_rms_255;
                if (sc == SceneKind::MovingObj) { bg_rms = m.flicker_rms_255; trail = m.trail_mae_255; }
                if (sc == SceneKind::LightChange) lag = m.light_lag_ms;
                if (sc == SceneKind::HardCut) cut0 = m.cut_err_f0_255;
                avg_ms += m.avg_render_ms / double(scenes.size());
                avg_af += m.avg_af_ms / double(scenes.size());
            }
            const double headline = (still_rms + pan_rms + bg_rms) / 3.0;
            hz_obj["headline_flicker_rms_255"] = headline;
            hz_obj["avg_af_ms"] = avg_af;
            rate_headline_sum += headline;
            char rk[16];
            std::snprintf(rk, sizeof(rk), "%.1f", hz);
            r_obj[rk] = hz_obj;
            std::printf("%-9s %5.1f  | %8.3f  | %8.3f %8.3f %8.3f | %8.3f %6.1fms %8.3f | %6.2fms %5.2f\n",
                        r.c_str(), hz, headline, still_rms, pan_rms, bg_rms, trail, lag, cut0, avg_ms, avg_af);
        }
        r_obj["overall_flicker_rms_255"] = rate_headline_sum / double(rates.size());
        matrix_120[r] = r_obj;
    }
    report["display_120fps"] = matrix_120;

    // 2. Display-FPS dependence check (30 FPS vs 120 FPS) for CPU per-frame filter vs DX12/Vulkan
    Json fps30 = Json::object();
    std::printf("\n=== DISPLAY-FPS DEPENDENCE CHECK (30 FPS vs 120 FPS at 12.5 Hz & 25.0 Hz NPU) ===\n");
    for (const auto& r : renderers) {
        Json ro = Json::object();
        for (double hz : {12.5, 25.0}) {
            const auto ms = evaluate_scene(harness, r, SceneKind::Still, hz, 30.0, version_counter);
            const auto ml = evaluate_scene(harness, r, SceneKind::LightChange, hz, 30.0, version_counter);
            char rk[16];
            std::snprintf(rk, sizeof(rk), "%.1f", hz);
            ro[rk] = {
                {"still_flicker_rms_255", ms.flicker_rms_255},
                {"light_lag_ms", ml.light_lag_ms},
            };
            std::printf("%-8s @30fps NPU=%4.1fHz | still_rms=%6.3f | light_lag=%5.1fms\n",
                        r.c_str(), hz, ms.flicker_rms_255, ml.light_lag_ms);
        }
        fps30[r] = ro;
    }
    report["display_30fps"] = fps30;

    const double cpu_all = matrix_120["cpu"]["overall_flicker_rms_255"].get<double>();
    const double dx12_all = matrix_120["dx12"]["overall_flicker_rms_255"].get<double>();
    const double dx12_af_all = matrix_120["dx12_af"]["overall_flicker_rms_255"].get<double>();
    const double vk_all = matrix_120["vulkan"]["overall_flicker_rms_255"].get<double>();
    const double vk_af_all = matrix_120["vulkan_af"]["overall_flicker_rms_255"].get<double>();
    const double dx12_vs_cpu_pct = cpu_all > 1e-6 ? ((dx12_all / cpu_all) - 1.0) * 100.0 : 0.0;
    const double vk_vs_cpu_pct = cpu_all > 1e-6 ? ((vk_all / cpu_all) - 1.0) * 100.0 : 0.0;
    const double dx12_af_drop_pct = dx12_all > 1e-6 ? (1.0 - dx12_af_all / dx12_all) * 100.0 : 0.0;
    const double vk_af_drop_pct = vk_all > 1e-6 ? (1.0 - vk_af_all / vk_all) * 100.0 : 0.0;
    report["summary"] = {
        {"cpu_overall_rms_255", cpu_all},
        {"dx12_overall_rms_255", dx12_all},
        {"dx12_af_overall_rms_255", dx12_af_all},
        {"dx12_af_reduction_pct", dx12_af_drop_pct},
        {"vulkan_overall_rms_255", vk_all},
        {"vulkan_af_overall_rms_255", vk_af_all},
        {"vulkan_af_reduction_pct", vk_af_drop_pct},
        {"dx12_vs_cpu_excess_pct", dx12_vs_cpu_pct},
        {"vulkan_vs_cpu_excess_pct", vk_vs_cpu_pct},
        {"triggers_step_4b_gpu_antiflicker", dx12_vs_cpu_pct >= 25.0},
    };
    std::printf("\nSUMMARY: CPU=%.3f  DX12=%.3f (%+.1f%% vs CPU) -> DX12+AF=%.3f (-%.1f%%) | "
                "Vulkan=%.3f (%+.1f%% vs CPU) -> Vulkan+AF=%.3f (-%.1f%%)\n",
                cpu_all, dx12_all, dx12_vs_cpu_pct, dx12_af_all, dx12_af_drop_pct,
                vk_all, vk_vs_cpu_pct, vk_af_all, vk_af_drop_pct);

    if (!out_path.empty()) {
        std::ofstream f(out_path);
        f << report.dump(2) << "\n";
    }
    return 0;
} catch (const std::exception& ex) {
    std::fprintf(stderr, "FATAL: %s\n", ex.what());
    return 1;
}
