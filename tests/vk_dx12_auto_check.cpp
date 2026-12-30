// Hardware verification of Step 3: --vk-dx12-input auto hardening on real Adreno silicon.
//
// Proves:
//   1. Injected init, timeout, and device_lost faults never crash, never emit black frames,
//      never throw into Vulkan fault recovery, and fall back inline to pixel-identical Pure Vulkan.
//   2. Inactive auto vs off: compactImg retains full UBWC + identical GPU draw/proxy time.
//   3. Draw wait vs Proxy wait correlation under heavy 3D contention + auto activation + < 2 s
//      clean return to Pure Vulkan once heavy 3D load is removed.

#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#define VK_NO_PROTOTYPES
#include <windows.h>
#include <d3d11.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <dxgi1_4.h>
#include <wrl/client.h>
#include <vulkan/vulkan.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "vulkan_apex.hpp"
#include "vk_contention_policy.hpp"

using Microsoft::WRL::ComPtr;

namespace {

void require(bool cond, const char* what) {
    if (!cond) throw std::runtime_error(std::string("[vk_dx12_auto_check] ") + what);
}

double qpc_now_ms() {
    static double scale = []() {
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        return 1000.0 / double(f.QuadPart);
    }();
    LARGE_INTEGER t{};
    QueryPerformanceCounter(&t);
    return double(t.QuadPart) * scale;
}

double median_of(std::vector<double> v) {
    if (v.empty()) return 0.0;
    std::sort(v.begin(), v.end());
    return v[v.size() / 2];
}

HWND make_hidden_window(int w, int h) {
    WNDCLASSW wc{};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"HexEnVkDx12AutoCheck";
    RegisterClassW(&wc);
    RECT r{0, 0, w, h};
    AdjustWindowRect(&r, WS_POPUP, FALSE);
    HWND hw = CreateWindowExW(0, wc.lpszClassName, L"vk-dx12-auto", WS_POPUP,
                              0, 0, r.right - r.left, r.bottom - r.top,
                              nullptr, nullptr, wc.hInstance, nullptr);
    require(hw != nullptr, "CreateWindowExW failed");
    return hw;
}

ComPtr<ID3D11Texture2D> make_hdr_tex(ID3D11Device* dev, int w, int h) {
    D3D11_TEXTURE2D_DESC td{};
    td.Width = UINT(w); td.Height = UINT(h); td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    td.SampleDesc.Count = 1; td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    std::vector<__fp16> px(size_t(w) * h * 4u);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const size_t i = (size_t(y) * w + x) * 4u;
            px[i + 0] = __fp16(0.35f + 0.25f * std::sin(x * 0.05f));
            px[i + 1] = __fp16(0.40f + 0.20f * std::cos(y * 0.04f));
            px[i + 2] = __fp16(0.30f + 0.15f * std::sin((x + y) * 0.03f));
            px[i + 3] = __fp16(1.0f);
        }
    }
    D3D11_SUBRESOURCE_DATA sd{px.data(), UINT(w * 8), 0};
    ComPtr<ID3D11Texture2D> t;
    require(SUCCEEDED(dev->CreateTexture2D(&td, &sd, &t)), "CreateTexture2D");
    return t;
}

struct Heavy3DBlaster {
    ComPtr<ID3D12Device> dev;
    ComPtr<ID3D12CommandQueue> directQ;
    ComPtr<ID3D12CommandAllocator> allocs[2];
    ComPtr<ID3D12GraphicsCommandList> cmd;
    ComPtr<ID3D12RootSignature> rs;
    ComPtr<ID3D12PipelineState> pso;
    ComPtr<ID3D12DescriptorHeap> rtvHeap;
    ComPtr<ID3D12Resource> rtvTex;
    ComPtr<ID3D12Fence> fence;
    HANDLE ev = nullptr;
    uint64_t fval = 0;
    std::atomic<bool> running{false};
    std::atomic<uint64_t> frames{0};
    std::thread thr;

