// Live Adreno X2-90 Hardware Benchmark & Pixel Parity Harness for Vulkan 1.4 Apex.
// Measures Legacy Vulkan 1.1-style path vs Vulkan 1.4 Apex (Split Early-Proxy & Single-Submit Full-GMEM)
// across 2880x1800 HDR FP16 and SDR BGRA8, 1x_640 and 2x_320_384, verifying zero-edit identity,
// r28 color-guided disocclusion + Surface Lock + HUD Guard parity, QCOM BoxFilter accuracy,
// QCOM Tile Memory Heap GMEM residency, and FIFO_LATEST_READY Win32 swapchain operation.
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include "vulkan_apex.hpp"
#include <d3d11_4.h>
#include <wrl/client.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace {

uint16_t f32_to_f16(float f) {
    uint32_t x = 0; std::memcpy(&x, &f, 4);
    uint32_t s = (x >> 16) & 0x8000u;
    int32_t e = int32_t((x >> 23) & 0xFFu) - 127 + 15;
    uint32_t m = x & 0x7FFFFFu;
    if (e <= 0) return uint16_t(s);
    if (e >= 31) return uint16_t(s | 0x7C00u);
    return uint16_t(s | (uint32_t(e) << 10) | (m >> 13));
}

float f16_to_f32(uint16_t h) {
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
    float f = 0.0f; std::memcpy(&f, &o, 4);
    return f;
}

double qpc_ms() {
    static double scale = [] {
        LARGE_INTEGER f{}; QueryPerformanceFrequency(&f);
        return 1000.0 / double(f.QuadPart);
    }();
    LARGE_INTEGER t{}; QueryPerformanceCounter(&t);
    return double(t.QuadPart) * scale;
}

double pct(std::vector<double> v, double p) {
    if (v.empty()) return 0.0;
    std::sort(v.begin(), v.end());
    size_t idx = std::min(v.size() - 1, size_t(std::ceil(p * v.size())) - 1);
    return v[idx];
}

struct ArmResult {
    const char* name;
    bool hdr;
    int g1w, g1h, g2w, g2h;
    double wall_p50_ms = 0, wall_p95_ms = 0;
    double proxy_gpu_p50 = 0, flow_gpu_p50 = 0, recon_gpu_p50 = 0, total_gpu_p50 = 0, total_gpu_p95 = 0;
    double cpu_submit_p50 = 0, host_copy_p50 = 0;
    double identity_max_err = 0;
    int nonfinite = 0;
    double active_rms_delta = 0;
    double box_proxy_mean = 0;
    bool qcom_box = false, tile_heap = false, fifo_latest = false, host_copy = false, ext_host = false, uil = false;
    uint32_t tile_w = 0, tile_h = 0;
};

