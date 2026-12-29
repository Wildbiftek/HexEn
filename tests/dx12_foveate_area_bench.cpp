// Track 3 Offscreen Hardware Verification & Slow-Pan Edge-Flicker Benchmark:
//   DX12 Per-Cell Continuous Box-Area Filter for Foveated Grids (--dx12-foveate-area).
// Verifies on real Adreno X2-90 hardware at 2880x1800 (HDR FP16 + SDR BGRA8):
//   1. Exact CPU continuous 2D box-area integral parity on:
//        - 1x_512->384 HDR FP16 (both area_proxy=true and area_proxy=false csProxy paths)
//        - 1x_512->384 SDR BGRA8 (area_proxy=true)
//        - 1x 640+ (Super640, 640x360 -> 800x448 center) HDR FP16
//        - 2x_512_640 (foveated g1=384x224 + uniform g2=640x360), verifying uniform g2 is bit-exact
//   2. Slow-pan temporal proxy shimmer (1.5 px/frame X + 0.5 px/frame Y on high-frequency detail):
//        requires >= 25% peripheral edge flicker reduction and protected center no worse.
//   3. Mirrored ABBA DX12 Compute GPU timestamp delta at 2880x1800 HDR (2x_512_640 & 1x_512->384 & 1x 640+).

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
#include <stdexcept>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;

#include "foveated_nr.hpp"
#include "gpu_readback.hpp"
#include "hybrid_shader.hpp"
#include "dx12_hybrid.hpp"

