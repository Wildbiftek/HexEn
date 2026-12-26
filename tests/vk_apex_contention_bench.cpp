// Offscreen Locked-Safe Vulkan 1.4 Apex Contention & Shader-Cost Benchmark (2880x1800, Adreno X2-90).
// Exercises the exact zero-copy direct WGC 3-texture ring, real vk_apex_ion_lift.comp (14.06 MiB
// VK_EXT_external_memory_host writes), optional QCOM v1 flow_steps, global priority HIGH (512),
// Full-GMEM vs DEVICE_LOCAL compactImg, dynamic single-submit, and normal vs bright-sky HUD Guard scenes.
// Designed to run standalone (unloaded) or concurrently beside preempt_producer --mode dx12-gfx.
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include "vulkan_apex.hpp"
#include "vk_contention_policy.hpp"
#include "third_party/json.hpp"
#include <d3d11_4.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

using Json = nlohmann::json;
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

double mean_of(const std::vector<double>& v) {
    if (v.empty()) return 0.0;
    double s = 0.0;
    for (double x : v) s += x;
    return s / double(v.size());
}

struct Opts {
    std::string name = "custom";
    std::string scene = "normal"; // normal | bright | bright12
    bool hdr = true;
    int action = 7;
    int width = 2880, height = 1800;
    int g1w = 0, g1h = 0, g2w = 640, g2h = 360;
    int lane = 2;
    bool single_submit = false;
    bool dyn_single = false;
    bool adaptive_policy = false;
    bool compact_gmem = true;
    bool high_prio = false;
    bool ion_lift = true;
    bool flow_steps = false;
    bool flow_catchup = false;
    bool hud_guard = true;
    bool run_flow = true;
    int depth = 2; // 1 = synchronous per-frame service latency; 2 = pipelined 3-slot WGC steady throughput
    double pace_ms = 0.0; // >0 paces WGC arrivals (e.g. 16.667 for 60 Hz game)
    int warmup = 15;
    int iters = 120;
};

struct AlignedBuf {
    void* ptr = nullptr;
    size_t bytes = 0;
    explicit AlignedBuf(size_t sz) {
        bytes = (sz + 65535u) & ~size_t(65535u);
        ptr = VirtualAlloc(nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        if (!ptr) throw std::runtime_error("VirtualAlloc failed");
        std::memset(ptr, 0, bytes);
    }
    ~AlignedBuf() { if (ptr) VirtualFree(ptr, 0, MEM_RELEASE); }
    AlignedBuf(const AlignedBuf&) = delete;
    AlignedBuf& operator=(const AlignedBuf&) = delete;
};

} // namespace