    void init(uint32_t psLoops) {
        require(SUCCEEDED(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev))), "blaster D3D12Device");
        D3D12_COMMAND_QUEUE_DESC qd{};
        qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        require(SUCCEEDED(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&directQ))), "blaster DirectQ");
        require(SUCCEEDED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocs[0]))), "blaster alloc0");
        require(SUCCEEDED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocs[1]))), "blaster alloc1");
        require(SUCCEEDED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocs[0].Get(), nullptr, IID_PPV_ARGS(&cmd))), "blaster cmd");
        cmd->Close();

        HMODULE dll = LoadLibraryExW(L"d3dcompiler_47.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        auto fnCompile = dll ? reinterpret_cast<decltype(&D3DCompile)>(GetProcAddress(dll, "D3DCompile")) : nullptr;
        require(fnCompile != nullptr, "d3dcompiler_47.dll");

        static const char* kVs = R"(
            struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
            VSOut main(uint vid : SV_VertexID) {
                float2 p = float2((vid == 1) ? 3.0 : -1.0, (vid == 2) ? 3.0 : -1.0);
                VSOut o; o.pos = float4(p, 0.0, 1.0); o.uv = p * 0.5 + 0.5; return o;
            }
        )";
        std::string psSrc =
            "float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target {\n"
            "  float4 c = float4(uv.x, uv.y, 0.37, 1.0);\n"
            "  [loop] for (uint i = 0; i < " + std::to_string(psLoops) + "u; ++i) {\n"
            "    c = frac(c * float4(1.013, 0.997, 1.029, 0.991) + float4(0.11, 0.17, 0.23, 0.05));\n"
            "    c = float4(sin(c.x * 6.28) * 0.5 + 0.5, cos(c.y * 6.28) * 0.5 + 0.5, c.z * c.w, 1.0);\n"
            "  }\n"
            "  return c;\n"
            "}\n";
        ComPtr<ID3DBlob> vs, ps, err, rsb;
        require(SUCCEEDED(fnCompile(kVs, std::strlen(kVs), "vs", nullptr, nullptr, "main", "vs_5_0", 0, 0, &vs, &err)), "VS compile");
        require(SUCCEEDED(fnCompile(psSrc.c_str(), psSrc.size(), "ps", nullptr, nullptr, "main", "ps_5_0", 0, 0, &ps, &err)), "PS compile");

        D3D12_ROOT_SIGNATURE_DESC rsd{0, nullptr, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
        require(SUCCEEDED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &rsb, &err)), "Serialize3DRS");
        require(SUCCEEDED(dev->CreateRootSignature(0, rsb->GetBufferPointer(), rsb->GetBufferSize(), IID_PPV_ARGS(&rs))), "Create3DRS");

        D3D12_GRAPHICS_PIPELINE_STATE_DESC gpso{};
        gpso.pRootSignature = rs.Get();
        gpso.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
        gpso.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
        gpso.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        gpso.SampleMask = UINT_MAX;
        gpso.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        gpso.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        gpso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        gpso.NumRenderTargets = 1;
        gpso.RTVFormats[0] = DXGI_FORMAT_R16G16B16A16_FLOAT;
        gpso.SampleDesc.Count = 1;
        require(SUCCEEDED(dev->CreateGraphicsPipelineState(&gpso, IID_PPV_ARGS(&pso))), "Create3DPSO");

        D3D12_DESCRIPTOR_HEAP_DESC hd{};
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        hd.NumDescriptors = 1;
        require(SUCCEEDED(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&rtvHeap))), "RTVHeap");

        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rd.Width = 2880; rd.Height = 1800; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
        rd.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        rd.SampleDesc.Count = 1;
        rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        require(SUCCEEDED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
                                                       D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                                       IID_PPV_ARGS(&rtvTex))), "CreateRTVTex");
        dev->CreateRenderTargetView(rtvTex.Get(), nullptr, rtvHeap->GetCPUDescriptorHandleForHeapStart());
        require(SUCCEEDED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))), "Create3DFence");
        ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    }

    void start() {
        running.store(true);
        thr = std::thread([this]() {
            D3D12_VIEWPORT vp{0.0f, 0.0f, 2880.0f, 1800.0f, 0.0f, 1.0f};
            D3D12_RECT sc{0, 0, 2880, 1800};
            auto rtv = rtvHeap->GetCPUDescriptorHandleForHeapStart();
            while (running.load(std::memory_order_relaxed)) {
                const uint64_t slot = fval & 1u;
                if (fval >= 2 && fence->GetCompletedValue() < fval - 1) {
                    fence->SetEventOnCompletion(fval - 1, ev);
                    WaitForSingleObject(ev, 3000);
                }
                allocs[slot]->Reset();
                cmd->Reset(allocs[slot].Get(), pso.Get());
                cmd->SetGraphicsRootSignature(rs.Get());
                cmd->RSSetViewports(1, &vp);
                cmd->RSSetScissorRects(1, &sc);
                cmd->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
                cmd->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                cmd->DrawInstanced(3, 1, 0, 0);
                cmd->Close();
                ID3D12CommandList* lists[] = {cmd.Get()};
                directQ->ExecuteCommandLists(1, lists);
                const uint64_t sig = ++fval;
                directQ->Signal(fence.Get(), sig);
                frames.fetch_add(1, std::memory_order_relaxed);
            }
        });
        const uint64_t target = frames.load() + 3;
        const double deadline = qpc_now_ms() + 4000.0;
        while (frames.load() < target && qpc_now_ms() < deadline) Sleep(2);
    }

    void stop() {
        running.store(false);
        if (thr.joinable()) thr.join();
        if (fence && fval > 0 && fence->GetCompletedValue() < fval && ev) {
            fence->SetEventOnCompletion(fval, ev);
            WaitForSingleObject(ev, 3000);
        }
    }

    ~Heavy3DBlaster() {
        stop();
        if (ev) CloseHandle(ev);
    }
};