namespace {

void hr_ok(HRESULT hr, const char* msg) {
    if (FAILED(hr)) {
        char buf[128];
        std::snprintf(buf, sizeof(buf), "%s failed (0x%08lX)", msg, (unsigned long)hr);
        throw std::runtime_error(buf);
    }
}

double percentile(std::vector<double> v, double p) {
    if (v.empty()) return 0.0;
    std::sort(v.begin(), v.end());
    const size_t idx = std::min(v.size() - 1, size_t(std::floor(p * double(v.size() - 1))));
    return v[idx];
}

struct Settings {
    int width, height, out_width, out_height, action, hdr;
    float white;
    int rounded;
};
struct Pose {
    float x, y, gain, age;
    int cx, cy, lock, regional;
};

ComPtr<ID3DBlob> compile_hlsl(const char* entry, const char* profile, bool area_proxy, bool is_cs) {
    std::vector<D3D_SHADER_MACRO> defs;
    defs.push_back({"HEXEN_LIVE", "1"});
    if (is_cs) defs.push_back({"HEXEN_COMPUTE_PROXY", "1"});
    if (area_proxy) defs.push_back({"HEXEN_AREA_PROXY", "1"});
    defs.push_back({nullptr, nullptr});
    ComPtr<ID3DBlob> code, err;
    HRESULT hr = D3DCompile(hexen::gpu::shaders, sizeof(hexen::gpu::shaders) - 1, nullptr,
                            defs.data(), nullptr, entry, profile,
                            D3DCOMPILE_IEEE_STRICTNESS | D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &err);
    if (FAILED(hr)) {
        throw std::runtime_error(err ? static_cast<const char*>(err->GetBufferPointer()) : "D3DCompile failed");
    }
    return code;
}

inline void eval_scene_linear(float wx, float wy, float& r, float& g, float& b) {
    const float u = wx / 2880.0f;
    const float v = wy / 1800.0f;
    const float base_r = 0.28f + 0.22f * std::sin(u * 4.2f) * std::cos(v * 3.1f);
    const float base_g = 0.26f + 0.20f * std::cos(u * 3.7f - v * 2.9f);
    const float base_b = 0.24f + 0.18f * std::sin((u + v) * 3.5f);

    const float grate_x = std::sin(wx * 1.45f) * std::sin(wy * 0.42f);
    const float grate_y = std::cos(wy * 1.38f) * std::cos(wx * 0.37f);
    const float fine_diag = std::sin((wx * 0.91f + wy * 0.77f)) * std::cos((wx * 0.63f - wy * 1.12f));
    const float micro = std::sin(wx * 2.15f + std::cos(wy * 0.55f) * 2.0f) * std::cos(wy * 1.95f);

    const float detail_r = 0.22f * grate_x + 0.16f * fine_diag + 0.14f * micro;
    const float detail_g = 0.18f * grate_y + 0.18f * fine_diag - 0.12f * micro;
    const float detail_b = 0.15f * (grate_x - grate_y) + 0.14f * micro;

    r = std::clamp(base_r + detail_r, 0.02f, 0.98f);
    g = std::clamp(base_g + detail_g, 0.02f, 0.98f);
    b = std::clamp(base_b + detail_b, 0.02f, 0.98f);
}

inline float percept_01(float v, float invWhite) {
    const float x = std::max(v * invWhite, 0.0f);
    const float t = std::min(x, 1.0f - 0.0625f / std::max(x - 0.5f, 0.25f));
    return std::min(12.92f * t, 1.138f * std::sqrt(t) - 0.138f * t);
}

ComPtr<ID3D11Texture2D> make_pan_hdr_texture(ID3D11Device* dev, int W, int H, float shiftX, float shiftY,
                                             std::vector<__fp16>* out_host = nullptr) {
    std::vector<__fp16> buf(size_t(W) * size_t(H) * 4u);
    constexpr float kWhite = 2.5f;
    for (int y = 0; y < H; ++y) {
        __fp16* row = buf.data() + size_t(y) * size_t(W) * 4u;
        const float wy = float(y) + shiftY;
        for (int x = 0; x < W; ++x) {
            float r, g, b;
            eval_scene_linear(float(x) + shiftX, wy, r, g, b);
            row[x * 4 + 0] = __fp16(r * kWhite);
            row[x * 4 + 1] = __fp16(g * kWhite);
            row[x * 4 + 2] = __fp16(b * kWhite);
            row[x * 4 + 3] = __fp16(1.0f);
        }
    }
    D3D11_TEXTURE2D_DESC td{};
    td.Width = UINT(W); td.Height = UINT(H); td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    td.SampleDesc.Count = 1; td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA sd{buf.data(), UINT(W * 8), 0};
    ComPtr<ID3D11Texture2D> tex;
    hr_ok(dev->CreateTexture2D(&td, &sd, &tex), "CreateTexture2D(pan_hdr)");
    if (out_host) *out_host = std::move(buf);
    return tex;
}

ComPtr<ID3D11Texture2D> make_pan_sdr_texture(ID3D11Device* dev, int W, int H, float shiftX, float shiftY,
                                             std::vector<uint8_t>* out_host = nullptr) {
    std::vector<uint8_t> buf(size_t(W) * size_t(H) * 4u);
    for (int y = 0; y < H; ++y) {
        uint8_t* row = buf.data() + size_t(y) * size_t(W) * 4u;
        const float wy = float(y) + shiftY;
        for (int x = 0; x < W; ++x) {
            float r, g, b;
            eval_scene_linear(float(x) + shiftX, wy, r, g, b);
            row[x * 4 + 0] = uint8_t(std::clamp(std::lround(b * 255.0f), 0l, 255l));
            row[x * 4 + 1] = uint8_t(std::clamp(std::lround(g * 255.0f), 0l, 255l));
            row[x * 4 + 2] = uint8_t(std::clamp(std::lround(r * 255.0f), 0l, 255l));
            row[x * 4 + 3] = 255u;
        }
    }
    D3D11_TEXTURE2D_DESC td{};
    td.Width = UINT(W); td.Height = UINT(H); td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1; td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA sd{buf.data(), UINT(W * 4), 0};
    ComPtr<ID3D11Texture2D> tex;
    hr_ok(dev->CreateTexture2D(&td, &sd, &tex), "CreateTexture2D(pan_sdr)");
    if (out_host) *out_host = std::move(buf);
    return tex;
}

std::vector<float> cpu_foveated_box_ref_hdr(const std::vector<__fp16>& src, int W, int H,
                                            const foveated::Layout& lay, int gw, int gh, float white) {
    const int off_x = (gw - lay.x.work) / 2;
    const int off_y = (gh - lay.y.work) / 2;
    const float invW = 1.0f / std::max(white, 1e-4f);
    std::vector<float> out(size_t(gw) * size_t(gh) * 3u, 0.0f);
    for (int y = 0; y < gh; ++y) {
        const int fy = std::clamp(y - off_y, 0, lay.y.work - 1);
        const double ay0 = std::clamp(lay.y.transform(double(fy), true) * double(H) / double(lay.y.reference), 0.0, double(H));
        const double ay1 = std::clamp(lay.y.transform(double(fy) + 1.0, true) * double(H) / double(lay.y.reference), ay0 + 1e-4, double(H));
        const int sy0 = std::clamp(int(std::floor(ay0)), 0, H - 1);
        const int sy1 = std::clamp(int(std::floor(ay1 - 1e-6)), sy0, H - 1);
        for (int x = 0; x < gw; ++x) {
            const int fx = std::clamp(x - off_x, 0, lay.x.work - 1);
            const double ax0 = std::clamp(lay.x.transform(double(fx), true) * double(W) / double(lay.x.reference), 0.0, double(W));
            const double ax1 = std::clamp(lay.x.transform(double(fx) + 1.0, true) * double(W) / double(lay.x.reference), ax0 + 1e-4, double(W));
            const int sx0 = std::clamp(int(std::floor(ax0)), 0, W - 1);
            const int sx1 = std::clamp(int(std::floor(ax1 - 1e-6)), sx0, W - 1);
            double acc[3] = {0.0, 0.0, 0.0};
            double wtot = 0.0;
            for (int sy = sy0; sy <= sy1; ++sy) {
                const double wy = std::max(0.0, std::min(ay1, double(sy + 1)) - std::max(ay0, double(sy)));
                if (wy <= 0.0) continue;
                const __fp16* row = src.data() + size_t(sy) * size_t(W) * 4u;
                double rrow = 0.0, grow = 0.0, brow = 0.0, wxsum = 0.0;
                for (int sx = sx0; sx <= sx1; ++sx) {
                    const double wx = std::max(0.0, std::min(ax1, double(sx + 1)) - std::max(ax0, double(sx)));
                    if (wx <= 0.0) continue;
                    rrow += double(float(row[sx * 4 + 0])) * wx;
                    grow += double(float(row[sx * 4 + 1])) * wx;
                    brow += double(float(row[sx * 4 + 2])) * wx;
                    wxsum += wx;
                }
                acc[0] += rrow * wy;
                acc[1] += grow * wy;
                acc[2] += brow * wy;
                wtot += wxsum * wy;
            }
            const double inv = (wtot > 1e-9) ? (1.0 / wtot) : 0.0;
            float* dst = out.data() + (size_t(y) * size_t(gw) + size_t(x)) * 3u;
            dst[0] = percept_01(float(acc[0] * inv), invW);
            dst[1] = percept_01(float(acc[1] * inv), invW);
            dst[2] = percept_01(float(acc[2] * inv), invW);
        }
    }
    return out;
}

std::vector<float> cpu_foveated_box_ref_sdr(const std::vector<uint8_t>& src, int W, int H,
                                            const foveated::Layout& lay, int gw, int gh) {
    const int off_x = (gw - lay.x.work) / 2;
    const int off_y = (gh - lay.y.work) / 2;
    std::vector<float> out(size_t(gw) * size_t(gh) * 3u, 0.0f);
    for (int y = 0; y < gh; ++y) {
        const int fy = std::clamp(y - off_y, 0, lay.y.work - 1);
        const double ay0 = std::clamp(lay.y.transform(double(fy), true) * double(H) / double(lay.y.reference), 0.0, double(H));
        const double ay1 = std::clamp(lay.y.transform(double(fy) + 1.0, true) * double(H) / double(lay.y.reference), ay0 + 1e-4, double(H));
        const int sy0 = std::clamp(int(std::floor(ay0)), 0, H - 1);
        const int sy1 = std::clamp(int(std::floor(ay1 - 1e-6)), sy0, H - 1);
        for (int x = 0; x < gw; ++x) {
            const int fx = std::clamp(x - off_x, 0, lay.x.work - 1);
            const double ax0 = std::clamp(lay.x.transform(double(fx), true) * double(W) / double(lay.x.reference), 0.0, double(W));
            const double ax1 = std::clamp(lay.x.transform(double(fx) + 1.0, true) * double(W) / double(lay.x.reference), ax0 + 1e-4, double(W));
            const int sx0 = std::clamp(int(std::floor(ax0)), 0, W - 1);
            const int sx1 = std::clamp(int(std::floor(ax1 - 1e-6)), sx0, W - 1);
            double acc[3] = {0.0, 0.0, 0.0};
            double wtot = 0.0;
            for (int sy = sy0; sy <= sy1; ++sy) {
                const double wy = std::max(0.0, std::min(ay1, double(sy + 1)) - std::max(ay0, double(sy)));
                if (wy <= 0.0) continue;
                const uint8_t* row = src.data() + size_t(sy) * size_t(W) * 4u;
                double rrow = 0.0, grow = 0.0, brow = 0.0, wxsum = 0.0;
                for (int sx = sx0; sx <= sx1; ++sx) {
                    const double wx = std::max(0.0, std::min(ax1, double(sx + 1)) - std::max(ax0, double(sx)));
                    if (wx <= 0.0) continue;
                    // BGRA8 -> RGB normalized [0,1]
                    rrow += (double(row[sx * 4 + 2]) / 255.0) * wx;
                    grow += (double(row[sx * 4 + 1]) / 255.0) * wx;
                    brow += (double(row[sx * 4 + 0]) / 255.0) * wx;
                    wxsum += wx;
                }
                acc[0] += rrow * wy;
                acc[1] += grow * wy;
                acc[2] += brow * wy;
                wtot += wxsum * wy;
            }
            const double inv = (wtot > 1e-9) ? (1.0 / wtot) : 0.0;
            float* dst = out.data() + (size_t(y) * size_t(gw) + size_t(x)) * 3u;
            dst[0] = float(acc[0] * inv);
            dst[1] = float(acc[1] * inv);
            dst[2] = float(acc[2] * inv);
        }
    }
    return out;
}

struct Dx12Env {
    ComPtr<ID3D11Device> d11;
    ComPtr<ID3D11DeviceContext> ctx11;
    ComPtr<ID3D12CommandQueue> directQ;
    ComPtr<IDXGIAdapter> adapter;
    ComPtr<IDXGIFactory2> factory;
    HWND hwnd = nullptr;
    HANDLE fenceEv = nullptr;