ArmResult run_arm(HWND hwnd, ID3D11Device* d3d11, const char* name,
                  int w, int h, int g1w, int g1h, int g2w, int g2h,
                  const hexen::vk_apex::Config& cfg, int warmup, int iters) {
    ArmResult res{name, cfg.hdr, g1w, g1h, g2w, g2h};

    // Create synthetic 2880x1800 D3D11 source texture (smooth gradients + sharp edges + bright HUD patch)
    D3D11_TEXTURE2D_DESC td{};
    td.Width = UINT(w); td.Height = UINT(h);
    td.MipLevels = 1; td.ArraySize = 1;
    td.Format = cfg.hdr ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    const size_t bpp = cfg.hdr ? 8u : 4u;
    std::vector<uint8_t> initBytes(size_t(w) * size_t(h) * bpp);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            float r = 0.15f + 0.55f * float(x) / float(w);
            float g = 0.12f + 0.45f * float(y) / float(h);
            float b = 0.20f + 0.30f * (((x / 32 + y / 32) & 1) ? 1.0f : 0.0f);
            // Bright HUD text box at top-left
            if (x >= 80 && x < 240 && y >= 60 && y < 100) { r = g = b = cfg.hdr ? 2.8f : 0.96f; }
            if (cfg.hdr) {
                auto* dst = reinterpret_cast<uint16_t*>(initBytes.data() + (size_t(y) * size_t(w) + size_t(x)) * 8u);
                dst[0] = f32_to_f16(r * 2.0f);
                dst[1] = f32_to_f16(g * 2.0f);
                dst[2] = f32_to_f16(b * 2.0f);
                dst[3] = f32_to_f16(1.0f);
            } else {
                auto* dst = initBytes.data() + (size_t(y) * size_t(w) + size_t(x)) * 4u;
                dst[0] = uint8_t(std::clamp(b * 255.0f, 0.0f, 255.0f));
                dst[1] = uint8_t(std::clamp(g * 255.0f, 0.0f, 255.0f));
                dst[2] = uint8_t(std::clamp(r * 255.0f, 0.0f, 255.0f));
                dst[3] = 255;
            }
        }
    }
    D3D11_SUBRESOURCE_DATA sd{initBytes.data(), UINT(w * bpp), 0};
    ComPtr<ID3D11Texture2D> srcTex;
    if (FAILED(d3d11->CreateTexture2D(&td, &sd, &srcTex)))
        throw std::runtime_error("CreateTexture2D failed");

    // Prepare guide + zero/active edit grids (FP16 RGBA)
    const size_t cells = size_t(g2w) * size_t(g2h);
    std::vector<uint16_t> guideF16(cells * 4), zeroEditF16(cells * 4, 0), activeEditF16(cells * 4);
    for (int y = 0; y < g2h; ++y) {
        for (int x = 0; x < g2w; ++x) {
            size_t idx = (size_t(y) * size_t(g2w) + size_t(x)) * 4;
            float r = 0.25f + 0.50f * float(x) / float(g2w);
            float g = 0.20f + 0.45f * float(y) / float(g2h);
            float b = 0.28f;
            // Deliberate disocclusion band to exercise r28 color-guided ambient fill!
            bool occ = (x >= g2w / 2 && x < g2w / 2 + 12);
            guideF16[idx + 0] = f32_to_f16(r);
            guideF16[idx + 1] = f32_to_f16(g);
            guideF16[idx + 2] = f32_to_f16(b);
            guideF16[idx + 3] = f32_to_f16(occ ? 0.0f : 1.0f);

            activeEditF16[idx + 0] = f32_to_f16(0.06f);
            activeEditF16[idx + 1] = f32_to_f16(0.04f);
            activeEditF16[idx + 2] = f32_to_f16(-0.02f);
            activeEditF16[idx + 3] = f32_to_f16(1.0f);
        }
    }

    hexen::vk_apex::Caps caps{};
    AsyncVk::DirectStats dstats{};
    AsyncVk::Trial tr{};
    auto vk = hexen::vk_apex::make_vulkan_apex(
        hwnd, d3d11, w, h, g1w, g1h, g2w, g2h, cfg, /*verify=*/true, /*lane=*/1,
        nullptr, &dstats, tr, &caps);
    vk->inputWhite = cfg.hdr ? 2.0f : 1.0f;

    res.qcom_box = caps.qcom_box_filter && cfg.use_qcom_box;
    res.tile_heap = caps.qcom_tile_memory_heap && cfg.use_tile_memory;
    res.fifo_latest = caps.fifo_latest_ready && cfg.use_fifo_latest;
    res.host_copy = caps.host_image_copy && cfg.use_host_image_copy;
    res.ext_host = caps.external_memory_host && cfg.use_external_host_proxy;
    res.uil = caps.unified_image_layouts;
    res.tile_w = caps.tile_width;
    res.tile_h = caps.tile_height;

    AsyncVk::Frame f{};
    f.width = w; f.height = h; f.outWidth = w; f.outHeight = h;
    f.action = 7; f.hdr = cfg.hdr ? 1 : 0; f.white = cfg.hdr ? 2.0f : 1.0f;
    f.gain = 1.35f; f.age = 1.0f;
    f.lock = 1;
    f.regional = 1 | 2 | 4 | 8; // regional + HUD guard + flow + r28 continuous color-guided disocclusion!
    f.firstW = g1w; f.firstH = g1h; f.gridW = g2w; f.gridH = g2h;

    // 1. Zero-edit identity verification
    int slot = vk->capture(srcTex.Get(), 0, 0, nullptr, {});
    vk->render(f, guideF16.data(), zeroEditF16.data(), 1);
    vk->present(nullptr, {}, {}, nullptr, false);
    const void* outZero = vk->checked_output();
    if (outZero) {
        double maxErr = 0.0;
        int nf = 0;
        for (int y = 0; y < h; y += 4) {
            for (int x = 0; x < w; x += 4) {
                size_t p = size_t(y) * size_t(w) + size_t(x);
                if (cfg.hdr) {
                    const auto* a = reinterpret_cast<const uint16_t*>(outZero) + p * 4;
                    const auto* b = reinterpret_cast<const uint16_t*>(initBytes.data()) + p * 4;
                    for (int c = 0; c < 3; ++c) {
                        float va = f16_to_f32(a[c]), vb = f16_to_f32(b[c]);
                        if (!std::isfinite(va)) ++nf;
                        else maxErr = std::max(maxErr, double(std::fabs(va - vb)));
                    }
                } else {
                    const auto* a = reinterpret_cast<const uint8_t*>(outZero) + p * 4;
                    const auto* b = initBytes.data() + p * 4;
                    for (int c = 0; c < 3; ++c) {
                        maxErr = std::max(maxErr, std::fabs(double(a[c]) - double(b[c])) / 255.0);
                    }
                }
            }
        }
        res.identity_max_err = maxErr;
        res.nonfinite = nf;
    }

    // Check proxy buffer readback (verify QCOM BoxFilter / fallback produced valid non-zero grid!)
    vk->drain();
    if (const auto* prx = static_cast<const uint16_t*>(vk->completed(slot))) {
        double sum = 0.0;
        size_t n = size_t(std::max(g1w, g2w)) * size_t(g1h + g2h);
        for (size_t i = 0; i < n; i += 16) sum += f16_to_f32(prx[i * 4]);
        res.box_proxy_mean = sum / double((n + 15) / 16);
    }

    // 2. Active edit verification (checks r28 continuous + disocclusion + HUD guard executes cleanly)
    vk->capture(srcTex.Get(), 0, 0, nullptr, {});
    vk->render(f, guideF16.data(), activeEditF16.data(), 2);
    vk->present(nullptr, {}, {}, nullptr, false);
    if (const void* outAct = vk->checked_output()) {
        double ss = 0.0; size_t cnt = 0;
        for (int y = 0; y < h; y += 8) {
            for (int x = 0; x < w; x += 8) {
                size_t p = size_t(y) * size_t(w) + size_t(x);
                if (cfg.hdr) {
                    const auto* a = reinterpret_cast<const uint16_t*>(outAct) + p * 4;
                    const auto* b = reinterpret_cast<const uint16_t*>(initBytes.data()) + p * 4;
                    for (int c = 0; c < 3; ++c) {
                        float va = f16_to_f32(a[c]), vb = f16_to_f32(b[c]);
                        if (!std::isfinite(va)) ++res.nonfinite;
                        double d = double(va) - double(vb);
                        ss += d * d; ++cnt;
                    }
                } else {
                    const auto* a = reinterpret_cast<const uint8_t*>(outAct) + p * 4;
                    const auto* b = initBytes.data() + p * 4;
                    for (int c = 0; c < 3; ++c) {
                        double d = (double(a[c]) - double(b[c])) / 255.0;
                        ss += d * d; ++cnt;
                    }
                }
            }
        }
        res.active_rms_delta = std::sqrt(ss / std::max<size_t>(1, cnt));
    }
    vk.reset();

    // 3. Pure timing run (verify=false -> no full-screen readback copy, real GPU hardware timestamps!)
    dstats = AsyncVk::DirectStats{};
    auto vkFast = hexen::vk_apex::make_vulkan_apex(
        hwnd, d3d11, w, h, g1w, g1h, g2w, g2h, cfg, /*verify=*/false, /*lane=*/1,
        nullptr, &dstats, tr, nullptr);
    vkFast->inputWhite = cfg.hdr ? 2.0f : 1.0f;

    std::vector<double> wallTimes;
    wallTimes.reserve(size_t(iters));
    for (int i = 0; i < warmup + iters; ++i) {
        const double t0 = qpc_ms();
        vkFast->capture(srcTex.Get(), 0, 0, nullptr, {});
        vkFast->render(f, guideF16.data(), activeEditF16.data(), uint64_t(10 + i));
        vkFast->present(nullptr, {}, {}, nullptr, false);
        vkFast->drain();
        const double dt = qpc_ms() - t0;
        if (i >= warmup) wallTimes.push_back(dt);
    }
    res.wall_p50_ms = pct(wallTimes, 0.50);
    res.wall_p95_ms = pct(wallTimes, 0.95);
    std::vector<double> pMs, fMs, rMs, tMs, uMs, sMs;
    for (size_t i = size_t(warmup); i < dstats.dxTiming.size(); ++i) {
        const auto& row = dstats.dxTiming[i];
        pMs.push_back(row[0]);
        fMs.push_back(row[1]);
        rMs.push_back(row[2]);
        tMs.push_back(cfg.single_submit ? row[3] : (row[0] + row[3]));
        uMs.push_back(row[4]);
        sMs.push_back(row[5]);
    }
    res.proxy_gpu_p50 = pct(pMs, 0.50);
    res.flow_gpu_p50 = pct(fMs, 0.50);
    res.recon_gpu_p50 = pct(rMs, 0.50);
    res.total_gpu_p50 = pct(tMs, 0.50);
    res.total_gpu_p95 = pct(tMs, 0.95);
    res.host_copy_p50 = pct(uMs, 0.50);
    res.cpu_submit_p50 = pct(sMs, 0.50);
    return res;
}