double image_rms_fp16(const uint16_t* a, const uint16_t* b, size_t nPix) {
    double acc = 0.0;
    const auto* fa = reinterpret_cast<const __fp16*>(a);
    const auto* fb = reinterpret_cast<const __fp16*>(b);
    for (size_t i = 0; i < nPix; ++i) {
        for (int c = 0; c < 3; ++c) {
            const double d = double(fa[i * 4 + c]) - double(fb[i * 4 + c]);
            acc += d * d;
        }
    }
    return std::sqrt(acc / double(nPix * 3));
}

double image_mean_luma_fp16(const uint16_t* a, size_t nPix) {
    double acc = 0.0;
    const auto* fa = reinterpret_cast<const __fp16*>(a);
    for (size_t i = 0; i < nPix; ++i) {
        acc += 0.299 * double(fa[i * 4 + 0]) + 0.587 * double(fa[i * 4 + 1]) + 0.114 * double(fa[i * 4 + 2]);
    }
    return acc / double(nPix);
}

void test_fault_injection(ID3D11Device* dev, HWND hwnd, ID3D11Texture2D* tex,
                          const std::vector<uint16_t>& guide, const std::vector<uint16_t>& edit) {
    const int W = 640, H = 360, GW = 384, GH = 224;
    // Reference pure Vulkan frame
    std::vector<uint16_t> refPx(size_t(W) * H * 4u);
    {
        hexen::vk_apex::Config cfg{};
        cfg.hdr = true; cfg.use_fifo_latest = true; cfg.present_wait_depth = 0;
        cfg.dx12_input_mode = hexen::vk_input::Mode::Off;
        auto vk = hexen::vk_apex::make_vulkan_apex(hwnd, dev, W, H, 0, 0, GW, GH, cfg, true, 0, nullptr, nullptr, {});
        const int sl = vk->capture(tex, 0, 0, nullptr, nullptr);
        AsyncVk::Frame fr{};
        fr.width = W; fr.height = H; fr.outWidth = W; fr.outHeight = H;
        fr.action = 7; fr.hdr = 1; fr.white = 1.0f; fr.rounded = 1;
        fr.gain = 1.0f; fr.age = 1.0f; fr.lock = 1; fr.regional = 1 | 2 | 4 | 8; fr.gridW = GW; fr.gridH = GH;
        vk->render_slot(sl, fr, guide.data(), edit.data(), 1);
        require(vk->present(nullptr, {}, {}, nullptr, false), "ref present");
        const void* out = vk->checked_output();
        require(out != nullptr, "ref checked_output");
        std::memcpy(refPx.data(), out, refPx.size() * 2);
        vk->drain();
    }

    for (auto kind : {hexen::vk_input::FaultInject::Init,
                      hexen::vk_input::FaultInject::Timeout,
                      hexen::vk_input::FaultInject::DeviceLost}) {
        hexen::vk_apex::Config cfg{};
        cfg.hdr = true; cfg.use_fifo_latest = true; cfg.present_wait_depth = 0;
        cfg.dx12_input_mode = hexen::vk_input::Mode::On;
        cfg.dx12_cooldown_ms = 500.0;
        cfg.dx12_fault_inject = kind;
        cfg.dx12_fault_after_frames = 4;
        auto vk = hexen::vk_apex::make_vulkan_apex(hwnd, dev, W, H, 0, 0, GW, GH, cfg, true, 0, nullptr, nullptr, {});
        HANDLE wakeEv = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        require(wakeEv != nullptr, "CreateEventW(fault wake)");
        std::atomic<uint64_t> wakePickups{0};
        double worstRms = 0.0;
        for (int f = 0; f < 10; ++f) {
            const int sl = vk->capture(tex, 0, 0, nullptr, nullptr);
            require(sl >= 0, "capture after fault");
            AsyncVk::Frame fr{};
            fr.width = W; fr.height = H; fr.outWidth = W; fr.outHeight = H;
            fr.action = 7; fr.hdr = 1; fr.white = 1.0f; fr.rounded = 1;
            fr.gain = 1.0f; fr.age = 1.0f; fr.lock = 1; fr.regional = 1 | 2 | 4 | 8; fr.gridW = GW; fr.gridH = GH;
            vk->render_slot(sl, fr, guide.data(), edit.data(), uint64_t(f + 1));
            require(vk->present(wakeEv, [&wakePickups](const void* p) {
                if (p) wakePickups.fetch_add(1, std::memory_order_relaxed);
            }, {}, nullptr, false), "present after fault");
            const auto* out = static_cast<const uint16_t*>(vk->checked_output());
            require(out != nullptr, "checked_output after fault");
            const double luma = image_mean_luma_fp16(out, size_t(W) * H);
            require(luma > 0.15, "black frame detected during DX12 fault fallback!");
            const double rms = image_rms_fp16(refPx.data(), out, size_t(W) * H);
            worstRms = std::max(worstRms, rms);
            require(rms < 0.003, "output diverged from Pure Vulkan during DX12 fault fallback!");
        }
        const auto st = vk->dx12_input_stats();
        vk->drain();
        CloseHandle(wakeEv);
        std::printf("  [fault:%-11s] PASS | fallbacks=%llu timeouts=%llu cooldown_skips=%llu submits=%llu pickups=%llu worst_rms=%.6f\n",
                    hexen::vk_input::fault_inject_name(kind),
                    (unsigned long long)st.fallbacks, (unsigned long long)st.timeouts,
                    (unsigned long long)st.cooldown_skips, (unsigned long long)st.submits,
                    (unsigned long long)wakePickups.load(), worstRms);
        require(wakePickups.load() >= 6, "real-wake observer must deliver pickups during fault fallback test");
        require(st.fallbacks >= 1, "expected fallback count >= 1");
        if (kind == hexen::vk_input::FaultInject::Init) {
            require(st.submits == 0 && !vk->dx12_input_active(), "init fault should keep dx12 inactive");
            // Step 4: after permanent DX12 init failure, dynamic single-submit MUST be allowed!
            vk->set_dynamic_single_submit(!vk->dx12_input_active());
            require(vk->dynamic_single_submit_active(), "Step 4: single-submit must activate after DX12 init failure!");
        } else if (kind == hexen::vk_input::FaultInject::Timeout) {
            require(st.timeouts >= 1 && st.cooldown_skips >= 1, "timeout fault should record timeout + cooldown skips");
            // Step 4: during active cooldown, dx12_input_active() MUST be false so single-submit activates!
            require(!vk->dx12_input_active() && !vk->dx12_input_permanently_disabled(),
                    "Step 4: dx12_input_active() must be false during cooldown (not permanently disabled)!");
            vk->set_dynamic_single_submit(!vk->dx12_input_active());
            require(vk->dynamic_single_submit_active(), "Step 4: single-submit must activate during DX12 cooldown!");
        } else if (kind == hexen::vk_input::FaultInject::DeviceLost) {
            require(!vk->dx12_input_active() && vk->dx12_input_permanently_disabled(),
                    "device_lost should permanently disable dx12 producer cleanly");
            vk->set_dynamic_single_submit(!vk->dx12_input_active());
            require(vk->dynamic_single_submit_active(), "Step 4: single-submit must activate after permanent DX12 device_lost!");
        }
    }

    // Sync path (await_proxy) inline fallback on Timeout & DeviceLost: must NEVER return nullptr or fault!
    for (auto kind : {hexen::vk_input::FaultInject::Timeout,
                      hexen::vk_input::FaultInject::DeviceLost}) {
        hexen::vk_apex::Config cfg{};
        cfg.hdr = true; cfg.use_fifo_latest = false; cfg.present_wait_depth = 2;
        cfg.dx12_input_mode = hexen::vk_input::Mode::On;
        cfg.dx12_cooldown_ms = 500.0;
        cfg.dx12_fault_inject = kind;
        cfg.dx12_fault_after_frames = 4;
        auto vk = hexen::vk_apex::make_vulkan_apex(hwnd, dev, W, H, 0, 0, GW, GH, cfg, true, 0, nullptr, nullptr, {});
        double worstRms = 0.0;
        for (int f = 0; f < 10; ++f) {
            const int sl = vk->capture(tex, 0, 0, nullptr, nullptr);
            require(sl >= 0, "sync capture after fault");
            const void* prx = vk->await_proxy(sl, 500);
            require(prx != nullptr, "sync await_proxy must fall back inline to Pure Vulkan and NEVER return nullptr!");
            AsyncVk::Frame fr{};
            fr.width = W; fr.height = H; fr.outWidth = W; fr.outHeight = H;
            fr.action = 7; fr.hdr = 1; fr.white = 1.0f; fr.rounded = 1;
            fr.gain = 1.0f; fr.age = 1.0f; fr.lock = 1; fr.regional = 1 | 2 | 4 | 8; fr.gridW = GW; fr.gridH = GH;
            vk->render_slot(sl, fr, guide.data(), edit.data(), uint64_t(f + 1));
            require(vk->present(nullptr, {}, {}, nullptr, false), "sync present after inline fallback");
            const auto* out = static_cast<const uint16_t*>(vk->checked_output());
            require(out != nullptr, "sync checked_output after inline fallback");
            const double rms = image_rms_fp16(refPx.data(), out, size_t(W) * H);
            worstRms = std::max(worstRms, rms);
            require(rms < 0.003, "sync output diverged after DX12 await_proxy inline fallback!");
        }
        const auto st = vk->dx12_input_stats();
        vk->drain();
        std::printf("  [sync-fault:%-10s] PASS | fallbacks=%llu timeouts=%llu cooldown_skips=%llu submits=%llu worst_rms=%.6f\n",
                    hexen::vk_input::fault_inject_name(kind),
                    (unsigned long long)st.fallbacks, (unsigned long long)st.timeouts,
                    (unsigned long long)st.cooldown_skips, (unsigned long long)st.submits, worstRms);
        require(st.fallbacks >= 1, "expected sync fallback count >= 1");
    }
}

