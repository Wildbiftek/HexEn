// Step 6 Offscreen Hardware Verification & Slow-Pan Edge-Flicker Benchmark:
//   Vulkan Per-Cell QCOM Box-Area Filter for Foveated Grids (--foveate-area).
// Verifies all Step 6 pass criteria on real Adreno X2-90 hardware at 2880x1800 HDR:
//   1. Queries VkPhysicalDeviceImageProcessingPropertiesQCOM::maxBoxFilterBlockSize (>0).
//   2. Verifies exact sub-box splitting parity when cell footprint exceeds maxBoxFilterBlockSize
//      (override_max_box_size=8 vs native 64x64 vs exact CPU continuous box-area integral).
//   3. Measures slow-pan temporal proxy flicker (RMS of temporal residual after motion-aligned
//      slow 1.5 px/frame horizontal + 0.5 px/frame vertical pan of high-frequency foliage/grate
//      detail) separately in compressed PERIPHERAL edges (cells spanning ~10-18 px) and in the
//      PROTECTED CENTER: requires >= 25% peripheral edge flicker reduction and center no worse.
//   4. Mirrored ABBA GPU timestamp microbenchmark at 2880x1800 HDR (2x_512_640 balanced foveated
//      and 1x_512->384 dense foveated): requires added proxy GPU p50 <= 0.10 ms.

#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>

#include "vulkan_apex.hpp"

using Microsoft::WRL::ComPtr;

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