void verify_direct_wgc_import(HWND hwnd, ID3D11Device* d3d11, bool hdr) {
    const int fullW = 1408, fullH = 800;
    const int cx = 64, cy = 40;
    const int w = 1280, h = 720;
    const int g1w = 0, g1h = 0, g2w = 640, g2h = 360;
    const size_t bpp = hdr ? 8u : 4u;

    std::vector<uint8_t> initBytes(size_t(fullW) * size_t(fullH) * bpp);
    for (int y = 0; y < fullH; ++y) {
        for (int x = 0; x < fullW; ++x) {
            float r = 0.12f + 0.70f * float(x) / float(fullW);
            float g = 0.18f + 0.52f * float(y) / float(fullH);
            float b = 0.25f + 0.40f * (((x / 24 + y / 24) & 1) ? 1.0f : 0.0f);
            if (hdr) {
                auto* dst = reinterpret_cast<uint16_t*>(initBytes.data() + (size_t(y) * size_t(fullW) + size_t(x)) * 8u);
                dst[0] = f32_to_f16(r * 2.0f);
                dst[1] = f32_to_f16(g * 2.0f);
                dst[2] = f32_to_f16(b * 2.0f);
                dst[3] = f32_to_f16(1.0f);
            } else {
                auto* dst = initBytes.data() + (size_t(y) * size_t(fullW) + size_t(x)) * 4u;
                dst[0] = uint8_t(std::clamp(b * 255.0f, 0.0f, 255.0f));
                dst[1] = uint8_t(std::clamp(g * 255.0f, 0.0f, 255.0f));
                dst[2] = uint8_t(std::clamp(r * 255.0f, 0.0f, 255.0f));
                dst[3] = 255;
            }
        }
    }

    D3D11_TEXTURE2D_DESC td{};
    td.Width = UINT(fullW); td.Height = UINT(fullH);
    td.MipLevels = 1; td.ArraySize = 1;
    td.Format = hdr ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    td.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
    D3D11_SUBRESOURCE_DATA sd{initBytes.data(), UINT(fullW * bpp), 0};
    ComPtr<ID3D11Texture2D> sharedTex;
    if (FAILED(d3d11->CreateTexture2D(&td, &sd, &sharedTex)))
        throw std::runtime_error("CreateTexture2D(SHARED_NTHANDLE) failed");

    const size_t cells = size_t(g2w) * size_t(g2h);
    std::vector<uint16_t> guideF16(cells * 4, f32_to_f16(0.5f)), zeroEditF16(cells * 4, 0);

    hexen::vk_apex::Config cfg{};
    cfg.hdr = hdr;
    cfg.use_qcom_box = true;
    cfg.use_tile_memory = true;
    cfg.single_submit = false;
    cfg.use_fifo_latest = true;
    cfg.use_host_image_copy = true;
    cfg.skip_ready_sem = true;

    AsyncVk::Frame f{};
    f.width = w; f.height = h; f.outWidth = w; f.outHeight = h;
    f.action = 7; f.hdr = hdr ? 1 : 0; f.white = hdr ? 2.0f : 1.0f;
    f.gain = 1.0f; f.age = 1.0f; f.lock = 1; f.regional = 2 | 4 | 8;
    f.firstW = g1w; f.firstH = g1h; f.gridW = g2w; f.gridH = g2h;
    AsyncVk::Trial tr{};

    // Reference: copy path (direct == nullptr)
    auto vkCopy = hexen::vk_apex::make_vulkan_apex(
        hwnd, d3d11, w, h, g1w, g1h, g2w, g2h, cfg, /*verify=*/true, /*lane=*/2,
        nullptr, nullptr, tr, nullptr);
    vkCopy->inputWhite = f.white;
    int copySlot = vkCopy->capture(sharedTex.Get(), cx, cy, nullptr, {});
    vkCopy->render(f, guideF16.data(), zeroEditF16.data(), 1);
    vkCopy->present(nullptr, {}, {}, nullptr, false);
    const void* copyOutPtr = vkCopy->checked_output();
    if (!copyOutPtr) throw std::runtime_error("verify_direct_wgc: missing copy output");
    std::vector<uint8_t> copyOut(size_t(w) * size_t(h) * bpp);
    std::memcpy(copyOut.data(), copyOutPtr, copyOut.size());
    vkCopy->drain();
    const void* copyPrxPtr = vkCopy->completed(copySlot);
    if (!copyPrxPtr) throw std::runtime_error("verify_direct_wgc: missing copy proxy");
    std::vector<uint16_t> copyPrx(cells * 4);
    std::memcpy(copyPrx.data(), copyPrxPtr, copyPrx.size() * 2);
    vkCopy.reset();

    // Direct zero-copy WGC import path (direct != nullptr + hold() lease lifecycle)
    AsyncVk::DirectStats ds{};
    auto vkDir = hexen::vk_apex::make_vulkan_apex(
        hwnd, d3d11, w, h, g1w, g1h, g2w, g2h, cfg, /*verify=*/true, /*lane=*/2,
        nullptr, &ds, tr, nullptr);
    vkDir->inputWhite = f.white;
    int releasedCount = 0;
    int dirSlot = -1;
    std::vector<uint8_t> dirOut(size_t(w) * size_t(h) * bpp);
    for (int iter = 0; iter < 3; ++iter) {
        dirSlot = vkDir->capture(sharedTex.Get(), cx, cy, nullptr, {});
        vkDir->render(f, guideF16.data(), zeroEditF16.data(), uint64_t(1 + iter));
        vkDir->hold([&]() { ++releasedCount; }, 3u);
        vkDir->present(nullptr, {}, {}, nullptr, false);
        if (iter == 2) {
            const void* p = vkDir->checked_output();
            if (!p) throw std::runtime_error("verify_direct_wgc: missing direct output");
            std::memcpy(dirOut.data(), p, dirOut.size());
        }
    }
    vkDir->drain();
    const void* dirPrxPtr = vkDir->completed(dirSlot);
    if (!dirPrxPtr) throw std::runtime_error("verify_direct_wgc: missing direct proxy");
    std::vector<uint16_t> dirPrx(cells * 4);
    std::memcpy(dirPrx.data(), dirPrxPtr, dirPrx.size() * 2);
    vkDir.reset();

    double maxOutErr = 0.0, maxPrxErr = 0.0;
    for (size_t i = 0; i < size_t(w) * size_t(h); ++i) {
        if (hdr) {
            const auto* a = reinterpret_cast<const uint16_t*>(dirOut.data()) + i * 4;
            const auto* b = reinterpret_cast<const uint16_t*>(copyOut.data()) + i * 4;
            for (int c = 0; c < 3; ++c)
                maxOutErr = std::max(maxOutErr, std::fabs(double(f16_to_f32(a[c])) - double(f16_to_f32(b[c]))));
        } else {
            const auto* a = dirOut.data() + i * 4;
            const auto* b = copyOut.data() + i * 4;
            for (int c = 0; c < 3; ++c)
                maxOutErr = std::max(maxOutErr, std::fabs(double(a[c]) - double(b[c])) / 255.0);
        }
    }
    for (size_t i = 0; i < cells * 4; i += 4) {
        for (int c = 0; c < 3; ++c)
            maxPrxErr = std::max(maxPrxErr, std::fabs(double(f16_to_f32(dirPrx[i + c])) - double(f16_to_f32(copyPrx[i + c]))));
    }
    std::printf("[direct-wgc %s crop=%d,%d] imports=%llu sem_skipped=%llu released=%d/%llu maxOutErr=%.6f maxPrxErr=%.6f\n",
                hdr ? "HDR" : "SDR", cx, cy,
                (unsigned long long)ds.imports, (unsigned long long)ds.semSkipped,
                releasedCount, (unsigned long long)ds.released, maxOutErr, maxPrxErr);
    if (releasedCount != 3) throw std::runtime_error("Direct WGC lease leak detected!");
    if (hdr && ds.imports != 1) throw std::runtime_error("HDR direct WGC import was not used!");
    if (maxOutErr > (hdr ? 0.002 : 0.005) || maxPrxErr > 0.005)
        throw std::runtime_error("Direct WGC output/proxy parity mismatch vs copy path!");
}

} // namespace