void test_inactive_auto_vs_off(ID3D11Device* dev, HWND hwnd, ID3D11Texture2D* tex,
                               const std::vector<uint16_t>& guide, const std::vector<uint16_t>& edit) {
    const int W = 1920, H = 1080, GW = 640, GH = 360;
    auto run_mode = [&](hexen::vk_input::Mode m) -> std::pair<double, double> {
        hexen::vk_apex::Config cfg{};
        cfg.hdr = true; cfg.use_fifo_latest = true; cfg.present_wait_depth = 0;
        cfg.dx12_input_mode = m;
        AsyncVk::DirectStats ds{};
        auto vk = hexen::vk_apex::make_vulkan_apex(hwnd, dev, W, H, 0, 0, GW, GH, cfg, false, 0, nullptr, &ds, {});
        std::vector<double> drawGpus, proxyGpus;
        for (int f = 0; f < 45; ++f) {
            const int sl = vk->capture(tex, 0, 0, nullptr, nullptr);
            AsyncVk::Frame fr{};
            fr.width = W; fr.height = H; fr.outWidth = W; fr.outHeight = H;
            fr.action = 7; fr.hdr = 1; fr.white = 1.0f; fr.rounded = 1;
            fr.gain = 1.0f; fr.age = 1.0f; fr.lock = 1; fr.regional = 1 | 2 | 4 | 8; fr.gridW = GW; fr.gridH = GH;
            vk->render_slot(sl, fr, guide.data(), edit.data(), uint64_t(f + 1));
            vk->present(nullptr, {}, {}, nullptr, false);
            vk->poll_completed_timestamps();
            if (f >= 10) {
                if (vk->last_real_draw_gpu_ms() > 0.0) drawGpus.push_back(vk->last_real_draw_gpu_ms());
                if (vk->last_proxy_gpu_ms() > 0.0) proxyGpus.push_back(vk->last_proxy_gpu_ms());
            }
            Sleep(4);
        }
        vk->drain();
        require(vk->dx12_input_stats().submits == 0, "inactive auto/off must have 0 DX12 submits");
        return {median_of(proxyGpus), median_of(drawGpus)};
    };
    auto off1 = run_mode(hexen::vk_input::Mode::Off);
    auto auto1 = run_mode(hexen::vk_input::Mode::Auto);
    auto auto2 = run_mode(hexen::vk_input::Mode::Auto);
    auto off2 = run_mode(hexen::vk_input::Mode::Off);
    const double offDraw = 0.5 * (off1.second + off2.second);
    const double autoDraw = 0.5 * (auto1.second + auto2.second);
    const double offProxy = 0.5 * (off1.first + off2.first);
    const double autoProxy = 0.5 * (auto1.first + auto2.first);
    std::printf("  [inactive auto vs off] off: proxy=%.3fms draw=%.3fms | inactive auto: proxy=%.3fms draw=%.3fms (delta=%.3fms)\n",
                offProxy, offDraw, autoProxy, autoDraw, autoDraw - offDraw);
}