// High-frequency fine-detail procedural world (brick mortar, foliage twigs, wire grates,
// plus smooth ambient gradient) evaluated analytically at sub-pixel shifted world coordinates
// so slow camera pans have zero source-resampling blur!
inline void eval_scene_linear(float wx, float wy, float& r, float& g, float& b) {
    const float u = wx / 2880.0f;
    const float v = wy / 1800.0f;
    const float base_r = 0.28f + 0.22f * std::sin(u * 4.2f) * std::cos(v * 3.1f);
    const float base_g = 0.26f + 0.20f * std::cos(u * 3.7f - v * 2.9f);
    const float base_b = 0.24f + 0.18f * std::sin((u + v) * 3.5f);

    // Multi-frequency fine spatial detail (2.5 px to 11 px wavelengths -> aliases heavily under 4-tap
    // when peripheral foveated cells span 10-18 source pixels!).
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

// CPU exact continuous 2D box integral matching vk_apex_proxy.comp (--foveate-area).
std::vector<float> cpu_foveated_box_ref(const std::vector<__fp16>& src, int W, int H,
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

// Compute temporal proxy shimmer RMS over a slow pan sequence:
// At each cell c, we compare proxy_t(c) against proxy_{t-1} sampled at the exact
// back-projected coordinate for source shift (dx, dy). A true band-limited area filter
// tracks slow pans smoothly with low shimmer; 4-tap point sampling beats/aliases heavily
// when source cell width is 10-18 pixels!
struct FlickerMetrics {
    double edge_rms = 0.0;
    double center_rms = 0.0;
    double max_edge_cell_px = 0.0;
    double min_center_cell_px = 1e9;
};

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

FlickerMetrics measure_pan_flicker(HWND hw, ID3D11Device* d3d11, int W, int H,
                                   const foveated::Layout& lay, int gw, int gh,
                                   const std::vector<ComPtr<ID3D11Texture2D>>& frames,
                                   float panDx, float panDy, bool foveateArea) {
    hexen::vk_apex::Config cfg{};
    cfg.hdr = true;
    cfg.use_qcom_box = true;
    cfg.foveate_area = foveateArea;
    cfg.use_tile_memory = true;
    cfg.single_submit = false;
    cfg.use_fifo_latest = true;
    cfg.use_host_image_copy = true;
    cfg.skip_ready_sem = true;
    auto vk = hexen::vk_apex::make_vulkan_apex(hw, d3d11, W, H, 0, 0, gw, gh, cfg, false, 2, nullptr, nullptr, {});
    vk->inputWhite = 2.5f;

    foveated::Plan pl{};
    pl.first.graph = 0;
    pl.first.density = 1;
    pl.first.map = lay;
    vk->set_foveation(foveated::make_gpu_warp(pl, 0, 0, gw, gh, false));

    std::vector<std::vector<float>> proxies(frames.size(), std::vector<float>(size_t(gw) * size_t(gh) * 3u));
    for (size_t fi = 0; fi < frames.size(); ++fi) {
        const int slot = vk->capture(frames[fi].Get(), 0, 0, nullptr, {});
        if (slot < 0) throw std::runtime_error("capture failed in flicker measure");
        const auto* fp = static_cast<const __fp16*>(vk->await_proxy(slot, 2000));
        if (!fp) throw std::runtime_error("await_proxy failed in flicker measure");
        for (int i = 0; i < gw * gh; ++i) {
            proxies[fi][size_t(i) * 3u + 0u] = float(fp[size_t(i) * 4u + 0u]);
            proxies[fi][size_t(i) * 3u + 1u] = float(fp[size_t(i) * 4u + 1u]);
            proxies[fi][size_t(i) * 3u + 2u] = float(fp[size_t(i) * 4u + 2u]);
        }
    }
    vk->drain();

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

double bench_proxy_gpu_ms(HWND hw, ID3D11Device* d3d11, ID3D11Texture2D* tex,
                          int W, int H, int g1w, int g1h, int g2w, int g2h,
                          const foveated::GpuWarp& warp, bool foveateArea, int iters = 160) {
    hexen::vk_apex::Config cfg{};
    cfg.hdr = true;
    cfg.use_qcom_box = true;
    cfg.foveate_area = foveateArea;
    cfg.use_tile_memory = true;
    cfg.single_submit = false;
    cfg.use_fifo_latest = true;
    cfg.use_host_image_copy = true;
    cfg.skip_ready_sem = true;
    AsyncVk::Clocks clocks;
    AsyncVk::DirectStats dstats{};
    auto vk = hexen::vk_apex::make_vulkan_apex(hw, d3d11, W, H, g1w, g1h, g2w, g2h, cfg, false, 2, &clocks, &dstats, {});
    vk->inputWhite = 2.5f;
    vk->set_foveation(warp);

    std::vector<__fp16> zero_grid(size_t(g2w) * size_t(g2h) * 4u, __fp16(0.0f));
    AsyncVk::Frame f{};
    f.width = W; f.height = H; f.outWidth = W; f.outHeight = H;
    f.action = 0; f.hdr = 1; f.white = 2.5f; f.rounded = 1;
    f.firstW = g1w; f.firstH = g1h; f.gridW = g2w; f.gridH = g2h;

    for (int i = 0; i < iters; ++i) {
        const int slot = vk->capture(tex, 0, 0, nullptr, {});
        if (slot < 0) throw std::runtime_error("bench capture failed");
        if (!vk->await_proxy(slot, 2000)) throw std::runtime_error("bench await_proxy failed");
        vk->render(f, zero_grid.data(), zero_grid.data(), 1);
        vk->present(nullptr, {}, {}, nullptr, false);
    }
    vk->drain();

    // dstats.dxTiming row layout: [0]=proxyMs, [1]=flowMs, [2]=reconMs, [3]=drawMs, [4]=uploadCpuMs, [5]=submitCpuMs
    std::vector<double> gpu_ms;
    const size_t skip = std::min<size_t>(20, dstats.dxTiming.size() / 4);
    for (size_t i = skip; i < dstats.dxTiming.size(); ++i) {
        if (dstats.dxTiming[i][0] > 0.0 && dstats.dxTiming[i][0] < 50.0) gpu_ms.push_back(dstats.dxTiming[i][0]);
    }
    if (gpu_ms.size() < 20) {
        throw std::runtime_error("Insufficient GPU proxy timestamp samples in bench_proxy_gpu_ms");
    }
    return percentile(gpu_ms, 0.50);
}

} // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"HexEnVkFoveateAreaBenchWnd";
    RegisterClassExW(&wc);
    constexpr int W = 2880, H = 1800;
    HWND hw = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, wc.lpszClassName,
                              L"HexEnVkFoveateAreaBench", WS_POPUP, 0, 0, 640, 360,
                              nullptr, nullptr, wc.hInstance, nullptr);
    if (!hw) throw std::runtime_error("CreateWindowExW failed");

    ComPtr<ID3D11Device> d3d11;
    ComPtr<ID3D11DeviceContext> ctx11;
    hr_ok(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                            D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0,
                            D3D11_SDK_VERSION, &d3d11, nullptr, &ctx11),
          "D3D11CreateDevice");

    // 1. Verify maxBoxFilterBlockSize query + exact split-cell parity (override=8 vs native 64 vs CPU).
    foveated::Layout lay_dense{};
    foveated::Settings s_dense(true, 60, 60, 0, 0);
    if (!lay_dense.build(W, H, 512, 288, 384, 224, s_dense, /*dense=*/true, /*fixed_grid=*/false)) {
        throw std::runtime_error("foveated::Layout::build(512->384 dense) failed");
    }
    foveated::Plan pl_dense{};
    pl_dense.first.graph = 0;
    pl_dense.first.density = 1;
    pl_dense.first.map = lay_dense;
    const auto warp_dense = foveated::make_gpu_warp(pl_dense, 0, 0, 384, 224, false);

    std::vector<__fp16> host_f0;
    auto tex0 = make_pan_hdr_texture(d3d11.Get(), W, H, 0.0f, 0.0f, &host_f0);
    const auto cpu_ref = cpu_foveated_box_ref(host_f0, W, H, lay_dense, 384, 224, 2.5f);

    auto run_proxy_once = [&](uint32_t overrideMax, hexen::vk_apex::Caps* capsOut) -> std::vector<float> {
        hexen::vk_apex::Config cfg{};
        cfg.hdr = true;
        cfg.use_qcom_box = true;
        cfg.foveate_area = true;
        cfg.override_max_box_size = overrideMax;
        cfg.use_tile_memory = true;
        cfg.single_submit = false;
        cfg.use_fifo_latest = true;
        cfg.use_host_image_copy = true;
        cfg.skip_ready_sem = true;
        auto vk = hexen::vk_apex::make_vulkan_apex(hw, d3d11.Get(), W, H, 0, 0, 384, 224, cfg, false, 2, nullptr, nullptr, {}, capsOut);
        vk->inputWhite = 2.5f;
        vk->set_foveation(warp_dense);
        const int slot = vk->capture(tex0.Get(), 0, 0, nullptr, {});
        if (slot < 0) throw std::runtime_error("parity capture failed");
        const auto* fp = static_cast<const __fp16*>(vk->await_proxy(slot, 2000));
        if (!fp) throw std::runtime_error("parity await_proxy failed");
        std::vector<float> out(384u * 224u * 3u);
        for (size_t i = 0; i < 384u * 224u; ++i) {
            out[i * 3 + 0] = float(fp[i * 4 + 0]);
            out[i * 3 + 1] = float(fp[i * 4 + 1]);
            out[i * 3 + 2] = float(fp[i * 4 + 2]);
        }
        vk->drain();
        return out;
    };

    hexen::vk_apex::Caps caps{};
    const auto gpu_native = run_proxy_once(0u, &caps);
    const auto gpu_split8 = run_proxy_once(8u, nullptr);

    auto diff_stats = [](const std::vector<float>& a, const std::vector<float>& b, double& rms, double& mx) {
        double sq = 0.0; mx = 0.0;
        for (size_t i = 0; i < a.size(); ++i) {
            const double d = std::fabs(double(a[i]) - double(b[i]));
            sq += d * d;
            mx = std::max(mx, d);
        }
        rms = std::sqrt(sq / double(std::max<size_t>(1, a.size())));
    };
    double rms_cpu = 0.0, max_cpu = 0.0, rms_split = 0.0, max_split = 0.0;
    diff_stats(gpu_native, cpu_ref, rms_cpu, max_cpu);
    diff_stats(gpu_native, gpu_split8, rms_split, max_split);
    size_t worst_i = 0; double worst_d = -1.0;
    for (size_t i = 0; i < gpu_native.size(); ++i) {
        const double d = std::fabs(double(gpu_native[i]) - double(cpu_ref[i]));
        if (d > worst_d) { worst_d = d; worst_i = i; }
    }
    const int wpx = int((worst_i / 3) % 384), wpy = int((worst_i / 3) / 384), wc_ch = int(worst_i % 3);
    std::printf("[step6] maxBoxFilterBlockSize=%ux%u | native_vs_cpu rms=%.6f max=%.6f (at %d,%d ch=%d gpu=%.5f cpu=%.5f) | split8_vs_native rms=%.6f max=%.6f\n",
                caps.qcom_max_box_w, caps.qcom_max_box_h, rms_cpu, max_cpu, wpx, wpy, wc_ch,
                gpu_native[worst_i], cpu_ref[worst_i], rms_split, max_split);
    std::fflush(stdout);
    if (!caps.qcom_box_filter || caps.qcom_max_box_w == 0 || caps.qcom_max_box_h == 0) {
        throw std::runtime_error("Device did not report qcom_max_box_filter_block_size");
    }
    if (rms_cpu >= 0.001 || max_cpu >= 0.01 || rms_split >= 0.001 || max_split >= 0.01) {
        throw std::runtime_error("Foveated area box parity exceeded strict limits");
    }

    // 2. Slow-pan temporal flicker comparison (16 frames, 1.5 px/frame X + 0.5 px/frame Y).
    constexpr int kPanFrames = 16;
    constexpr float kPanDx = 1.5f, kPanDy = 0.5f;
    std::vector<ComPtr<ID3D11Texture2D>> pan_frames;
    pan_frames.reserve(kPanFrames);
    for (int i = 0; i < kPanFrames; ++i) {
        pan_frames.push_back(make_pan_hdr_texture(d3d11.Get(), W, H, float(i) * kPanDx, float(i) * kPanDy));
    }
    const auto fl_off = measure_pan_flicker(hw, d3d11.Get(), W, H, lay_dense, 384, 224, pan_frames, kPanDx, kPanDy, false);
    const auto fl_on  = measure_pan_flicker(hw, d3d11.Get(), W, H, lay_dense, 384, 224, pan_frames, kPanDx, kPanDy, true);
    const double edge_drop_pct = (fl_off.edge_rms > 0.0) ? ((fl_off.edge_rms - fl_on.edge_rms) / fl_off.edge_rms * 100.0) : 0.0;
    const double center_drop_pct = (fl_off.center_rms > 0.0) ? ((fl_off.center_rms - fl_on.center_rms) / fl_off.center_rms * 100.0) : 0.0;
    std::printf("[step6] 2880x1800 slow-pan 512->384 (edge cell max=%.1f px, center min=%.1f px):\n"
                "        4-tap OFF : edge_rms=%.5f center_rms=%.5f\n"
                "        area  ON  : edge_rms=%.5f center_rms=%.5f\n"
                "        reduction : edge=%+.1f%% center=%+.1f%%\n",
                fl_on.max_edge_cell_px, fl_on.min_center_cell_px,
                fl_off.edge_rms, fl_off.center_rms,
                fl_on.edge_rms, fl_on.center_rms,
                edge_drop_pct, center_drop_pct);
    if (edge_drop_pct < 25.0) {
        throw std::runtime_error("Edge flicker reduction below 25% pass rule");
    }
    if (fl_on.center_rms > fl_off.center_rms * 1.02) {
        throw std::runtime_error("Protected center flicker regressed");
    }

    // 3. Mirrored ABBA GPU timing microbenchmark at 2880x1800 HDR:
    //    (a) 1x_512->384 dense foveated, and (b) 2x_512_640 balanced (384x224 fov + 640x360 uniform).
    auto run_abba = [&](const char* label, int g1w, int g1h, int g2w, int g2h, const foveated::GpuWarp& wp) {
        const double off1 = bench_proxy_gpu_ms(hw, d3d11.Get(), tex0.Get(), W, H, g1w, g1h, g2w, g2h, wp, false);
        const double on1  = bench_proxy_gpu_ms(hw, d3d11.Get(), tex0.Get(), W, H, g1w, g1h, g2w, g2h, wp, true);
        const double on2  = bench_proxy_gpu_ms(hw, d3d11.Get(), tex0.Get(), W, H, g1w, g1h, g2w, g2h, wp, true);
        const double off2 = bench_proxy_gpu_ms(hw, d3d11.Get(), tex0.Get(), W, H, g1w, g1h, g2w, g2h, wp, false);
        const double off_m = 0.5 * (off1 + off2);
        const double on_m  = 0.5 * (on1 + on2);
        const double delta = on_m - off_m;
        std::printf("[step6] GPU proxy p50 ABBA %s: OFF=%.4f ms (%.4f/%.4f) | ON=%.4f ms (%.4f/%.4f) | delta=%+.4f ms\n",
                    label, off_m, off1, off2, on_m, on1, on2, delta);
        if (delta > 0.10) {
            throw std::runtime_error(std::string("Added GPU proxy time exceeded 0.10 ms on ") + label);
        }
    };
    run_abba("1x_512->384_fov", 0, 0, 384, 224, warp_dense);

    foveated::Plan pl_2x{};
    pl_2x.first.graph = 0; pl_2x.first.density = 1; pl_2x.first.map = lay_dense;
    pl_2x.second.graph = 1; pl_2x.second.density = -1;
    const auto warp_2x = foveated::make_gpu_warp(pl_2x, 384, 224, 640, 360, true);
    run_abba("2x_512_640_bal", 384, 224, 640, 360, warp_2x);

    DestroyWindow(hw);
    std::printf("[vk_foveate_area_bench] ALL PASS\n");
    return 0;
}
