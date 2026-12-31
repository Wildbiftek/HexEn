// Hardware & parity verification of DX12 inline HLSL GPU short-step matcher (native/dx12_flow_steps.hpp).
// Verifies bit-exact parity against hexen::flow_steps::CpuShortStepMatcher across:
//   1. Uniform pan (dx=+12, dy=-4)
//   2. Fast large pan (dx=+28, dy=+14)
//   3. Brightness jump (+20% exposure -> ExecuteIndirect BrightnessAdjust!)
//   4. Reversal & still scene
//   5. 12-frame ring cycling + GPU execution time measurement on Adreno X2-90!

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
#include "flow_steps.hpp"
#include "dx12_hybrid.hpp"

namespace {

void hr_ok(HRESULT hr, const char* msg) {
    if (FAILED(hr)) {
        char buf[128];
        std::snprintf(buf, sizeof(buf), "%s failed (0x%08lX)", msg, (unsigned long)hr);
        throw std::runtime_error(buf);
    }
}

void make_textured_scene(int w, int h, int shift_x, int shift_y, float gain,
                         std::vector<float>& out_rgb, std::vector<__fp16>& out_rgba16f) {
    out_rgb.resize(size_t(w) * size_t(h) * 3u);
    out_rgba16f.resize(size_t(w) * size_t(h) * 4u);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const float sx = float(x - shift_x);
            const float sy = float(y - shift_y);
            const float v0 = 0.45f + 0.25f * std::sin(sx * 0.11f + sy * 0.04f)
                           + 0.15f * std::cos(sy * 0.17f - sx * 0.03f)
                           + 0.10f * std::sin((sx + sy) * 0.29f);
            const float r = std::clamp(v0 * gain, 0.02f, 0.98f);
            const float g = std::clamp((v0 * 0.92f + 0.05f * std::sin(sx * 0.23f)) * gain, 0.02f, 0.98f);
            const float b = std::clamp((v0 * 0.85f + 0.05f * std::cos(sy * 0.21f)) * gain, 0.02f, 0.98f);
            const size_t i3 = (size_t(y) * size_t(w) + size_t(x)) * 3u;
            const size_t i4 = (size_t(y) * size_t(w) + size_t(x)) * 4u;
            const __fp16 rh = __fp16(r), gh = __fp16(g), bh = __fp16(b);
            out_rgb[i3 + 0] = float(rh);
            out_rgb[i3 + 1] = float(gh);
            out_rgb[i3 + 2] = float(bh);
            out_rgba16f[i4 + 0] = rh;
            out_rgba16f[i4 + 1] = gh;
            out_rgba16f[i4 + 2] = bh;
            out_rgba16f[i4 + 3] = __fp16(1.0f);
        }
    }
}

} // namespace