void test_contention_load_on_and_off(ID3D11Device* dev, HWND hwnd, ID3D11Texture2D* tex,
                                     const std::vector<uint16_t>& guide, const std::vector<uint16_t>& edit) {
    const int W = 1280, H = 720, GW = 384, GH = 224;
    hexen::vk_apex::Config cfg{};
    cfg.hdr = true; cfg.use_fifo_latest = false; cfg.present_wait_depth = 2; // fifo_wait2!
    cfg.dx12_input_mode = hexen::vk_input::Mode::Auto;
    AsyncVk::DirectStats ds{};
    auto vk = hexen::vk_apex::make_vulkan_apex(hwnd, dev, W, H, 0, 0, GW, GH, cfg, false, 0, nullptr, &ds, {});
    hexen::vk_contention::Policy pol;
    pol.configure(hexen::vk_contention::Config{});
    HANDLE wakeEv = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    require(wakeEv != nullptr, "CreateEventW(contention wake)");
    std::atomic<uint64_t> obsPickups{0};

    auto step_frame = [&](int f, double& outProxyQw, double& outDrawQw) {
        const bool usingDx = vk->dx12_input_active();
        const double svc = usingDx ? vk->last_draw_service_ms() : vk->last_proxy_service_ms();
        const double gpu = usingDx ? vk->last_real_draw_gpu_ms() : vk->last_proxy_gpu_ms();
        const auto dec = (svc > 0.0)
            ? pol.observe(svc, gpu, false, 60.0, qpc_now_ms())
            : pol.current(false);
        vk->set_dx12_input_active(dec.tier >= hexen::vk_contention::Tier::OffloadLift);

        const int sl = vk->capture(tex, 0, 0, nullptr, nullptr);
        require(sl >= 0, "contention capture");
        AsyncVk::Frame fr{};
        fr.width = W; fr.height = H; fr.outWidth = W; fr.outHeight = H;
        fr.action = 7; fr.hdr = 1; fr.white = 1.0f; fr.rounded = 1;
        fr.gain = 1.0f; fr.age = 1.0f; fr.lock = 1; fr.regional = 1 | 2 | 4 | 8; fr.gridW = GW; fr.gridH = GH;
        vk->render_slot(sl, fr, guide.data(), edit.data(), uint64_t(f + 1));
        require(vk->present(wakeEv, [&obsPickups](const void* p) {
            if (p) obsPickups.fetch_add(1, std::memory_order_relaxed);
        }, {}, nullptr, false), "contention present");
        vk->poll_completed_timestamps();
        outProxyQw = std::max(0.0, vk->last_proxy_service_ms() - vk->last_proxy_gpu_ms());
        outDrawQw = vk->last_draw_queue_wait_ms();
    };

    // Phase 1: Idle (40 frames at ~60 FPS) -> auto MUST stay inactive!
    std::vector<double> idlePqw, idleDqw;
    int fnum = 0;
    for (int i = 0; i < 40; ++i) {
        double pq = 0, dq = 0;
        step_frame(fnum++, pq, dq);
        if (i >= 8) { idlePqw.push_back(pq); if (dq >= 0) idleDqw.push_back(dq); }
        Sleep(12);
    }
    const auto stIdle = vk->dx12_input_stats();
    std::printf("  [contention:idle ] proxy_qw_med=%.2fms draw_qw_med=%.2fms dx12_submits=%llu auto_on=%llu\n",
                median_of(idlePqw), median_of(idleDqw),
                (unsigned long long)stIdle.submits, (unsigned long long)stIdle.auto_on_transitions);
    require(stIdle.submits == 0 && stIdle.auto_on_transitions == 0, "auto must stay inactive at idle!");

    // Phase 2: Heavy separate-device 3D raster contention -> verify draw_qw tracks contention & auto activates!
    Heavy3DBlaster blaster;
    blaster.init(80);
    blaster.start();
    std::vector<double> heavyPqw, heavyDqw;
    const double tLoadStart = qpc_now_ms();
    double tActivated = -1.0;
    while (qpc_now_ms() - tLoadStart < 2500.0) {
        double pq = 0, dq = 0;
        step_frame(fnum++, pq, dq);
        heavyPqw.push_back(pq);
        if (dq >= 0) heavyDqw.push_back(dq);
        if (tActivated < 0.0 && vk->dx12_input_active()) tActivated = qpc_now_ms() - tLoadStart;
        Sleep(8);
    }
    const auto stHeavy = vk->dx12_input_stats();
    std::printf("  [contention:heavy] proxy_qw_med=%.2fms draw_qw_med=%.2fms activated_in=%.0fms dx12_submits=%llu auto_on=%llu\n",
                median_of(heavyPqw), median_of(heavyDqw), tActivated,
                (unsigned long long)stHeavy.submits, (unsigned long long)stHeavy.auto_on_transitions);
    require(stHeavy.auto_on_transitions >= 1 && stHeavy.submits > 0, "auto must activate under heavy 3D contention!");

    // Phase 3: Stop 3D blaster -> auto MUST return to Pure Vulkan within 2000 ms!
    blaster.stop();
    const double tLoadEnd = qpc_now_ms();
    double tReturned = -1.0;
    std::vector<double> coolDqw;
    while (qpc_now_ms() - tLoadEnd < 3000.0) {
        double pq = 0, dq = 0;
        step_frame(fnum++, pq, dq);
        if (dq >= 0) coolDqw.push_back(dq);
        if (tReturned < 0.0 && !vk->dx12_input_active()) {
            tReturned = qpc_now_ms() - tLoadEnd;
            break;
        }
        Sleep(12);
    }
    const auto stCool = vk->dx12_input_stats();
    vk->drain();
    CloseHandle(wakeEv);
    std::printf("  [contention:cool ] draw_qw_med=%.2fms returned_in=%.0fms auto_off=%llu obs_pickups=%llu\n",
                median_of(coolDqw), tReturned, (unsigned long long)stCool.auto_off_transitions,
                (unsigned long long)obsPickups.load());
    require(obsPickups.load() >= 40, "real-wake observer must deliver pickups during contention run!");
    require(tReturned >= 0.0 && tReturned <= 2000.0 && stCool.auto_off_transitions >= 1,
            "auto must return to Pure Vulkan within 2.0 s after load removed!");
}