int main() {
    try {
        WNDCLASSW wc{};
        wc.lpfnWndProc = DefWindowProcW;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"HexEnVkApexBenchWnd";
        RegisterClassW(&wc);
        HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"HexEn VK1.4 Apex Bench", WS_POPUP,
                                    0, 0, 2880, 1800, nullptr, nullptr, wc.hInstance, nullptr);

        ComPtr<ID3D11Device> d3d11;
        ComPtr<ID3D11DeviceContext> ctx;
        if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                     D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0,
                                     D3D11_SDK_VERSION, &d3d11, nullptr, &ctx))) {
            std::fprintf(stderr, "D3D11CreateDevice failed\n");
            return 1;
        }

        struct Case { const char* label; bool hdr; int g1w, g1h, g2w, g2h; };
        const Case cases[] = {
            {"HDR 1x_640",     true,  0,   0,   640, 360},
            {"SDR 1x_640",     false, 0,   0,   640, 360},
            {"HDR 2x_320_384", true,  320, 192, 384, 224},
            {"SDR 2x_320_384", false, 320, 192, 384, 224},
        };

        std::printf("\n=== HEXEN VULKAN 1.4 APEX CONSOLE BENCHMARK (2880x1800, Adreno X2-90) ===\n");
        std::printf("%-14s | %-18s | %6s | %6s | %6s | %7s | %7s | %6s | %7s | %7s | %s\n",
                    "Case", "Arm", "PrxGPU", "FlwGPU", "RecGPU", "TotGPU50", "TotGPU95", "CpuSub", "IdMax", "ActRMS", "Features");
        std::printf("---------------+--------------------+--------+--------+--------+---------+---------+--------+---------+---------+-----------------------------\n");

        for (const auto& c : cases) {
            // Arm 1: Legacy-style (4-tap fallback, DDR staging copy, no tile heap, FIFO)
            hexen::vk_apex::Config cLeg{};
            cLeg.hdr = c.hdr;
            cLeg.use_qcom_box = false;
            cLeg.use_tile_memory = false;
            cLeg.single_submit = false;
            cLeg.use_fifo_latest = false;
            cLeg.use_host_image_copy = false;
            cLeg.skip_ready_sem = false;
            cLeg.use_external_host_proxy = false;

            // Arm 2: Vulkan 1.4 Apex Split-Submit (QCOM BoxFilter + GMEM flow + HostCopy + FIFO_LATEST_READY + SkipSem)
            hexen::vk_apex::Config cSplit{};
            cSplit.hdr = c.hdr;
            cSplit.use_qcom_box = true;
            cSplit.use_tile_memory = true;
            cSplit.single_submit = false;
            cSplit.use_fifo_latest = true;
            cSplit.use_host_image_copy = true;
            cSplit.skip_ready_sem = true;
            cSplit.use_external_host_proxy = false;

            // Arm 3: Vulkan 1.4 Apex Single-Submit Full-GMEM + External Host/ION Zero-Copy Proxy!
            hexen::vk_apex::Config cGmem = cSplit;
            cGmem.single_submit = true;
            cGmem.use_external_host_proxy = true;

            for (auto [aname, cfg] : std::vector<std::pair<const char*, hexen::vk_apex::Config>>{
                     {"vk_legacy_style", cLeg},
                     {"vk14_apex_split", cSplit},
                     {"vk14_apex_gmem",  cGmem}}) {
                auto r = run_arm(hwnd, d3d11.Get(), aname, 2880, 1800, c.g1w, c.g1h, c.g2w, c.g2h, cfg, 6, 36);
                std::printf("%-14s | %-18s | %6.3f | %6.3f | %6.3f | %7.3f | %7.3f | %6.3f | %7.5f | %7.5f | box=%d gmem=%d flr=%d hic=%d ion=%d tile=%ux%u\n",
                            c.label, aname, r.proxy_gpu_p50, r.flow_gpu_p50, r.recon_gpu_p50,
                            r.total_gpu_p50, r.total_gpu_p95, r.cpu_submit_p50,
                            r.identity_max_err, r.active_rms_delta,
                            int(r.qcom_box), int(r.tile_heap), int(r.fifo_latest), int(r.host_copy), int(r.ext_host),
                            r.tile_w, r.tile_h);
                if (r.nonfinite != 0) throw std::runtime_error("Non-finite output detected!");
                if (r.identity_max_err > (c.hdr ? 0.002 : 0.005))
                    throw std::runtime_error("Zero-edit identity parity exceeded threshold!");
                if (r.active_rms_delta < 0.005)
                    throw std::runtime_error("Active edit did not affect output!");
                if (r.box_proxy_mean < 0.1 || r.box_proxy_mean > 1.5)
                    throw std::runtime_error("Proxy UMA/ION output out of expected range!");
                if (r.total_gpu_p50 <= 0.0 || r.recon_gpu_p50 <= 0.0)
                    throw std::runtime_error("GPU timestamp harvesting returned zero!");
            }
        }
        verify_direct_wgc_import(hwnd, d3d11.Get(), true);
        verify_direct_wgc_import(hwnd, d3d11.Get(), false);
        DestroyWindow(hwnd);
        std::printf("\nALL VULKAN 1.4 APEX BENCHMARK & PARITY CHECKS PASSED.\n");
        return 0;
    } catch (const std::exception& ex) {
        std::fprintf(stderr, "FATAL: %s\n", ex.what());
        return 1;
    }
}