int main() try {
    constexpr uint32_t W = 640, H = 360;
    ComPtr<ID3D12Device> dev;
    hr_ok(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev)), "D3D12CreateDevice");

    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ComPtr<ID3D12CommandQueue> queue;
    hr_ok(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue)), "CreateCommandQueue");

    UINT64 freq = 0;
    hr_ok(queue->GetTimestampFrequency(&freq), "GetTimestampFrequency");

    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> cmd;
    hr_ok(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc)), "CreateCommandAllocator");
    hr_ok(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(&cmd)), "CreateCommandList");
    hr_ok(cmd->Close(), "Close");

    ComPtr<ID3D12Fence> fence;
    hr_ok(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)), "CreateFence");
    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    uint64_t fval = 0;

    // 1 compact RGBA16F texture + upload buffer + tile readback buffer + timestamp query heap
    D3D12_HEAP_PROPERTIES defHp{}; defHp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_HEAP_PROPERTIES upHp{}; upHp.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_HEAP_PROPERTIES rbHp{}; rbHp.Type = D3D12_HEAP_TYPE_READBACK;

    D3D12_RESOURCE_DESC td{};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width = W; td.Height = H;
    td.DepthOrArraySize = td.MipLevels = td.SampleDesc.Count = 1;
    td.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    ComPtr<ID3D12Resource> compactTex;
    hr_ok(dev->CreateCommittedResource(&defHp, D3D12_HEAP_FLAG_NONE, &td,
                                       D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&compactTex)), "compactTex");

    const UINT upPitch = (W * 8u + 255u) & ~255u;
    D3D12_RESOURCE_DESC ubd{};
    ubd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    ubd.Width = UINT64(upPitch) * H;
    ubd.Height = ubd.DepthOrArraySize = ubd.MipLevels = ubd.SampleDesc.Count = 1;
    ubd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ComPtr<ID3D12Resource> upBuf;
    hr_ok(dev->CreateCommittedResource(&upHp, D3D12_HEAP_FLAG_NONE, &ubd,
                                       D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&upBuf)), "upBuf");
    BYTE* upPtr = nullptr;
    D3D12_RANGE none{0, 0};
    hr_ok(upBuf->Map(0, &none, reinterpret_cast<void**>(&upPtr)), "upBuf Map");

    dx12_flow_steps::Engine gpuSteps;
    gpuSteps.init(dev.Get(), W, H);
    ID3D12Resource* cTexs[3] = {compactTex.Get(), compactTex.Get(), compactTex.Get()};
    gpuSteps.register_compact_srvs(cTexs, 3);

    const uint32_t nTiles = gpuSteps.tile_count();
    D3D12_RESOURCE_DESC rbd = ubd;
    rbd.Width = std::max<UINT64>(256u, UINT64(nTiles) * 4u);
    ComPtr<ID3D12Resource> rbBuf, tsBuf;
    hr_ok(dev->CreateCommittedResource(&rbHp, D3D12_HEAP_FLAG_NONE, &rbd,
                                       D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&rbBuf)), "rbBuf");
    rbd.Width = 256u;
    hr_ok(dev->CreateCommittedResource(&rbHp, D3D12_HEAP_FLAG_NONE, &rbd,
                                       D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&tsBuf)), "tsBuf");
    const uint32_t* rbPtr = nullptr;
    const UINT64* tsPtr = nullptr;
    hr_ok(rbBuf->Map(0, nullptr, reinterpret_cast<void**>(const_cast<uint32_t**>(&rbPtr))), "rbBuf Map");
    hr_ok(tsBuf->Map(0, nullptr, reinterpret_cast<void**>(const_cast<UINT64**>(&tsPtr))), "tsBuf Map");

    D3D12_QUERY_HEAP_DESC qhd{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, 2, 0};
    ComPtr<ID3D12QueryHeap> qh;
    hr_ok(dev->CreateQueryHeap(&qhd, IID_PPV_ARGS(&qh)), "CreateQueryHeap");

    hexen::flow_steps::CpuShortStepMatcher cpuMatcher;
    hexen::flow_steps::StepResult cpuPrevStep;
    bool cpuHasLast = false;

    struct Case { int sx; int sy; float gain; const char* name; };
    const Case cases[] = {
        {0, 0, 1.00f, "init"},
        {12, -4, 1.00f, "pan_12_-4"},
        {40, 10, 1.00f, "fast_28_14"},
        {40, 10, 1.22f, "bright_still"},
        {50, 10, 1.00f, "bright_pan_10_0"},
        {38, 14, 1.00f, "reverse_-12_4"},
        {38, 14, 1.00f, "still"},
        {46, 14, 1.00f, "ring_7"},
        {54, 14, 1.00f, "ring_8"},
        {62, 14, 1.00f, "ring_9"},
        {70, 14, 1.00f, "ring_10"},
        {78, 14, 1.00f, "ring_11"},
    };

    std::vector<float> curRgb;
    std::vector<__fp16> curRgba, prevRgba;
    std::vector<double> gpuMs;
    uint64_t totalTiles = 0, exactMatches = 0, maxDxErr = 0, maxDyErr = 0;

    for (size_t ci = 0; ci < sizeof(cases) / sizeof(cases[0]); ++ci) {
        const auto& tc = cases[ci];
        make_textured_scene(int(W), int(H), tc.sx, tc.sy, tc.gain, curRgb, curRgba);
        for (uint32_t y = 0; y < H; ++y) {
            std::memcpy(upPtr + size_t(y) * size_t(upPitch),
                        curRgba.data() + size_t(y) * size_t(W) * 4u, size_t(W) * 8u);
        }

        hr_ok(alloc->Reset(), "alloc Reset");
        hr_ok(cmd->Reset(alloc.Get(), nullptr), "cmd Reset");

        D3D12_RESOURCE_BARRIER toCopy{};
        toCopy.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        toCopy.Transition = {compactTex.Get(), 0, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST};
        cmd->ResourceBarrier(1, &toCopy);
        D3D12_TEXTURE_COPY_LOCATION srcLoc{}, dstLoc{};
        srcLoc.pResource = upBuf.Get();
        srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        srcLoc.PlacedFootprint = {0, {DXGI_FORMAT_R16G16B16A16_FLOAT, W, H, 1, upPitch}};
        dstLoc.pResource = compactTex.Get();
        dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        cmd->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);
        D3D12_RESOURCE_BARRIER toSrv{};
        toSrv.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        toSrv.Transition = {compactTex.Get(), 0, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
        cmd->ResourceBarrier(1, &toSrv);

        cmd->EndQuery(qh.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0);
        const auto rec = gpuSteps.record(cmd.Get(), 0, 0);
        cmd->EndQuery(qh.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 1);
        cmd->ResolveQueryData(qh.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, 2, tsBuf.Get(), 0);
        if (rec.produced_step) {
            gpuSteps.record_readback_copy(cmd.Get(), rec.step_slot, rbBuf.Get());
        }

        D3D12_RESOURCE_BARRIER toCom{};
        toCom.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        toCom.Transition = {compactTex.Get(), 0, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON};
        cmd->ResourceBarrier(1, &toCom);

        hr_ok(cmd->Close(), "cmd Close");
        ID3D12CommandList* lists[] = {cmd.Get()};
        queue->ExecuteCommandLists(1, lists);
        hr_ok(queue->Signal(fence.Get(), ++fval), "Signal");
        hr_ok(fence->SetEventOnCompletion(fval, ev), "SetEvent");
        if (WaitForSingleObject(ev, 5000) != WAIT_OBJECT_0) throw std::runtime_error("GPU timeout");

        const double ms = double(tsPtr[1] - tsPtr[0]) * 1000.0 / double(freq);
        if (rec.produced_step) gpuMs.push_back(ms);

        if (ci > 0) {
            if (!rec.produced_step) throw std::runtime_error("Expected produced_step=true after frame 0");
            hexen::flow_steps::LumaPyramid prevPyr, curPyr;
            prevPyr.build_from_rgba16f(prevRgba.data(), size_t(W) * 8u, int(W), int(H));
            curPyr.build_from_rgba16f(curRgba.data(), size_t(W) * 8u, int(W), int(H));
            hexen::flow_steps::StepResult cpuStep;
            cpuMatcher.compute(prevPyr, curPyr, cpuHasLast ? &cpuPrevStep : nullptr, cpuStep);
            if (cpuStep.tiles.size() != nTiles) throw std::runtime_error("Tile count mismatch");

            uint32_t caseExact = 0, caseMism = 0;
            for (uint32_t ti = 0; ti < nTiles; ++ti) {
                const uint32_t gp = rbPtr[ti];
                const auto gt = hexen::flow_steps::unpack_tile(gp);
                const auto ct = hexen::flow_steps::unpack_tile(cpuStep.tiles[ti]);
                const bool same = (gp == cpuStep.tiles[ti]);
                if (same) ++caseExact;
                else {
                    ++caseMism;
                    maxDxErr = std::max<uint64_t>(maxDxErr, uint64_t(std::abs(int(gt.dx) - int(ct.dx))));
                    maxDyErr = std::max<uint64_t>(maxDyErr, uint64_t(std::abs(int(gt.dy) - int(ct.dy))));
                }
            }
            totalTiles += nTiles;
            exactMatches += caseExact;
            std::printf("  [case %2zu %-16s] gpu=%.3fms exact=%u/%u mism=%u bright=%d\n",
                        ci, tc.name, ms, caseExact, nTiles, caseMism, int(cpuStep.brightness_compensated));
            cpuPrevStep = std::move(cpuStep);
            cpuHasLast = true;
        }
        prevRgba = curRgba;
    }

    CloseHandle(ev);
    std::sort(gpuMs.begin(), gpuMs.end());
    const double medMs = gpuMs[gpuMs.size() / 2];
    const double exactPct = 100.0 * double(exactMatches) / double(std::max<uint64_t>(1, totalTiles));
    std::printf("[dx12_inline_step_check] exact=%llu/%llu (%.3f%%) maxDxErr=%llu maxDyErr=%llu gpu_med=%.3fms\n",
                (unsigned long long)exactMatches, (unsigned long long)totalTiles,
                exactPct, (unsigned long long)maxDxErr, (unsigned long long)maxDyErr, medMs);
    if (exactMatches != totalTiles) {
        throw std::runtime_error("DX12 inline step parity below 100% vs CpuShortStepMatcher");
    }

    // --- Test 1b: Odd pyramid / non-multiple-of-4 tile grid (320x180 -> 160x90 -> 80x45, r0=23) + bright jump ---
    {
        constexpr uint32_t OW = 320, OH = 180;
        D3D12_RESOURCE_DESC otd = td; otd.Width = OW; otd.Height = OH;
        ComPtr<ID3D12Resource> oTex;
        hr_ok(dev->CreateCommittedResource(&defHp, D3D12_HEAP_FLAG_NONE, &otd,
                                           D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&oTex)), "oTex");
        const UINT oPitch = (OW * 8u + 255u) & ~255u;
        D3D12_RESOURCE_DESC oub = ubd; oub.Width = UINT64(oPitch) * OH;
        ComPtr<ID3D12Resource> oUp;
        hr_ok(dev->CreateCommittedResource(&upHp, D3D12_HEAP_FLAG_NONE, &oub,
                                           D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&oUp)), "oUp");
        BYTE* oUpPtr = nullptr;
        hr_ok(oUp->Map(0, &none, reinterpret_cast<void**>(&oUpPtr)), "oUp Map");
        dx12_flow_steps::Engine oEng;
        oEng.init(dev.Get(), OW, OH);
        ID3D12Resource* oTexs[3] = {oTex.Get(), oTex.Get(), oTex.Get()};
        oEng.register_compact_srvs(oTexs, 3);
        const uint32_t oTiles = oEng.tile_count();
        D3D12_RESOURCE_DESC orb = rbd; orb.Width = std::max<UINT64>(256u, UINT64(oTiles) * 4u);
        ComPtr<ID3D12Resource> oRb;
        hr_ok(dev->CreateCommittedResource(&rbHp, D3D12_HEAP_FLAG_NONE, &orb,
                                           D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&oRb)), "oRb");
        const uint32_t* oRbPtr = nullptr;
        hr_ok(oRb->Map(0, nullptr, reinterpret_cast<void**>(const_cast<uint32_t**>(&oRbPtr))), "oRb Map");
        HANDLE oEv = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        hexen::flow_steps::CpuShortStepMatcher oCpu;
        hexen::flow_steps::StepResult oPrev;
        bool oHasLast = false;
        std::vector<float> oRgb;
        std::vector<__fp16> oCur, oPrevRgba;
        const Case oCases[] = {{0,0,1.0f}, {10,-6,1.0f}, {26,8,1.25f}, {26,8,0.80f}};
        uint64_t oExact = 0, oTot = 0;
        for (size_t ci = 0; ci < 4; ++ci) {
            make_textured_scene(int(OW), int(OH), oCases[ci].sx, oCases[ci].sy, oCases[ci].gain, oRgb, oCur);
            for (uint32_t y = 0; y < OH; ++y)
                std::memcpy(oUpPtr + size_t(y) * oPitch, oCur.data() + size_t(y) * OW * 4u, size_t(OW) * 8u);
            hr_ok(alloc->Reset(), "oAlloc"); hr_ok(cmd->Reset(alloc.Get(), nullptr), "oCmd");
            D3D12_RESOURCE_BARRIER b0{D3D12_RESOURCE_BARRIER_TYPE_TRANSITION}; b0.Transition = {oTex.Get(), 0, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST};
            cmd->ResourceBarrier(1, &b0);
            D3D12_TEXTURE_COPY_LOCATION sl{oUp.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
            sl.PlacedFootprint = {0, {DXGI_FORMAT_R16G16B16A16_FLOAT, OW, OH, 1, oPitch}};
            D3D12_TEXTURE_COPY_LOCATION dl{oTex.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
            cmd->CopyTextureRegion(&dl, 0, 0, 0, &sl, nullptr);
            D3D12_RESOURCE_BARRIER b1{D3D12_RESOURCE_BARRIER_TYPE_TRANSITION}; b1.Transition = {oTex.Get(), 0, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
            cmd->ResourceBarrier(1, &b1);
            auto rec = oEng.record(cmd.Get(), 0, 0);
            if (rec.produced_step) oEng.record_readback_copy(cmd.Get(), rec.step_slot, oRb.Get());
            D3D12_RESOURCE_BARRIER b2{D3D12_RESOURCE_BARRIER_TYPE_TRANSITION}; b2.Transition = {oTex.Get(), 0, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON};
            cmd->ResourceBarrier(1, &b2);
            hr_ok(cmd->Close(), "oClose");
            ID3D12CommandList* ls[] = {cmd.Get()};
            queue->ExecuteCommandLists(1, ls);
            hr_ok(queue->Signal(fence.Get(), ++fval), "oSig");
            hr_ok(fence->SetEventOnCompletion(fval, oEv), "oEv");
            if (WaitForSingleObject(oEv, 5000) != WAIT_OBJECT_0) throw std::runtime_error("oTimeout");
            if (ci > 0) {
                hexen::flow_steps::LumaPyramid p0, p1;
                p0.build_from_rgba16f(oPrevRgba.data(), size_t(OW) * 8u, int(OW), int(OH));
                p1.build_from_rgba16f(oCur.data(), size_t(OW) * 8u, int(OW), int(OH));
                hexen::flow_steps::StepResult cs;
                oCpu.compute(p0, p1, oHasLast ? &oPrev : nullptr, cs);
                for (uint32_t ti = 0; ti < oTiles; ++ti) if (oRbPtr[ti] == cs.tiles[ti]) ++oExact;
                oTot += oTiles;
                oPrev = std::move(cs); oHasLast = true;
            }
            oPrevRgba = oCur;
        }
        CloseHandle(oEv);
        std::printf("[dx12_inline_step_check] odd-dim 320x180 parity=%llu/%llu (%.3f%%)\n",
                    (unsigned long long)oExact, (unsigned long long)oTot, 100.0 * double(oExact) / double(oTot));
        if (oExact != oTot) throw std::runtime_error("320x180 odd-dim DX12 inline step parity mismatch!");
    }

    // --- Test 2: Full end-to-end Dx12Hybrid + enable_inline_flow_steps() + csFlowCatchup + flow readback ---
    {
        constexpr int FW = 1280, FH = 720, GW = 640, GH = 360;
        ComPtr<ID3D11Device> d11;
        ComPtr<ID3D11DeviceContext> ctx11;
        ComPtr<ID3D12CommandQueue> directQ;
        Dx12Hybrid::create_capture(d11, ctx11, directQ);
        ComPtr<IDXGIDevice> dxgiDev;
        ComPtr<IDXGIAdapter> adapter;
        hr_ok(d11.As(&dxgiDev), "e2e dxgi");
        hr_ok(dxgiDev->GetAdapter(&adapter), "e2e adapter");

        auto compile_live = [](const char* entry, const char* prof, bool is_cs, bool is_cu) {
            std::vector<D3D_SHADER_MACRO> defs;
            defs.push_back({"HEXEN_LIVE", "1"});
            if (is_cs) defs.push_back({"HEXEN_COMPUTE_PROXY", "1"});
            if (is_cu) defs.push_back({"HEXEN_FLOW_CATCHUP", "1"});
            defs.push_back({nullptr, nullptr});
            ComPtr<ID3DBlob> code, err;
            HRESULT hr = D3DCompile(hexen::gpu::shaders, sizeof(hexen::gpu::shaders) - 1, nullptr,
                                    defs.data(), nullptr, entry, prof,
                                    D3DCOMPILE_IEEE_STRICTNESS | D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &err);
            if (FAILED(hr)) {
                throw std::runtime_error(err ? static_cast<const char*>(err->GetBufferPointer()) : "compile_live failed");
            }
            return code;
        };
        auto vs = compile_live("vs", "vs_5_0", false, false);
        auto ps = compile_live("ps", "ps_5_0", false, false);
        auto cs = compile_live("csProxy", "cs_5_0", true, false);
        auto flowCs = compile_live("csFlow", "cs_5_0", true, false);
        auto flowCuCs = compile_live("csFlowCatchup", "cs_5_0", true, true);

        Dx12Hybrid hyb(adapter.Get(), d11.Get(), ctx11.Get(), UINT(FW), UINT(FH),
                       vs.Get(), ps.Get(), directQ.Get(),
                       false, false, cs.Get(), nullptr, nullptr,
                       0, 0, UINT(GW), UINT(GH), DXGI_FORMAT_R16G16B16A16_FLOAT, nullptr,
                       false, true, false, false, nullptr, cs.Get(), nullptr, nullptr,
                       false, false, false, false, flowCs.Get(), flowCuCs.Get());
        hyb.split_proxy = true;
        hyb.enable_inline_flow_steps();
        hyb.enable_draw_timers();
        hyb.eval_flow_readback = true;
        auto rt = hyb.create_offscreen_rt();

        // Build two 1280x720 HDR frames shifted by (+24, 0) px => (+12, 0) cells on 640x360 grid
        // (strictly OUTSIDE +-4 base search, so ONLY csFlowCatchup can recover dx=+12!).
        std::vector<float> tmpRgb;
        std::vector<__fp16> img0, img1, guide0, edit0(size_t(GW) * size_t(GH) * 4u, __fp16(0.0f));
        make_textured_scene(FW, FH, 0, 0, 1.0f, tmpRgb, img0);
        make_textured_scene(FW, FH, 24, 0, 1.0f, tmpRgb, img1);
        make_textured_scene(GW, GH, 0, 0, 1.0f, tmpRgb, guide0);
        for (size_t i = 0; i < size_t(GW) * size_t(GH); ++i) edit0[i * 4 + 3] = __fp16(1.0f);

        auto make_tex11 = [&](const std::vector<__fp16>& data) {
            D3D11_TEXTURE2D_DESC d{};
            d.Width = FW; d.Height = FH; d.MipLevels = 1; d.ArraySize = 1;
            d.Format = DXGI_FORMAT_R16G16B16A16_FLOAT; d.SampleDesc.Count = 1;
            d.Usage = D3D11_USAGE_DEFAULT; d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            D3D11_SUBRESOURCE_DATA s{data.data(), UINT(FW * 8), 0};
            ComPtr<ID3D11Texture2D> t;
            hr_ok(d11->CreateTexture2D(&d, &s, &t), "CreateTexture2D e2e");
            return t;
        };
        auto tex0 = make_tex11(img0);
        auto tex1 = make_tex11(img1);

        struct S { int width, height, out_width, out_height, action, hdr; float white; int rounded; } st{FW, FH, FW, FH, 7, 1, 1.0f, 1};
        struct P { float x, y, gain, age; int cx, cy, lock, regional; } po{0.0f, 0.0f, 1.0f, 1.0f, 0, 0, 1, 5};
        HANDLE ev2 = CreateEventW(nullptr, FALSE, FALSE, nullptr);

        // Frame 0 (tex0 -> builds prev pyramid & perceptual guide0)
        // Use perceptual proxy from frame 0 as guide so HDR percept() matches!
        std::vector<__fp16> guidePercept(size_t(GW) * size_t(GH) * 4u);
        for (int f = 0; f < 4; ++f) {
            ID3D11Texture2D* src = (f == 0) ? tex0.Get() : tex1.Get();
            Dx12Hybrid::Lease lease;
            while (!hyb.begin(src, 0, 0, &lease)) Sleep(1);
            hyb.render(nullptr, st, po, false, false, nullptr, nullptr, /*proxy_only=*/true);
            if (f == 0) {
                // Wait for frame 0 proxy so we can copy its exact perceptual proxy into guidePercept
                while (!hyb.motion_ready(hyb.ring[hyb.pending])) Sleep(1);
                const BYTE* mp = hyb.ring[hyb.pending].mapped;
                for (int y = 0; y < GH; ++y) {
                    std::memcpy(guidePercept.data() + size_t(y) * size_t(GW) * 4u,
                                mp + size_t(y) * size_t(hyb.compact_pitch), size_t(GW) * 8u);
                }
            }
            const uint64_t rbSeq = (f == 1) ? 777u : 0u;
            if (rbSeq) hyb.arm_flow_readback_next_draw(rbSeq);
            hyb.render(nullptr, st, po, true, true, edit0.data(), guidePercept.data(),
                       false, nullptr, uint64_t(f + 1), 0, 0, nullptr, -1, 0, rt.Get(),
                       /*catchup_steps=*/(f == 1) ? 1 : 0);
            if (hyb.retired() < hyb.serial) {
                hyb.completed->SetEventOnCompletion(hyb.serial, ev2);
                WaitForSingleObject(ev2, 3000);
            }
            if (rbSeq) {
                const auto rb = hyb.poll_flow_readback(rbSeq);
                if (!rb.valid || !rb.rgba16f) throw std::runtime_error("e2e flow readback missing");
                int dx12Hits = 0;
                const int nF = rb.flow_w * rb.flow_h;
                for (int k = 0; k < nF; ++k) {
                    const float fx = float(reinterpret_cast<const __fp16*>(rb.rgba16f)[k * 4 + 0]);
                    const float fy = float(reinterpret_cast<const __fp16*>(rb.rgba16f)[k * 4 + 1]);
                    if (std::fabs(fx - 12.0f) <= 1.5f && std::fabs(fy) <= 1.5f) ++dx12Hits;
                }
                std::printf("[dx12_inline_step_check] e2e catchup dx=+12 recovery: %d/%d tiles (inlineDraws=%llu)\n",
                            dx12Hits, nF, (unsigned long long)hyb.inline_step_draws);
                if (dx12Hits < nF / 2) {
                    throw std::runtime_error("csFlowCatchup failed to recover +12 cell shift outside +-4 window!");
                }
            }
            lease.release();
        }
        hyb.harvest_draw_timers();
        CloseHandle(ev2);
        const auto dsum = hyb.draw_timers->summarize();
        std::printf("[dx12_inline_step_check] e2e timers (Node-0 Direct): step_p50=%.3fms flow_p50=%.3fms recon_p50=%.3fms total_p50=%.3fms inlineDraws=%llu\n",
                    dsum.step_ms_p50, dsum.flow_ms_p50, dsum.recon_ms_p50, dsum.gpu_start_to_end_p50_ms,
                    (unsigned long long)hyb.inline_step_draws);
        if (!(hyb.inline_step_draws >= 3 && dsum.step_ms_p50 == 0.0 && dsum.flow_ms_p50 > 0.0 && dsum.recon_ms_p50 > 0.0)) {
            throw std::runtime_error("Expected Node-1 compute inline steps (0.0ms Node-0 step) + positive flow/recon timers");
        }

        // --- Test 3: 4-step chaining (+32 cells = 4 x +8 cells!) + Direct Step-Guided Flow speedup & accuracy ---
        hyb.invalidate_grids();
        std::vector<ComPtr<ID3D11Texture2D>> chainTexs;
        for (int s = 0; s < 5; ++s) {
            std::vector<__fp16> imgS;
            make_textured_scene(FW, FH, s * 16, 0, 1.0f, tmpRgb, imgS); // +16 src px = +8 grid cells per step!
            chainTexs.push_back(make_tex11(imgS));
        }
        std::vector<__fp16> guideChain0(size_t(GW) * size_t(GH) * 4u);
        HANDLE ev3 = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        for (int mode = 0; mode < 2; ++mode) {
            hyb.invalidate_grids();
            hyb.flow_step_guided = (mode == 1);
            hyb.draw_timers->flow_ms_samples.clear();
            hyb.draw_timers->flow_write_idx = 0;
            for (int f = 0; f < 5; ++f) {
                Dx12Hybrid::Lease lease;
                while (!hyb.begin(chainTexs[size_t(f)].Get(), 0, 0, &lease)) Sleep(1);
                hyb.render(nullptr, st, po, false, false, nullptr, nullptr, /*proxy_only=*/true);
                if (f == 0) {
                    while (!hyb.motion_ready(hyb.ring[hyb.pending])) Sleep(1);
                    const BYTE* mp = hyb.ring[hyb.pending].mapped;
                    for (int y = 0; y < GH; ++y)
                        std::memcpy(guideChain0.data() + size_t(y) * size_t(GW) * 4u,
                                    mp + size_t(y) * size_t(hyb.compact_pitch), size_t(GW) * 8u);
                }
                const uint64_t rbSeq = (f == 4) ? uint64_t(880 + mode) : 0u;
                if (rbSeq) hyb.arm_flow_readback_next_draw(rbSeq);
                hyb.render(nullptr, st, po, true, true, edit0.data(), guideChain0.data(),
                           false, nullptr, uint64_t(100 + mode * 10 + f), 0, 0, nullptr, -1, 0, rt.Get(),
                           /*catchup_steps=*/(f == 4) ? 4 : f);
                if (hyb.retired() < hyb.serial) {
                    hyb.completed->SetEventOnCompletion(hyb.serial, ev3);
                    WaitForSingleObject(ev3, 3000);
                }
                if (rbSeq) {
                    const auto rb = hyb.poll_flow_readback(rbSeq);
                    if (!rb.valid || !rb.rgba16f) throw std::runtime_error("4-step flow readback missing");
                    int dx32Hits = 0;
                    const int nF = rb.flow_w * rb.flow_h;
                    for (int k = 0; k < nF; ++k) {
                        const float fx = float(reinterpret_cast<const __fp16*>(rb.rgba16f)[k * 4 + 0]);
                        const float fy = float(reinterpret_cast<const __fp16*>(rb.rgba16f)[k * 4 + 1]);
                        if (std::fabs(fx - 32.0f) <= 2.0f && std::fabs(fy) <= 2.0f) ++dx32Hits;
                    }
                    hyb.harvest_draw_timers();
                    const auto ts = hyb.draw_timers->summarize();
                    std::printf("[dx12_inline_step_check] 4-step dx=+32 (step_guided=%d): %d/%d tiles | flow_p50=%.3fms\n",
                                mode, dx32Hits, nF, ts.flow_ms_p50);
                    if (dx32Hits < nF / 2) {
                        throw std::runtime_error("4-step csFlowCatchup failed to recover +32 cell shift!");
                    }
                }
                lease.release();
            }
        }
        CloseHandle(ev3);
    }

    std::printf("[dx12_inline_step_check] ALL DX12 INLINE GPU SHORT-STEP PARITY & E2E CHECKS PASSED\n");
    return 0;
} catch (const std::exception& e) {
    std::fprintf(stderr, "FATAL: %s\n", e.what());
    return 1;
}