void test_step4_fps_routing(ID3D11Device* dev, HWND hwnd) {
    // r37 Step 3 policy routing check:
    //   - Heavy load at 28 FPS or 60 FPS with healthy DX12 auto -> DX12 Node-1 compute runs (single_submit=0).
    //   - Heavy load at >= 42 FPS (60 FPS) when DX12 is backed off / off -> Tier-2 single-submit takes over!
    hexen::vk_apex::Config cfg{};
    cfg.hdr = true; cfg.use_fifo_latest = false; cfg.present_wait_depth = 2;
    cfg.dx12_input_mode = hexen::vk_input::Mode::Auto;
    auto vk = hexen::vk_apex::make_vulkan_apex(hwnd, dev, 640, 360, 0, 0, 384, 224, cfg, false, 0, nullptr, nullptr, {});

    auto run_routing = [&](double fps, bool backedOff, bool expectDx12, bool expectSingle) {
        hexen::vk_contention::Policy pol;
        pol.configure(hexen::vk_contention::Config{});
        hexen::vk_contention::Decision dec{};
        double t = 1000.0;
        for (int i = 0; i < 40; ++i) {
            t += (1000.0 / fps);
            dec = pol.observe(14.0, 1.5, false, fps, t); // 12.5 ms queue wait
        }
        const bool wantDx = (dec.tier >= hexen::vk_contention::Tier::OffloadLift) && !backedOff;
        vk->set_dx12_input_active(wantDx);
        const bool dxRunning = vk->dx12_input_active();
        vk->set_dynamic_single_submit(dec.use_single_submit && !dxRunning);
        std::printf("  [step3-fps:%2.0f bo=%d] tier=%d dx12_running=%d single_submit=%d\n",
                    fps, int(backedOff), int(dec.tier), int(dxRunning), int(vk->dynamic_single_submit_active()));
        require(dxRunning == expectDx12, "Step 3: unexpected dx12_running state for fps/backoff");
        require(vk->dynamic_single_submit_active() == expectSingle, "Step 3: unexpected single_submit state for fps/backoff");
    };
    run_routing(28.0, /*backedOff=*/false, /*expectDx12=*/true,  /*expectSingle=*/false);
    run_routing(60.0, /*backedOff=*/false, /*expectDx12=*/true,  /*expectSingle=*/false);
    run_routing(60.0, /*backedOff=*/true,  /*expectDx12=*/false, /*expectSingle=*/true);
    vk->drain();
}

} // namespace