    void init(int W, int H) {
        Dx12Hybrid::create_capture(d11, ctx11, directQ);
        ComPtr<IDXGIDevice> dxgiDev;
        hr_ok(d11.As(&dxgiDev), "dxgi");
        hr_ok(dxgiDev->GetAdapter(&adapter), "adapter");
        hr_ok(adapter->GetParent(IID_PPV_ARGS(&factory)), "factory");

        WNDCLASSW wc{};
        wc.lpfnWndProc = DefWindowProcW;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"HexEnDx12FovAreaBenchWnd";
        RegisterClassW(&wc);
        hwnd = CreateWindowExW(0, wc.lpszClassName, L"HexEn DX12 FovArea Bench", WS_POPUP,
                               0, 0, W, H, nullptr, nullptr, wc.hInstance, nullptr);
        fenceEv = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    }

    void wait_fence(ID3D12Fence* f, uint64_t val) {
        if (!f || f->GetCompletedValue() >= val) return;
        f->SetEventOnCompletion(val, fenceEv);
        WaitForSingleObject(fenceEv, 5000);
    }

    ~Dx12Env() {
        if (fenceEv) CloseHandle(fenceEv);
        if (hwnd) DestroyWindow(hwnd);
    }
};

struct ProxyRunResult {
    std::vector<float> g1; // empty if g1h == 0
    std::vector<float> g2;
};

ProxyRunResult run_dx12_proxy_once(Dx12Env& env, ID3D11Texture2D* tex,
                                   int W, int H, int g1w, int g1h, int g2w, int g2h,
                                   bool hdr, bool area_proxy, bool foveate_area,
                                   const foveated::GpuWarp& warp) {
    auto vs = compile_hlsl("vs", "vs_5_0", area_proxy, false);
    auto ps = compile_hlsl("ps", "ps_5_0", area_proxy, false);
    auto cs = compile_hlsl("csProxy", "cs_5_0", area_proxy, true);
    auto mid = area_proxy ? compile_hlsl("csAreaMid", "cs_5_0", true, true) : ComPtr<ID3DBlob>{};

    const DXGI_FORMAT outFmt = hdr ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_B8G8R8A8_UNORM;
    Dx12Hybrid gpu(env.adapter.Get(), env.d11.Get(), env.ctx11.Get(), UINT(W), UINT(H),
                   vs.Get(), ps.Get(), env.directQ.Get(),
                   false, false, cs.Get(), nullptr, nullptr,
                   UINT(g1w), UINT(g1h), UINT(g2w), UINT(g2h), outFmt, nullptr,
                   false, false, false, false,
                   mid.Get(), cs.Get());
    gpu.split_proxy = true;
    gpu.foveate_area = foveate_area;
    gpu.set_foveation(warp);

    Settings st{W, H, W, H, 1, hdr ? 1 : 0, hdr ? 2.5f : 1.0f, 1};
    Pose po{0.0f, 0.0f, 1.0f, 1.0f, 0, 0, 0, 0};

    Dx12Hybrid::Lease lease;
    if (!gpu.begin(tex, 0, 0, &lease)) throw std::runtime_error("gpu.begin failed");
    gpu.render(nullptr, st, po, false, false, nullptr, nullptr, /*proxy_only=*/true);
    const int slotIdx = gpu.pending;
    auto& s = gpu.ring[slotIdx];
    env.wait_fence(gpu.proxy_fence(slotIdx), s.proxy);
    lease.release();

    ProxyRunResult res{};
    const size_t pitch = gpu.compact_pitch;
    if (g1h > 0 && g1w > 0) {
        res.g1.resize(size_t(g1w) * size_t(g1h) * 3u);
        for (int y = 0; y < g1h; ++y) {
            const auto* row = reinterpret_cast<const __fp16*>(s.mapped + size_t(y) * pitch);
            float* dst = res.g1.data() + size_t(y) * size_t(g1w) * 3u;
            for (int x = 0; x < g1w; ++x) {
                dst[x * 3 + 0] = float(row[x * 4 + 0]);
                dst[x * 3 + 1] = float(row[x * 4 + 1]);
                dst[x * 3 + 2] = float(row[x * 4 + 2]);
            }
        }
    }
    res.g2.resize(size_t(g2w) * size_t(g2h) * 3u);
    for (int y = 0; y < g2h; ++y) {
        const auto* row = reinterpret_cast<const __fp16*>(s.mapped + size_t(g1h + y) * pitch);
        float* dst = res.g2.data() + size_t(y) * size_t(g2w) * 3u;
        for (int x = 0; x < g2w; ++x) {
            dst[x * 3 + 0] = float(row[x * 4 + 0]);
            dst[x * 3 + 1] = float(row[x * 4 + 1]);
            dst[x * 3 + 2] = float(row[x * 4 + 2]);
        }
    }
    env.wait_fence(gpu.completed.Get(), gpu.serial);
    if (gpu.proxy_done) env.wait_fence(gpu.proxy_done.Get(), gpu.serial);
    return res;
}

void check_parity(const char* label, const std::vector<float>& actual, const std::vector<float>& ref,
                  double max_lim, double rms_lim) {
    if (actual.size() != ref.size()) throw std::runtime_error(std::string(label) + ": size mismatch");
    double max_d = 0.0, sq = 0.0;
    for (size_t i = 0; i < actual.size(); ++i) {
        const double d = std::fabs(double(actual[i]) - double(ref[i]));
        if (!std::isfinite(d)) throw std::runtime_error(std::string(label) + ": non-finite value");
        max_d = std::max(max_d, d);
        sq += d * d;
    }
    const double rms = std::sqrt(sq / double(std::max<size_t>(1, actual.size())));
    std::printf("  [parity] %-38s max_diff=%.6f rms=%.6f -> %s\n",
                label, max_d, rms, (max_d <= max_lim && rms <= rms_lim) ? "PASS" : "FAIL");
    if (max_d > max_lim || rms > rms_lim) {
        throw std::runtime_error(std::string(label) + " exceeded parity limits");
    }
}

inline void sample_proxy_bilinear(const std::vector<float>& prx, int gw, int gh,
                                  float gx, float gy, float out[3]) {
    gx = std::clamp(gx, 0.0f, float(gw - 1));
    gy = std::clamp(gy, 0.0f, float(gh - 1));
    const int x0 = int(std::floor(gx)), y0 = int(std::floor(gy));
    const int x1 = std::min(gw - 1, x0 + 1), y1 = std::min(gh - 1, y0 + 1);
    const float fx = gx - float(x0), fy = gy - float(y0);
    for (int c = 0; c < 3; ++c) {
        const float p00 = prx[(size_t(y0) * size_t(gw) + size_t(x0)) * 3u + size_t(c)];
        const float p10 = prx[(size_t(y0) * size_t(gw) + size_t(x1)) * 3u + size_t(c)];
        const float p01 = prx[(size_t(y1) * size_t(gw) + size_t(x0)) * 3u + size_t(c)];
        const float p11 = prx[(size_t(y1) * size_t(gw) + size_t(x1)) * 3u + size_t(c)];
        out[c] = (p00 * (1.0f - fx) + p10 * fx) * (1.0f - fy) + (p01 * (1.0f - fx) + p11 * fx) * fy;
    }
}

struct FlickerMetrics {
    double edge_rms = 0.0;
    double center_rms = 0.0;
    double max_edge_cell_px = 0.0;
    double min_center_cell_px = 1e9;
};

FlickerMetrics measure_dx12_pan_flicker(Dx12Env& env, int W, int H,
                                        const foveated::Layout& lay, int gw, int gh,
                                        const std::vector<ComPtr<ID3D11Texture2D>>& frames,
                                        float panDx, float panDy, bool foveateArea) {
    auto vs = compile_hlsl("vs", "vs_5_0", true, false);
    auto ps = compile_hlsl("ps", "ps_5_0", true, false);
    auto cs = compile_hlsl("csProxy", "cs_5_0", true, true);
    auto mid = compile_hlsl("csAreaMid", "cs_5_0", true, true);

    Dx12Hybrid gpu(env.adapter.Get(), env.d11.Get(), env.ctx11.Get(), UINT(W), UINT(H),
                   vs.Get(), ps.Get(), env.directQ.Get(),
                   false, false, cs.Get(), nullptr, nullptr,
                   0, 0, UINT(gw), UINT(gh), DXGI_FORMAT_R16G16B16A16_FLOAT, nullptr,
                   false, false, false, false, mid.Get(), cs.Get());
    gpu.split_proxy = true;
    gpu.foveate_area = foveateArea;

    foveated::Plan pl{};
    pl.first.graph = 0;
    pl.first.density = 1;
    pl.first.map = lay;
    gpu.set_foveation(foveated::make_gpu_warp(pl, 0, 0, gw, gh, false));

    Settings st{W, H, W, H, 1, 1, 2.5f, 1};
    Pose po{0.0f, 0.0f, 1.0f, 1.0f, 0, 0, 0, 0};

    std::vector<std::vector<float>> proxies(frames.size(), std::vector<float>(size_t(gw) * size_t(gh) * 3u));
    for (size_t fi = 0; fi < frames.size(); ++fi) {
        Dx12Hybrid::Lease lease;
        while (!gpu.begin(frames[fi].Get(), 0, 0, &lease)) {
            env.wait_fence(gpu.completed.Get(), gpu.retired() + 1);
        }
        gpu.render(nullptr, st, po, false, false, nullptr, nullptr, /*proxy_only=*/true);
        const int slotIdx = gpu.pending;
        auto& s = gpu.ring[slotIdx];
        env.wait_fence(gpu.proxy_fence(slotIdx), s.proxy);
        lease.release();
        for (int y = 0; y < gh; ++y) {
            const auto* row = reinterpret_cast<const __fp16*>(s.mapped + size_t(y) * gpu.compact_pitch);
            float* dst = proxies[fi].data() + size_t(y) * size_t(gw) * 3u;
            for (int x = 0; x < gw; ++x) {
                dst[x * 3 + 0] = float(row[x * 4 + 0]);
                dst[x * 3 + 1] = float(row[x * 4 + 1]);
                dst[x * 3 + 2] = float(row[x * 4 + 2]);
            }
        }
        // Complete the slot lifecycle cleanly by marking fence done
        env.wait_fence(gpu.completed.Get(), gpu.serial);
    }

    const int off_x = (gw - lay.x.work) / 2;
    const int off_y = (gh - lay.y.work) / 2;
    FlickerMetrics m{};
    double edge_sq = 0.0, center_sq = 0.0;
    size_t edge_cnt = 0, center_cnt = 0;

    for (size_t fi = 1; fi < frames.size(); ++fi) {
        for (int y = off_y + 2; y < off_y + lay.y.work - 2; ++y) {
            const int fy = y - off_y;
            const double y_a = lay.y.transform(double(fy), true) * double(H) / double(lay.y.reference);
            const double y_b = lay.y.transform(double(fy) + 1.0, true) * double(H) / double(lay.y.reference);
            const double cell_h = y_b - y_a;
            const double yc_now = 0.5 * (y_a + y_b);
            const double yc_prev = yc_now + double(panDy);
            if (yc_prev < 8.0 || yc_prev > double(H - 8)) continue;
            const float gy_prev = float(off_y) + float(lay.y.transform(yc_prev * double(lay.y.reference) / double(H), false)) - 0.5f;

            for (int x = off_x + 2; x < off_x + lay.x.work - 2; ++x) {
                const int fx = x - off_x;
                const double x_a = lay.x.transform(double(fx), true) * double(W) / double(lay.x.reference);
                const double x_b = lay.x.transform(double(fx) + 1.0, true) * double(W) / double(lay.x.reference);
                const double cell_w = x_b - x_a;
                const double xc_now = 0.5 * (x_a + x_b);
                const double xc_prev = xc_now + double(panDx);
                if (xc_prev < 8.0 || xc_prev > double(W - 8)) continue;
                const float gx_prev = float(off_x) + float(lay.x.transform(xc_prev * double(lay.x.reference) / double(W), false)) - 0.5f;

                const bool in_center = (double(fx) - lay.x.translation >= lay.x.left + 2.0) &&
                                       (double(fx) - lay.x.translation <= lay.x.right - 2.0) &&
                                       (double(fy) - lay.y.translation >= lay.y.left + 2.0) &&
                                       (double(fy) - lay.y.translation <= lay.y.right - 2.0);
                const bool in_edge = (cell_w >= 10.0) || (cell_h >= 10.0);
                if (in_edge) m.max_edge_cell_px = std::max(m.max_edge_cell_px, std::max(cell_w, cell_h));
                if (in_center) m.min_center_cell_px = std::min(m.min_center_cell_px, std::min(cell_w, cell_h));
                if (!in_center && !in_edge) continue;

                float prev_rgb[3]{};
                sample_proxy_bilinear(proxies[fi - 1], gw, gh, gx_prev, gy_prev, prev_rgb);
                const float* cur_rgb = proxies[fi].data() + (size_t(y) * size_t(gw) + size_t(x)) * 3u;
                double dsq = 0.0;
                for (int c = 0; c < 3; ++c) {
                    const double d = double(cur_rgb[c]) - double(prev_rgb[c]);
                    dsq += d * d;
                }
                if (in_edge) { edge_sq += dsq; edge_cnt += 3; }
                if (in_center) { center_sq += dsq; center_cnt += 3; }
            }
        }
    }
    m.edge_rms = std::sqrt(edge_sq / double(std::max<size_t>(1, edge_cnt)));
    m.center_rms = std::sqrt(center_sq / double(std::max<size_t>(1, center_cnt)));
    return m;
}

double bench_dx12_proxy_gpu_ms(Dx12Env& env, ID3D11Texture2D* tex,
                               int W, int H, int g1w, int g1h, int g2w, int g2h,
                               const foveated::GpuWarp& warp, bool foveateArea, int iters = 120) {
    auto vs = compile_hlsl("vs", "vs_5_0", true, false);
    auto ps = compile_hlsl("ps", "ps_5_0", true, false);
    auto cs = compile_hlsl("csProxy", "cs_5_0", true, true);
    auto mid = compile_hlsl("csAreaMid", "cs_5_0", true, true);

    Dx12QueueTrace::Rows traceRows;
    Dx12Hybrid gpu(env.adapter.Get(), env.d11.Get(), env.ctx11.Get(), UINT(W), UINT(H),
                   vs.Get(), ps.Get(), env.directQ.Get(),
                   false, false, cs.Get(), nullptr, nullptr,
                   UINT(g1w), UINT(g1h), UINT(g2w), UINT(g2h), DXGI_FORMAT_R16G16B16A16_FLOAT, nullptr,
                   false, false, false, false, mid.Get(), cs.Get());
    gpu.split_proxy = true;
    gpu.foveate_area = foveateArea;
    gpu.set_foveation(warp);

    gpu.trace = std::make_unique<Dx12QueueTrace>();
    gpu.trace->init(gpu, env.d11.Get(), traceRows, false);

    DXGI_SWAP_CHAIN_DESC1 sd{};
    sd.Width = UINT(W); sd.Height = UINT(H);
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    sd.SampleDesc.Count = 1; sd.BufferCount = 3;
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    sd.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
    sd.Flags = DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
    ComPtr<IDXGISwapChain1> chain;
    hr_ok(env.factory->CreateSwapChainForHwnd(gpu.queue.Get(), env.hwnd, &sd, nullptr, nullptr, &chain), "swapchain");

    std::vector<__fp16> zero_grid(size_t(g2w) * size_t(g2h) * 4u, __fp16(0.0f));
    Settings st{W, H, W, H, 7, 1, 2.5f, 1};
    Pose po{0.0f, 0.0f, 1.35f, 1.0f, 0, 0, 1, 1 | 2 | 8};

    for (int i = 0; i < iters; ++i) {
        Dx12Hybrid::Lease lease;
        while (!gpu.begin(tex, 0, 0, &lease)) {
            env.wait_fence(gpu.completed.Get(), gpu.retired() + 1);
        }
        gpu.render(chain.Get(), st, po, true, false, nullptr, nullptr, /*proxy_only=*/true);
        gpu.render(chain.Get(), st, po, true, false, zero_grid.data(), zero_grid.data(),
                   /*proxy_only=*/false, nullptr, 1);
        lease.release();
        chain->Present(0, DXGI_PRESENT_ALLOW_TEARING);
        gpu.trace->present();
    }
    env.wait_fence(gpu.completed.Get(), gpu.serial);
    if (gpu.proxy_done) env.wait_fence(gpu.proxy_done.Get(), gpu.serial);
    for (UINT si = 0; si < Dx12Hybrid::slots; ++si) gpu.trace->collect(si, env.ctx11.Get());
    gpu.trace.reset();
    chain.Reset();

    std::vector<double> gpu_ms;
    const size_t skip = std::min<size_t>(20, traceRows.size() / 4);
    for (size_t r = skip; r < traceRows.size(); ++r) {
        if (traceRows[r].size() >= 6 && traceRows[r][4] > 0.0 && traceRows[r][5] > traceRows[r][4]) {
            gpu_ms.push_back(traceRows[r][5] - traceRows[r][4]);
        }
    }
    if (gpu_ms.size() < 20) throw std::runtime_error("Insufficient DX12 GPU proxy timestamp samples");
    return percentile(gpu_ms, 0.50);
}

foveated::Layout build_layout(int W, int H, int refW, int refH, int workW, int workH) {
    foveated::Layout lay{};
    foveated::Settings s(true, 60, 60, 0, 0);
    if (!lay.build(W, H, refW, refH, workW, workH, s, /*dense=*/true, /*fixed_grid=*/false)) {
        throw std::runtime_error("foveated::Layout::build failed");
    }
    return lay;
}

} // namespace