int main(int argc, char** argv) try {
    Opts o{};
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        auto need = [&]() -> std::string {
            if (i + 1 >= argc) throw std::runtime_error("Missing value for " + a);
            return argv[++i];
        };
        if (a == "--name") o.name = need();
        else if (a == "--scene") o.scene = need();
        else if (a == "--hdr") o.hdr = std::atoi(need().c_str()) != 0;
        else if (a == "--action") o.action = std::atoi(need().c_str());
        else if (a == "--lane") o.lane = std::atoi(need().c_str());
        else if (a == "--single-submit") o.single_submit = std::atoi(need().c_str()) != 0;
        else if (a == "--dyn-single") o.dyn_single = std::atoi(need().c_str()) != 0;
        else if (a == "--adaptive-policy") o.adaptive_policy = std::atoi(need().c_str()) != 0;
        else if (a == "--compact-gmem") o.compact_gmem = std::atoi(need().c_str()) != 0;
        else if (a == "--high-prio") o.high_prio = std::atoi(need().c_str()) != 0;
        else if (a == "--ion-lift") o.ion_lift = std::atoi(need().c_str()) != 0;
        else if (a == "--flow-steps") o.flow_steps = std::atoi(need().c_str()) != 0;
        else if (a == "--flow-catchup") o.flow_catchup = std::atoi(need().c_str()) != 0;
        else if (a == "--hud-guard") o.hud_guard = std::atoi(need().c_str()) != 0;
        else if (a == "--run-flow") o.run_flow = std::atoi(need().c_str()) != 0;
        else if (a == "--depth") o.depth = std::clamp(std::atoi(need().c_str()), 1, 2);
        else if (a == "--pace-ms") o.pace_ms = std::max(0.0, std::atof(need().c_str()));
        else if (a == "--warmup") o.warmup = std::max(2, std::atoi(need().c_str()));
        else if (a == "--iters") o.iters = std::max(10, std::atoi(need().c_str()));
        else throw std::runtime_error("Unknown arg: " + a);
    }

    WNDCLASSW wc{};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"HexEnVkContentionBenchWnd";
    RegisterClassW(&wc);
    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"HexEn VK Contention Bench", WS_POPUP,
                                0, 0, o.width, o.height, nullptr, nullptr, wc.hInstance, nullptr);

    ComPtr<ID3D11Device> d3d11;
    ComPtr<ID3D11DeviceContext> ctx;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                 D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0,
                                 D3D11_SDK_VERSION, &d3d11, nullptr, &ctx))) {
        throw std::runtime_error("D3D11CreateDevice failed");
    }

    // Build 3-texture SHARED_NTHANDLE source ring (matches live 3-buffer WGC zero-copy import!)
    const size_t bpp = o.hdr ? 8u : 4u;
    const bool brightScene = (o.scene == "bright");
    const bool bright12Scene = (o.scene == "bright12");
    std::array<ComPtr<ID3D11Texture2D>, 3> srcRing;
    std::vector<uint8_t> pixels(size_t(o.width) * size_t(o.height) * bpp);

    for (int k = 0; k < 3; ++k) {
        const float shift = float(k) * 0.03f;
        for (int y = 0; y < o.height; ++y) {
            const float fy = float(y) / float(o.height);
            for (int x = 0; x < o.width; ++x) {
                const float fx = float(x) / float(o.width);
                float r, g, b;
                if (bright12Scene) {
                    // Worst-case 12-tap HUD guard trigger: bright horizontal bands (12 px tall ->
                    // L & R neighbors stay bright so axDiff < 0.16, while U or D at +-14 px is dark
                    // so minDiff > 0.05 -> forces ALL 12 imageLoad(compactImg) calls across 75% of px!)
                    const bool brightBand = (fy < 0.85f) && ((y % 28) < 16);
                    if (brightBand) { r = 0.94f; g = 0.95f; b = 0.96f; }
                    else            { r = 0.12f; g = 0.13f; b = 0.14f; }
                } else if (brightScene) {
                    // 75% bright daylight sky / clouds / snow (peak > 0.70 triggers HUD guard!)
                    if (fy < 0.75f) {
                        const float wave = 0.08f * std::sin(fx * 18.0f + shift * 6.0f) * std::cos(fy * 14.0f);
                        r = 0.82f + wave;
                        g = 0.85f + wave;
                        b = 0.90f + wave;
                    } else {
                        r = 0.22f + 0.18f * fx;
                        g = 0.24f + 0.16f * fy;
                        b = 0.20f;
                    }
                    // Thin crisp bright text-like strokes in top-left & bottom-center
                    if ((y >= 90 && y < 126 && x >= 120 && x < 720 && ((x % 18) < 4 || (y % 18) < 4)) ||
                        (y >= 1520 && y < 1556 && x >= 900 && x < 1900 && ((x % 20) < 4))) {
                        r = g = b = o.hdr ? 1.35f : 0.98f;
                    }
                } else {
                    // Normal dark/mid game frame with small HUD corner
                    r = 0.14f + 0.45f * fx + shift;
                    g = 0.12f + 0.38f * fy;
                    b = 0.18f + 0.24f * ((((x + k * 8) / 32 + y / 32) & 1) ? 1.0f : 0.0f);
                    if (x >= 80 && x < 260 && y >= 60 && y < 104) { r = g = b = o.hdr ? 1.4f : 0.96f; }
                }
                if (o.hdr) {
                    auto* dst = reinterpret_cast<uint16_t*>(pixels.data() + (size_t(y) * size_t(o.width) + size_t(x)) * 8u);
                    dst[0] = f32_to_f16(r * 2.0f);
                    dst[1] = f32_to_f16(g * 2.0f);
                    dst[2] = f32_to_f16(b * 2.0f);
                    dst[3] = f32_to_f16(1.0f);
                } else {
                    auto* dst = pixels.data() + (size_t(y) * size_t(o.width) + size_t(x)) * 4u;
                    dst[0] = uint8_t(std::clamp(b * 255.0f, 0.0f, 255.0f));
                    dst[1] = uint8_t(std::clamp(g * 255.0f, 0.0f, 255.0f));
                    dst[2] = uint8_t(std::clamp(r * 255.0f, 0.0f, 255.0f));
                    dst[3] = 255;
                }
            }
        }
        D3D11_TEXTURE2D_DESC td{};
        td.Width = UINT(o.width); td.Height = UINT(o.height);
        td.MipLevels = 1; td.ArraySize = 1;
        td.Format = o.hdr ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_B8G8R8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        td.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
        D3D11_SUBRESOURCE_DATA sd{pixels.data(), UINT(o.width * bpp), 0};
        if (FAILED(d3d11->CreateTexture2D(&td, &sd, &srcRing[size_t(k)]))) {
            throw std::runtime_error("CreateTexture2D(SHARED_NTHANDLE) failed");
        }
    }

    const size_t cells = size_t(o.g2w) * size_t(o.g2h);
    std::vector<uint16_t> guideF16(cells * 4), editF16(cells * 4);
    for (int y = 0; y < o.g2h; ++y) {
        for (int x = 0; x < o.g2w; ++x) {
            size_t idx = (size_t(y) * size_t(o.g2w) + size_t(x)) * 4;
            bool occ = (x >= o.g2w / 2 && x < o.g2w / 2 + 12);
            guideF16[idx + 0] = f32_to_f16(0.25f + 0.50f * float(x) / float(o.g2w));
            guideF16[idx + 1] = f32_to_f16(0.20f + 0.45f * float(y) / float(o.g2h));
            guideF16[idx + 2] = f32_to_f16(0.28f);
            guideF16[idx + 3] = f32_to_f16(occ ? 0.0f : 1.0f);
            editF16[idx + 0] = f32_to_f16(0.06f);
            editF16[idx + 1] = f32_to_f16(0.04f);
            editF16[idx + 2] = f32_to_f16(-0.02f);
            editF16[idx + 3] = f32_to_f16(1.0f);
        }
    }

    hexen::vk_apex::Config cfg{};
    cfg.hdr = o.hdr;
    cfg.use_qcom_box = true;
    cfg.use_tile_memory = true;
    cfg.compact_in_tile_memory = o.compact_gmem;
    cfg.single_submit = o.single_submit;
    cfg.high_priority = o.high_prio;
    cfg.use_fifo_latest = true;
    cfg.use_host_image_copy = true;
    cfg.skip_ready_sem = true;
    cfg.enable_flow_steps = o.flow_steps || o.flow_catchup;
    cfg.enable_flow_catchup = o.flow_catchup;

    hexen::vk_apex::Caps caps{};
    AsyncVk::DirectStats dstats{};
    AsyncVk::Trial tr{};
    auto vk = hexen::vk_apex::make_vulkan_apex(
        hwnd, d3d11.Get(), o.width, o.height, o.g1w, o.g1h, o.g2w, o.g2h, cfg,
        /*verify=*/false, o.lane, nullptr, &dstats, tr, &caps);
    vk->inputWhite = o.hdr ? 2.0f : 1.0f;
    if (o.dyn_single) vk->set_dynamic_single_submit(true);

    // Optional real 14.06 MiB vk_apex_ion_lift.comp (640x360 -> 640x360x32x2 B = 14,745,600 B, aligned 64 KiB)
    constexpr uint32_t kFieldW = 640, kFieldH = 360;
    const size_t ionBytes = (size_t(kFieldW) * size_t(kFieldH) * 32u * 2u + 65535u) & ~size_t(65535u);
    std::vector<uint16_t> liftW(512, f32_to_f16(0.05f));
    std::vector<uint16_t> noiseF16(size_t(kFieldW) * size_t(kFieldH) * 3u, f32_to_f16(0.01f));
    std::unique_ptr<AlignedBuf> ionBufs[3];
    bool ionConfigured = false;
    if (o.ion_lift && caps.external_memory_host) {
        AsyncVk::IonLiftSpec ispec{};
        ispec.lift_f16_1024b = liftW.data();
        ispec.noise_f16 = noiseF16.data();
        ispec.grid_w = uint32_t(o.g2w); ispec.grid_h = uint32_t(o.g2h);
        ispec.field_w = kFieldW; ispec.field_h = kFieldH;
        ispec.y_offset = 0;
        ispec.in_scale = 1.0f / 65535.0f;
        ispec.in_zp = 32768.0f;
        ispec.slot_count = 3;
        ispec.ion_bytes = ionBytes;
        for (int s = 0; s < 3; ++s) {
            ionBufs[s] = std::make_unique<AlignedBuf>(ionBytes);
            ispec.ion_ptrs[s] = ionBufs[s]->ptr;
        }
        ionConfigured = vk->configure_ion_lift(ispec);
    }

    HANDLE wakeEv = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HANDLE paceTimer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                              TIMER_MODIFY_STATE | SYNCHRONIZE);
    auto sleep_precise = [&](double ms) {
        if (ms <= 0.15) return;
        if (paceTimer) {
            LARGE_INTEGER due{};
            due.QuadPart = -LONGLONG(ms * 10000.0);
            if (SetWaitableTimer(paceTimer, &due, 0, nullptr, nullptr, FALSE)) {
                WaitForSingleObject(paceTimer, DWORD(ms + 25.0));
                return;
            }
        }
        Sleep(DWORD(std::max(1.0, ms)));
    };

    AsyncVk::Frame f{};
    f.width = o.width; f.height = o.height;
    f.outWidth = o.width; f.outHeight = o.height;
    f.action = o.action; f.hdr = o.hdr ? 1 : 0; f.white = o.hdr ? 2.0f : 1.0f;
    f.gain = 1.35f; f.age = 1.0f; f.lock = 1;
    f.regional = 1 | (o.hud_guard ? 2 : 0) | (o.run_flow ? 4 : 0) | 8;
    f.firstW = o.g1w; f.firstH = o.g1h; f.gridW = o.g2w; f.gridH = o.g2h;
    f.pad[1] = o.flow_catchup ? 1 : 0;

    std::vector<double> frameWallMs, proxySvcMs, ionGpuMs;
    frameWallMs.reserve(size_t(o.iters));
    proxySvcMs.reserve(size_t(o.iters));
    ionGpuMs.reserve(size_t(o.iters));

    double steadyT0 = 0.0, steadyT1 = 0.0;
    double nextArrival = qpc_ms();
    uint64_t pickedCount = 0;
    uint64_t lateFrames = 0;
    const int totalIters = o.warmup + o.iters;

    hexen::vk_contention::Policy contPolicy;
    {
        hexen::vk_contention::Config ccfg{};
        ccfg.allow_dynamic_single_submit = !o.single_submit;
        contPolicy.configure(ccfg);
    }
    uint64_t adaptiveOffloadFrames = 0;

    for (int i = 0; i < totalIters; ++i) {
        if (o.pace_ms > 0.0) {
            const double now = qpc_ms();
            if (now < nextArrival) {
                sleep_precise(nextArrival - now);
            } else if (i >= o.warmup && (now - nextArrival) > 2.0) {
                ++lateFrames;
                nextArrival = now;
            }
            nextArrival += o.pace_ms;
        }
        if (i == o.warmup) steadyT0 = qpc_ms();
        const double t0 = qpc_ms();
        bool offloadIon = false;
        if (o.adaptive_policy) {
            const double svc = vk->last_proxy_service_ms();
            const bool wasSingle = vk->dynamic_single_submit_active();
            const double gpuEst = wasSingle ? vk->last_real_draw_gpu_ms() : (0.20 + vk->last_ion_lift_gpu_ms());
            const auto dec = (svc > 0.0)
                ? contPolicy.observe(svc, gpuEst, o.single_submit)
                : contPolicy.current(o.single_submit);
            vk->set_dynamic_single_submit(dec.use_single_submit);
            offloadIon = dec.offload_ion_lift;
            if (offloadIon) ++adaptiveOffloadFrames;
        }
        if (ionConfigured && !offloadIon) {
            vk->arm_ion_slot(i % 3, 1.0f / f.white, 0.0f, 1.0f, 1.0f, false);
        }
        vk->capture(srcRing[size_t(i % 3)].Get(), 0, 0, nullptr, {});
        // Vary version every 2nd frame (~30-45 NPU corrections/s realistic upload cadence!)
        const uint64_t ver = uint64_t(10 + (i / 2));
        vk->render(f, guideF16.data(), editF16.data(), ver);
        vk->hold([]() {}, 3u);
        vk->present(wakeEv, [&](const void*) { ++pickedCount; }, {}, nullptr, false);
        if (o.depth == 1) {
            vk->drain();
        }
        const double dt = qpc_ms() - t0;
        if (i >= o.warmup) {
            frameWallMs.push_back(dt);
            const double psvc = vk->last_proxy_service_ms();
            if (psvc > 0.0) proxySvcMs.push_back(psvc);
            if (ionConfigured) {
                const double il = vk->last_ion_lift_gpu_ms();
                if (il > 0.0) ionGpuMs.push_back(il);
            }
        }
    }
    vk->drain();
    steadyT1 = qpc_ms();

    std::vector<double> pMs, fMs, rMs, tMs, uMs, sMs, qWaitMs;
    const size_t startRow = std::min(size_t(o.warmup), dstats.dxTiming.size());
    const bool isSingle = vk->dynamic_single_submit_active();
    for (size_t i = startRow; i < dstats.dxTiming.size(); ++i) {
        const auto& row = dstats.dxTiming[i];
        pMs.push_back(row[0]);
        fMs.push_back(row[1]);
        rMs.push_back(row[2]);
        const double tot = isSingle ? row[3] : (row[0] + row[3]);
        tMs.push_back(tot);
        uMs.push_back(row[4]);
        sMs.push_back(row[5]);
    }
    const double wallSec = std::max(1e-6, (steadyT1 - steadyT0) / 1000.0);
    const double effFps = double(o.iters) / wallSec;

    Json out = {
        {"name", o.name},
        {"scene", o.scene},
        {"hdr", o.hdr},
        {"depth", o.depth},
        {"lane", o.lane},
        {"single_submit_cfg", o.single_submit},
        {"dyn_single_active", isSingle},
        {"compact_gmem_cfg", o.compact_gmem},
        {"high_prio_req", o.high_prio},
        {"high_prio_active", vk->high_priority_active()},
        {"global_prio_supported", caps.global_priority_supported},
        {"ion_lift_active", ionConfigured},
        {"flow_steps_active", vk->flow_steps_gpu_active()},
        {"hud_guard", o.hud_guard},
        {"run_flow", o.run_flow},
        {"iters", o.iters},
        {"pace_ms", o.pace_ms},
        {"late_frames", lateFrames},
        {"wall_sec", wallSec},
        {"fps", effFps},
        {"wgc_imports", dstats.imports},
        {"sem_skipped", dstats.semSkipped},
        {"proxy_early", dstats.proxyEarly},
        {"proxy_piggybacked", dstats.proxyPiggybacked},
        {"picked_count", pickedCount},
        {"wall_frame_p50_ms", pct(frameWallMs, 0.50)},
        {"wall_frame_p95_ms", pct(frameWallMs, 0.95)},
        {"wall_frame_mean_ms", mean_of(frameWallMs)},
        {"proxy_svc_p50_ms", pct(proxySvcMs, 0.50)},
        {"proxy_svc_p95_ms", pct(proxySvcMs, 0.95)},
        {"proxy_gpu_p50_ms", pct(pMs, 0.50)},
        {"ion_gpu_p50_ms", pct(ionGpuMs, 0.50)},
        {"flow_gpu_p50_ms", pct(fMs, 0.50)},
        {"recon_gpu_p50_ms", pct(rMs, 0.50)},
        {"recon_gpu_p95_ms", pct(rMs, 0.95)},
        {"total_gpu_p50_ms", pct(tMs, 0.50)},
        {"total_gpu_p95_ms", pct(tMs, 0.95)},
        {"step_gpu_p50_ms", pct(dstats.flowStepGpuMs, 0.50)},
        {"upload_cpu_p50_ms", pct(uMs, 0.50)},
        {"submit_cpu_p50_ms", pct(sMs, 0.50)},
        {"adaptive_policy", o.adaptive_policy},
        {"adaptive_offload_frames", adaptiveOffloadFrames},
        {"adaptive_tier_end", int(contPolicy.tier())},
        {"adaptive_frames_t0", contPolicy.stats().frames_tier0},
        {"adaptive_frames_t1", contPolicy.stats().frames_tier1},
        {"adaptive_frames_t2", contPolicy.stats().frames_tier2},
        {"adaptive_up", contPolicy.stats().transitions_up},
        {"adaptive_down", contPolicy.stats().transitions_down},
        {"adaptive_peak_wait_ewma_ms", contPolicy.stats().peak_wait_ewma_ms},
    };
    if (paceTimer) CloseHandle(paceTimer);
    CloseHandle(wakeEv);
    vk.reset();
    DestroyWindow(hwnd);
    std::cout << out.dump() << "\n";
    return 0;
} catch (const std::exception& ex) {
    std::cerr << "FATAL: " << ex.what() << "\n";
    return 1;
}