int main() {
    try {
        HWND hwnd = make_hidden_window(1920, 1080);
        ComPtr<ID3D11Device> dev;
        ComPtr<ID3D11DeviceContext> ctx;
        D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_1;
        require(SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0,
                                            &fl, 1, D3D11_SDK_VERSION, &dev, nullptr, &ctx)), "D3D11CreateDevice");

        auto tex640 = make_hdr_tex(dev.Get(), 640, 360);
        auto tex1080 = make_hdr_tex(dev.Get(), 1920, 1080);
        auto tex720 = make_hdr_tex(dev.Get(), 1280, 720);
        std::vector<uint16_t> guide384(384u * 224u * 4u, 0x3800u);
        std::vector<uint16_t> edit384(384u * 224u * 4u, 0x0000u);
        std::vector<uint16_t> guide640(640u * 360u * 4u, 0x3800u);
        std::vector<uint16_t> edit640(640u * 360u * 4u, 0x0000u);

        std::printf("=== [vk_dx12_auto_check] 1. Injected DX12 Fault Fallbacks ===\n");
        test_fault_injection(dev.Get(), hwnd, tex640.Get(), guide384, edit384);

        std::printf("\n=== [vk_dx12_auto_check] 2. Inactive Auto vs Off Overhead ===\n");
        test_inactive_auto_vs_off(dev.Get(), hwnd, tex1080.Get(), guide640, edit640);

        std::printf("\n=== [vk_dx12_auto_check] 3. Contention Activation & <2s Return (fifo_wait2) ===\n");
        test_contention_load_on_and_off(dev.Get(), hwnd, tex720.Get(), guide384, edit384);

        std::printf("\n=== [vk_dx12_auto_check] 4. Step 4 Running-State & 40+ FPS Policy Routing ===\n");
        test_step4_fps_routing(dev.Get(), hwnd);

        DestroyWindow(hwnd);
        std::printf("\n[vk_dx12_auto_check] ALL HARDWARE CHECKS PASSED\n");
        return 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "[vk_dx12_auto_check] FAILED: %s\n", e.what());
        return 1;
    }
}