int main() try {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::setvbuf(stderr, nullptr, _IONBF, 0);
    constexpr int W = 2880, H = 1800;
    Dx12Env env;
    env.init(W, H);

    std::printf("=== [dx12_foveate_area_bench] Track 3 Adreno X2-90 DX12 Hardware Gate ===\n");

    // Prepare HDR & SDR test frames
    std::vector<__fp16> hostHdr0;
    auto texHdr0 = make_pan_hdr_texture(env.d11.Get(), W, H, 0.0f, 0.0f, &hostHdr0);
    std::vector<uint8_t> hostSdr0;
    auto texSdr0 = make_pan_sdr_texture(env.d11.Get(), W, H, 0.0f, 0.0f, &hostSdr0);

    // 1. Exact Parity checks
    // 1a. 1x_512->384 HDR FP16 (both area_proxy=true and area_proxy=false)
    {
        const auto lay = build_layout(W, H, 512, 288, 384, 224);
        foveated::Plan pl{};
        pl.first.graph = 0; pl.first.density = 1; pl.first.map = lay;
        const auto warp = foveated::make_gpu_warp(pl, 0, 0, 384, 224, false);
        const auto refHdr = cpu_foveated_box_ref_hdr(hostHdr0, W, H, lay, 384, 224, 2.5f);
        const auto refSdr = cpu_foveated_box_ref_sdr(hostSdr0, W, H, lay, 384, 224);

        auto rArea = run_dx12_proxy_once(env, texHdr0.Get(), W, H, 0, 0, 384, 224, true, true, true, warp);
        check_parity("1x_512->384 HDR area_proxy=1", rArea.g2, refHdr, 0.010, 0.001);

        auto rNoArea = run_dx12_proxy_once(env, texHdr0.Get(), W, H, 0, 0, 384, 224, true, false, true, warp);
        check_parity("1x_512->384 HDR area_proxy=0", rNoArea.g2, refHdr, 0.010, 0.001);

        auto rSdr = run_dx12_proxy_once(env, texSdr0.Get(), W, H, 0, 0, 384, 224, false, true, true, warp);
        check_parity("1x_512->384 SDR area_proxy=1", rSdr.g2, refSdr, 0.010, 0.001);
    }

    // 1b. 1x 640+ (Super640: 640x360 targeting 800x448 center) HDR FP16
    {
        const auto lay = build_layout(W, H, 800, 448, 640, 360);
        foveated::Plan pl{};
        pl.first.graph = 0; pl.first.density = 1; pl.first.map = lay;
        const auto warp = foveated::make_gpu_warp(pl, 0, 0, 640, 360, false);
        const auto refHdr = cpu_foveated_box_ref_hdr(hostHdr0, W, H, lay, 640, 360, 2.5f);

        auto r640 = run_dx12_proxy_once(env, texHdr0.Get(), W, H, 0, 0, 640, 360, true, true, true, warp);
        check_parity("1x_640+ (800->640) HDR area_proxy=1", r640.g2, refHdr, 0.010, 0.001);
    }

    // 1c. 2x_512_640 (foveated g1=384x224 + uniform g2=640x360): g1 matches CPU box, g2 is bit-identical to OFF!
    {
        const auto lay1 = build_layout(W, H, 512, 288, 384, 224);
        foveated::Plan pl{};
        pl.first.graph = 0; pl.first.density = 1; pl.first.map = lay1;
        const auto warp = foveated::make_gpu_warp(pl, 384, 224, 640, 360, true);
        const auto refG1 = cpu_foveated_box_ref_hdr(hostHdr0, W, H, lay1, 384, 224, 2.5f);

        auto rOff = run_dx12_proxy_once(env, texHdr0.Get(), W, H, 384, 224, 640, 360, true, true, false, warp);
        auto rOn  = run_dx12_proxy_once(env, texHdr0.Get(), W, H, 384, 224, 640, 360, true, true, true, warp);
        check_parity("2x_512_640 HDR g1 foveated box", rOn.g1, refG1, 0.010, 0.001);
        check_parity("2x_512_640 HDR g2 uniform bit-exact", rOn.g2, rOff.g2, 0.0, 0.0);
    }

    // 2. Slow-pan temporal edge flicker check (12 frames, 1.5 px/frame X + 0.5 px/frame Y)
    {
        constexpr int kFrames = 12;
        constexpr float kPanDx = 1.5f, kPanDy = 0.5f;
        std::vector<ComPtr<ID3D11Texture2D>> panFrames;
        panFrames.reserve(kFrames);
        for (int i = 0; i < kFrames; ++i) {
            panFrames.push_back(make_pan_hdr_texture(env.d11.Get(), W, H, float(i) * kPanDx, float(i) * kPanDy));
        }
        const auto lay = build_layout(W, H, 512, 288, 384, 224);
        const auto flOff = measure_dx12_pan_flicker(env, W, H, lay, 384, 224, panFrames, kPanDx, kPanDy, false);
        const auto flOn  = measure_dx12_pan_flicker(env, W, H, lay, 384, 224, panFrames, kPanDx, kPanDy, true);
        const double edgeDropPct = (flOff.edge_rms > 1e-9)
            ? ((1.0 - flOn.edge_rms / flOff.edge_rms) * 100.0) : 0.0;
        const double centerRatio = (flOff.center_rms > 1e-9) ? (flOn.center_rms / flOff.center_rms) : 1.0;
        std::printf("  [flicker] 1x_512->384 (edge<=%.1f px, center>=%.1f px): edge_rms %.5f -> %.5f (%+.1f%% reduction) | center_rms %.5f -> %.5f (%.2fx)\n",
                    flOn.max_edge_cell_px, flOn.min_center_cell_px,
                    flOff.edge_rms, flOn.edge_rms, edgeDropPct,
                    flOff.center_rms, flOn.center_rms, centerRatio);
        if (edgeDropPct < 25.0) throw std::runtime_error("DX12 foveate-area edge flicker reduction < 25%");
        if (centerRatio > 1.05) throw std::runtime_error("DX12 foveate-area degraded protected center");
    }

    // 3. Mirrored ABBA DX12 Compute GPU timestamp overhead benchmark
    auto run_abba = [&](const char* label, int g1w, int g1h, int g2w, int g2h, const foveated::GpuWarp& warp) {
        const double a1 = bench_dx12_proxy_gpu_ms(env, texHdr0.Get(), W, H, g1w, g1h, g2w, g2h, warp, false);
        const double b1 = bench_dx12_proxy_gpu_ms(env, texHdr0.Get(), W, H, g1w, g1h, g2w, g2h, warp, true);
        const double b2 = bench_dx12_proxy_gpu_ms(env, texHdr0.Get(), W, H, g1w, g1h, g2w, g2h, warp, true);
        const double a2 = bench_dx12_proxy_gpu_ms(env, texHdr0.Get(), W, H, g1w, g1h, g2w, g2h, warp, false);
        const double offMs = 0.5 * (a1 + a2);
        const double onMs  = 0.5 * (b1 + b2);
        const double delta = onMs - offMs;
        std::printf("  [gpu ABBA] %-20s off=%.3f ms (%.3f/%.3f) | on=%.3f ms (%.3f/%.3f) | delta=%+.3f ms\n",
                    label, offMs, a1, a2, onMs, b1, b2, delta);
    };
    {
        const auto lay1 = build_layout(W, H, 512, 288, 384, 224);
        foveated::Plan pl{}; pl.first.graph = 0; pl.first.density = 1; pl.first.map = lay1;
        run_abba("2x_512_640", 384, 224, 640, 360, foveated::make_gpu_warp(pl, 384, 224, 640, 360, true));
        run_abba("1x_512->384", 0, 0, 384, 224, foveated::make_gpu_warp(pl, 0, 0, 384, 224, false));
    }
    {
        const auto lay640 = build_layout(W, H, 800, 448, 640, 360);
        foveated::Plan pl{}; pl.first.graph = 0; pl.first.density = 1; pl.first.map = lay640;
        run_abba("1x_640+", 0, 0, 640, 360, foveated::make_gpu_warp(pl, 0, 0, 640, 360, false));
    }

    std::printf("[dx12_foveate_area_bench] ALL HARDWARE CHECKS PASSED\n");
    return 0;
} catch (const std::exception& e) {
    std::fprintf(stderr, "[dx12_foveate_area_bench] FAIL: %s\n", e.what());
    return 1;
}
