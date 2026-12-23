#define NOMINMAX
#include <windows.h>
#include <d3d11_4.h>
#include <d3d12.h>
#include <d3d11on12.h>
#include <d3dcompiler.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <vector>
#include <string>
#include <stdexcept>
#include <cstdio>
#include <cstdint>
#include <cstring>
using Microsoft::WRL::ComPtr;
#include "late_view.hpp"
#include "starvation_fixture.hpp"
#include "gpu_readback.hpp"
#include "hybrid_shader.hpp"
#define HEXEN_DX12_REPLAY
#include "dx12_hybrid.hpp"
#include <algorithm>
#include <cmath>
#include <sstream>
struct Settings {
    int width, height, out_width, out_height, action, hdr;
    float white;
    int rounded;
};
struct Pose {
    float x, y, gain, age;
    int cx, cy, lock, regional;
};
int replay(bool direct, std::vector<BYTE>& expected, bool isolate=false, bool compute=false, bool alternate=false,bool resolve=false,bool pack=false,bool final_shader=false,bool switch_draw=false,bool uma_proxy=false,bool grid_ring=false,bool host_grid=false,bool discard=false) {
    auto check = Dx12Hybrid::check;
    ComPtr<ID3D11Device> d;
    ComPtr<ID3D11DeviceContext> ctx;
    ComPtr<ID3D12CommandQueue> queue;
    if (direct) Dx12Hybrid::create_capture(d,ctx,queue);
    else check(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &d,
                            nullptr, &ctx),
          "device11");
    ComPtr<IDXGIDevice> dx;
    check(d.As(&dx), "dxgi");
    ComPtr<IDXGIAdapter> a;
    check(dx->GetAdapter(&a), "adapter");
    ComPtr<IDXGIFactory2> factory;
    check(a->GetParent(IID_PPV_ARGS(&factory)), "factory");
    const bool compact_g2_only = uma_proxy && !alternate;
    auto compile = [uma_proxy, compact_g2_only](const char *entry, const char *profile) {
        std::vector<D3D_SHADER_MACRO> defs;
        defs.push_back({"HEXEN_LIVE", "1"});
        defs.push_back({"HEXEN_REPLAY_WARP", "1"});
        if (profile[0] == 'c') defs.push_back({"HEXEN_COMPUTE_PROXY", "1"});
        if (profile[0] == 'c' && uma_proxy) defs.push_back({"HEXEN_UMA_PROXY", "1"});
        if (profile[0] == 'c' && compact_g2_only) defs.push_back({"HEXEN_COMPACT_G2_ONLY", "1"});
        defs.push_back({nullptr, nullptr});
        ComPtr<ID3DBlob> code, err;
        Dx12Hybrid::check(
            D3DCompile(hexen::gpu::shaders, sizeof(hexen::gpu::shaders) - 1, nullptr, defs.data(), nullptr, entry,
                       profile, D3DCOMPILE_IEEE_STRICTNESS | D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &err),
            "shader");
        return code;
    };
    auto vs = compile("vs", "vs_5_0"), ps = compile("ps", "ps_5_0");
    constexpr int w = 801, h = 511;
    Dx12QueueTrace::Rows rows;
    hexen::SubmissionWindow::Stats scheduling;
    auto cs=compute?compile("csProxy","cs_5_0"):ComPtr<ID3DBlob>{};
    auto finish=resolve?compile("csResolve","cs_5_0"):ComPtr<ID3DBlob>{};
    auto final_ps=final_shader?compile("psFinal","ps_5_0"):ComPtr<ID3DBlob>{};
    hexen::ProxyRouter::Stats balance;
    Dx12Hybrid gpu(a.Get(), d.Get(), ctx.Get(), w, h, vs.Get(), ps.Get(),queue.Get(),false,isolate,cs.Get(),
                   alternate?&balance:nullptr,finish.Get(),320,192,384,224,Dx12Hybrid::kGridFmt,final_ps.Get(),
                   uma_proxy,grid_ring,host_grid,discard);
    if (grid_ring && !gpu.grid_ring) return 30;
    if (host_grid) std::printf("  host_grid_fallback=%d\n", int(gpu.host_grid_fallback));
    gpu.pack_graphics=pack;
    hexen::FinalDrawPolicy::Stats final_draw;
    if (final_shader) gpu.final_stats=&final_draw;
    gpu.adaptive_final=switch_draw;
    if (direct && (gpu.queue.Get()!=queue.Get())!=isolate) return 13;
    if (!resolve) gpu.schedule=std::make_unique<Dx12Hybrid::Schedule>(gpu,direct ? hexen::SubmissionWindow::Rush :
                                                       hexen::SubmissionWindow::Pace,scheduling);
    gpu.trace=std::make_unique<Dx12QueueTrace>();
    gpu.trace->init(gpu,d.Get(),rows,!compute);
    if (bool(gpu.ring[0].base)==direct) return 8;
    DXGI_SWAP_CHAIN_DESC1 sd{};
    sd.Width = w;
    sd.Height = h;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.Format = gpu.fmt;
    sd.SampleDesc.Count = 1;
    sd.BufferCount = 3;
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    sd.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
    ComPtr<IDXGISwapChain1> chain;
    check(factory->CreateSwapChainForComposition(gpu.queue.Get(), &sd, nullptr, &chain), "chain");
    std::vector<__fp16> input(w * h * 4);
    for (int i = 0; i < w * h; ++i) {
        input[i * 4] = float(i % 1023) / 256 - .2f;
        input[i * 4 + 1] = float(i % 255) / 255;
        input[i * 4 + 2] = .125f;
        input[i * 4 + 3] = 1;
    }
    D3D11_TEXTURE2D_DESC desc{w, h, 1, 1, gpu.fmt, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE,
                              0, 0};
    D3D11_SUBRESOURCE_DATA data{input.data(), w * 8, 0};
    ComPtr<ID3D11Texture2D> source;
    check(d->CreateTexture2D(&desc, &data, &source), "source");
    std::vector<__fp16> zero(384 * 224 * 4);
    auto mask=zero;
    for (int y=0; y<224; ++y) for(int x=0; x<384; ++x)
        mask[(y*384+x)*4+3]=x>=113 && (x<180 || x>=190) ? 1 : 0;
    // Couple the real proxy estimator to the HDR sampler. Keep a separate
    // fixed fractional displacement to exercise the padded direct crop too.
    hexen::replay::Bridge estimator;
    auto a0=fixture::frame(0),a1=fixture::frame(2,0,0,-2),a2=fixture::frame(4,0,0,-4);
    auto step=estimator.predict({a0,1,0},{a1,1,33},{a2,1,66},110);
    if (!step.valid) return 18;
    auto measured=zero;
    for(size_t i=0;i<estimator.mask.size();i++) measured[i*4+3]=estimator.mask[i];
    using namespace hexen::camera;
    ResidualWindow motion;
    motion.start(1, 0);
    motion.add(1, 10000, 25, 12);
    motion.add(1, 17000, 6, -4);
    auto late = motion.resolve({1, 24000, true}, {1, 10000, .001f, .001f, true}, 26000);
    if (!late.active)
        return 6;
    Rotation rotation(View::fit(w, h, w, h, 90), late.yaw, late.pitch);
    if (direct) {
        Dx12Hybrid::Lease cancelled;
        try {
            gpu.begin(source.Get(),1,0,&cancelled);
            return 9;
        } catch (const std::runtime_error&) {}
        gpu.split_proxy=true;
        if (alternate) gpu.router.state=hexen::ProxyRouter::State::Trial;
        if (!gpu.begin(source.Get(),0,0,&cancelled)) return 10;
        gpu.render(nullptr,Settings{w,h,w,h,0,1,1,1},Pose{},false,false,nullptr,nullptr,true);
        // Simulate an early return before reconstruction. The next write to
        // the same surface must be ordered after the submitted proxy.
    }
    ComPtr<ID3D11Texture2D> border;
    desc.Width+=16;
    desc.Height+=12;
    check(d->CreateTexture2D(&desc,nullptr,&border),"padded source");
    D3D11_BOX crop{7,5,0,7+w,5+h,1};
    size_t offset=0;
    auto compare=[&](const BYTE* bytes,size_t size) {
        if (!direct) expected.insert(expected.end(),bytes,bytes+size);
        else if (offset+size>expected.size() || std::memcmp(bytes,expected.data()+offset,size))
            throw std::runtime_error("Direct and copied pixels differ");
        offset+=size;
    };
    const int count=resolve ? 22 : direct && !compute ? 37 : 25;
    for (int t = 0; t < count; ++t) {
        if (gpu.schedule) gpu.schedule->admit(gpu);
        const bool passthrough=t>=25;
        if (passthrough) gpu.work=t<29 ? Dx12Hybrid::Work::Blit :
                                   t<33 ? Dx12Hybrid::Work::Draw : Dx12Hybrid::Work::Proxy;
        // Exercise changing the schedule every frame, even on an idle GPU.
        gpu.split_proxy = compute || (!passthrough && t%2==int(direct));
        if (alternate) gpu.router.state=(t%2) ? hexen::ProxyRouter::State::Compute :
                                               hexen::ProxyRouter::State::Graphics;
        input[4 * t] = float(t) / 16;
        bool padded= t%2;
        auto texture=padded?border.Get():source.Get();
        ctx->UpdateSubresource(texture, 0, padded?&crop:nullptr, input.data(), w * 8, 0);
        Dx12Hybrid::Lease lease;
        if (!gpu.begin(texture, padded?7:0, padded?5:0,&lease))
            return 2;
        int i = gpu.pending;
        // Independently force PSO transitions on adjacent draws. The policy's
        // cadence and timeout transitions are covered by frame_pipeline.cpp.
        if (switch_draw) gpu.use_final=t%2;
        if (alternate && gpu.ring[i].async_proxy!=bool(t%2)) return 16;
        if (gpu.proxy_fence(i)!=(gpu.ring[i].async_proxy?gpu.proxy_done.Get():gpu.completed.Get())) return 17;
        Settings params{w, h, w, h, 0, 1, 1, 1};
        int phase = passthrough ? 0 : t % 12;
        if (gpu.split_proxy)
            gpu.render(nullptr, params, Pose{}, false, false, nullptr, nullptr, true);
        auto pose = t == 24 ? Pose{late.yaw, late.pitch, rotation.v.f, 1, 0, 0, 0, -1}
                            : Pose{0, 0, .5, 1, 0, 0, 1, 0};
        const bool bridge=t==22 || t==23;
        const auto& validity=t==22 ? measured : mask;
        if (t==22) pose=Pose{step.x*w/384,step.y*h/224,0,0,0,0,0,-2};
        if (t==23) pose=Pose{2.5f,-1.25f,0,0,0,0,0,-2};
        uint64_t gver = 0;
        if (grid_ring && !passthrough) {
            const int edit_kind = (phase >= 9) ? 1 : 0;
            const int guide_kind = (t == 22) ? 1 : (t == 23) ? 2 : 0;
            static uint64_t last_ver = 0;
            static int prev_ek = -1, prev_gk = -1;
            if (t == 0) { last_ver = 0; prev_ek = -1; prev_gk = -1; }
            if (edit_kind != prev_ek || guide_kind != prev_gk) {
                ++last_ver;
                prev_ek = edit_kind;
                prev_gk = guide_kind;
            }
            gver = last_ver;
        }
        gpu.render(chain.Get(), params, pose, phase >= 3, !bridge && phase >= 6,
                   phase < 9 ? zero.data() : input.data(),
                   bridge ? validity.data() : input.data(),false,lease.image.Get(),gver);
        if (gpu.trace) gpu.trace->present();
        check(lease.release(),"return frame");
        auto until = GetTickCount64() + 3000;
        while (gpu.retired() < gpu.serial && GetTickCount64() < until)
            Sleep(1);
        if (gpu.retired() < gpu.serial)
            return 3;
        if (!passthrough) compare(gpu.ring[i].mapped,416*gpu.pitch);
        else if (bool(gpu.ring[i].proxy)!=(gpu.work==Dx12Hybrid::Work::Proxy)) return 14;
        size_t changed = 0;
        for (int y = 0; y < h; ++y) {
            if (!passthrough) compare(gpu.pixels+y*gpu.stride,w*8);
            else if (std::memcmp(gpu.pixels+y*gpu.stride,input.data()+y*w*4,w*8)) return 15;
            auto row = reinterpret_cast<const __fp16 *>(gpu.pixels + y * gpu.stride);
            for (int x = 0; x < w * 4; ++x) {
                if (!std::isfinite(float(row[x])))
                    return 4;
                changed += row[x] != input[y * w * 4 + x];
                if (bridge || t == 24) {
                    auto q = bridge ? Point{x/4-pose.x,y-pose.y} : rotation.source(x / 4, y);
                    auto allowed=[&](int column,int line) {
                        if(column<0 || line<0 || column>=w || line>=h) return false;
                        int u=(2*column+1)*384/(2*w),v=(2*line+1)*224/(2*h);
                        return validity[(v*384+u)*4+3]>.5f;
                    };
                    if (bridge) {
                        int u=int(std::floor(q.x)),v=int(std::floor(q.y));
                        if(!allowed(x/4,y) || !allowed(u,v) || !allowed(u+1,v) ||
                           !allowed(u,v+1) || !allowed(u+1,v+1)) q.x=-1;
                    }
                    float expected = input[y * w * 4 + x];
                    if (q.x >= 0 && q.y >= 0 && q.x < w - 1 && q.y < h - 1) {
                        int u = int(q.x), v = int(q.y);
                        float s = q.x - u, r = q.y - v;
                        auto at = [&](int a, int b) { return float(input[(b * w + a) * 4 + x % 4]); };
                        expected = (1 - r) * ((1 - s) * at(u, v) + s * at(u + 1, v)) +
                                   r * ((1 - s) * at(u, v + 1) + s * at(u + 1, v + 1));
                    }
                    if (std::abs(float(row[x]) - expected) > .004f)
                        return 7;
                }
            }
        }
        printf("slot %d frame %d changed channels %zu\n", i, t, changed);
        if (phase < 9 && t != 24 ? changed != 0 : !changed)
            return 5;
    }
    if (final_shader && (!final_draw.specialized || bool(final_draw.standard)!=switch_draw)) return 19;
    if (rows.size()<size_t(count-3) || (!resolve && scheduling.checks!=uint64_t(count-1)) || scheduling.pending) return 11;
    for (auto& r:rows) if (r.size()!=(resolve?13u:compute?10u:12u) || (resolve && (r[12]<r[7] || r[11]+.25<r[12] || r[8]<r[11])) || (!compute && (r[11]<r[10]-.25 || r[11]>r[4])) ||
                           r[4]<=0 || r[5]<r[4] || r[7]+.25<r[5] || r[8]<r[7]) return 12;
    return 0;
}
int check_variant(UINT g1w, UINT g1h, UINT g2w, UINT g2h, DXGI_FORMAT fmt, bool use_compute, int split_mode, bool resolve=false) {
    auto check = Dx12Hybrid::check;
    ComPtr<ID3D11Device> d;
    ComPtr<ID3D11DeviceContext> ctx;
    ComPtr<ID3D12CommandQueue> queue;
    Dx12Hybrid::create_capture(d, ctx, queue);
    ComPtr<IDXGIDevice> dx;
    check(d.As(&dx), "dxgi");
    ComPtr<IDXGIAdapter> a;
    check(dx->GetAdapter(&a), "adapter");
    ComPtr<IDXGIFactory2> factory;
    check(a->GetParent(IID_PPV_ARGS(&factory)), "factory");
    auto compile = [](const char *entry, const char *profile) {
        std::vector<D3D_SHADER_MACRO> defs;
        defs.push_back({"HEXEN_LIVE", "1"});
        if (profile[0] == 'c') defs.push_back({"HEXEN_COMPUTE_PROXY", "1"});
        defs.push_back({nullptr, nullptr});
        ComPtr<ID3DBlob> code, err;
        Dx12Hybrid::check(
            D3DCompile(hexen::gpu::shaders, sizeof(hexen::gpu::shaders) - 1, nullptr, defs.data(), nullptr, entry,
                       profile, D3DCOMPILE_IEEE_STRICTNESS | D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &err),
            "variant shader");
        return code;
    };
    auto vs = compile("vs", "vs_5_0"), ps = compile("ps", "ps_5_0");
    auto cs = use_compute ? compile("csProxy", "cs_5_0") : ComPtr<ID3DBlob>{};
    auto finish = resolve ? compile("csResolve","cs_5_0") : ComPtr<ID3DBlob>{};
    constexpr UINT w = 800, h = 512;
    hexen::ProxyRouter::Stats balance;
    Dx12Hybrid gpu(a.Get(), d.Get(), ctx.Get(), w, h, vs.Get(), ps.Get(), queue.Get(), false, false, cs.Get(),
                   use_compute && !resolve ? &balance : nullptr, finish.Get(), g1w, g1h, g2w, g2h, fmt);
    const bool is_hdr = (fmt == Dx12Hybrid::kGridFmt);
    const UINT bpp = is_hdr ? 8u : 4u;
    DXGI_SWAP_CHAIN_DESC1 sd{};
    sd.Width = w;
    sd.Height = h;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.Format = fmt;
    sd.SampleDesc.Count = 1;
    sd.BufferCount = 3;
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    sd.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
    ComPtr<IDXGISwapChain1> chain;
    check(factory->CreateSwapChainForComposition(gpu.queue.Get(), &sd, nullptr, &chain), "variant chain");

    std::vector<BYTE> src_bytes(size_t(w) * h * bpp);
    for (UINT y = 0; y < h; ++y) {
        for (UINT x = 0; x < w; ++x) {
            size_t p = size_t(y) * w + x;
            if (is_hdr) {
                auto *q = reinterpret_cast<__fp16 *>(src_bytes.data()) + p * 4;
                q[0] = __fp16(float((x + 3 * y) % 251) / 255.0f);
                q[1] = __fp16(float((x * 2 + y) % 223) / 255.0f);
                q[2] = __fp16(0.25f);
                q[3] = __fp16(1.0f);
            } else {
                BYTE *q = src_bytes.data() + p * 4;
                q[0] = BYTE(0x30 + ((x + y) % 140));
                q[1] = BYTE(0x28 + ((x * 3 + y) % 150));
                q[2] = BYTE(0x20 + ((x + y * 2) % 160));
                q[3] = 255;
            }
        }
    }
    D3D11_TEXTURE2D_DESC desc{w, h, 1, 1, fmt, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0};
    D3D11_SUBRESOURCE_DATA sdata{src_bytes.data(), w * bpp, 0};
    ComPtr<ID3D11Texture2D> src_tex;
    check(d->CreateTexture2D(&desc, &sdata, &src_tex), "variant source");

    const size_t grid_elems = size_t(g2w) * g2h * 4;
    std::vector<__fp16> zero_ed(grid_elems, __fp16(0.0f));
    std::vector<__fp16> nz_ed(grid_elems, __fp16(0.0f));
    std::vector<__fp16> guide_ok(grid_elems, __fp16(0.0f));
    for (UINT y = 0; y < g2h; ++y) {
        for (UINT x = 0; x < g2w; ++x) {
            size_t o = (size_t(y) * g2w + x) * 4;
            nz_ed[o + 0] = __fp16(0.18f);
            nz_ed[o + 1] = __fp16(0.18f);
            nz_ed[o + 2] = __fp16(0.18f);
            UINT sx = std::min(w - 1, (x * w) / g2w);
            UINT sy = std::min(h - 1, (y * h) / g2h);
            size_t sp = size_t(sy) * w + sx;
            if (is_hdr) {
                const auto *sq = reinterpret_cast<const __fp16 *>(src_bytes.data()) + sp * 4;
                auto cvt = [](float v) {
                    v = std::max(0.0f, v);
                    float t = std::min(v, 1.0f - 0.0625f / std::max(v - 0.5f, 0.25f));
                    return std::min(12.92f * t, 1.138f * std::sqrt(t) - 0.138f * t);
                };
                guide_ok[o + 0] = __fp16(cvt(float(sq[0])));
                guide_ok[o + 1] = __fp16(cvt(float(sq[1])));
                guide_ok[o + 2] = __fp16(cvt(float(sq[2])));
            } else {
                const BYTE *sq = src_bytes.data() + sp * 4;
                guide_ok[o + 0] = __fp16(float(sq[2]) / 255.0f);
                guide_ok[o + 1] = __fp16(float(sq[1]) / 255.0f);
                guide_ok[o + 2] = __fp16(float(sq[0]) / 255.0f);
            }
            guide_ok[o + 3] = __fp16(1.0f);
        }
    }

    const int split_x = (split_mode == 1) ? int(w / 2) : 277;
    for (int f = 0; f < 5; ++f) {
        gpu.split_proxy = use_compute;
        if (use_compute) gpu.router.state = hexen::ProxyRouter::State::Compute;
        Dx12Hybrid::Lease lease;
        if (!gpu.begin(src_tex.Get(), 0, 0, &lease)) return 21;
        UINT slot = UINT(gpu.pending);
        Settings prm{int(w), int(h), int(w), int(h), 0, is_hdr ? 1 : 0, 1.0f, 1};
        if (gpu.split_proxy) gpu.render(nullptr, prm, Pose{}, false, false, nullptr, nullptr, true);
        Pose pose{0, 0, 1.0f, 1.0f, 0, 0, 1, 0};
        const bool is_zero = (f == 0);
        const uint64_t gver = is_zero ? 1u : 2u; // frames 1..4 share gver=2 -> frame 4 reuses slot cleanly
        const auto &ed = is_zero ? zero_ed : nz_ed;
        const int cur_sm = (f >= 4) ? split_mode : 0;
        const int cur_sx = (f >= 4) ? split_x : 0;
        gpu.render(chain.Get(), prm, pose, true, false, ed.data(), guide_ok.data(), false, lease.image.Get(), gver,
                   cur_sx, cur_sm);
        check(lease.release(), "variant lease");
        auto until = GetTickCount64() + 3000;
        while (gpu.retired() < gpu.serial && GetTickCount64() < until) Sleep(1);
        if (gpu.retired() < gpu.serial) return 22;

        // Check compact proxy readback values are finite and non-negative
        for (UINT y = 0; y < gpu.compact_h; ++y) {
            UINT cw = (gpu.grid1_h > 0 && y < gpu.grid1_h) ? gpu.grid1_w : gpu.grid2_w;
            const auto *prow = reinterpret_cast<const __fp16 *>(gpu.ring[slot].mapped + size_t(y) * gpu.compact_pitch);
            for (UINT x = 0; x < cw * 4; ++x)
                if (!std::isfinite(float(prow[x]))) return 23;
        }
        // Frame 0: exact zero-edit identity on both HDR and SDR!
        if (is_zero) {
            for (UINT y = 0; y < h; ++y) {
                if (std::memcmp(gpu.pixels + size_t(y) * gpu.stride, src_bytes.data() + size_t(y) * w * bpp, w * bpp))
                    return 24;
            }
        }
        // Frame 4: verify dirty_skip slot reuse + Split Wipe left raw, 2px divider, right enhanced
        if (f == 4) {
            size_t right_changed = 0;
            for (UINT y = 0; y < h; ++y) {
                const BYTE *out_r = gpu.pixels + size_t(y) * gpu.stride;
                const BYTE *src_r = src_bytes.data() + size_t(y) * w * bpp;
                if (std::memcmp(out_r, src_r, size_t(split_x - 1) * bpp)) return 25;
                if (!is_hdr) {
                    const uint32_t *out32 = reinterpret_cast<const uint32_t *>(out_r);
                    if (out32[split_x - 1] != 0xFF141820u || out32[split_x] != 0xFF52DAFFu) return 26;
                } else {
                    const auto *out16 = reinterpret_cast<const __fp16 *>(out_r);
                    auto close_to = [](float v, float target) { return std::abs(v - target) < 0.004f; };
                    const __fp16 *d0 = out16 + size_t(split_x - 1) * 4;
                    const __fp16 *d1 = out16 + size_t(split_x) * 4;
                    if (!close_to(float(d0[0]), 0.007f) || !close_to(float(d0[1]), 0.009f) || !close_to(float(d0[2]), 0.015f) ||
                        !close_to(float(d1[0]), 0.085f) || !close_to(float(d1[1]), 0.700f) || !close_to(float(d1[2]), 1.000f))
                        return 27;
                }
                for (UINT x = UINT(split_x + 1); x < w; ++x) {
                    if (std::memcmp(out_r + size_t(x) * bpp, src_r + size_t(x) * bpp, bpp)) ++right_changed;
                }
            }
            if (!right_changed) return 28;
        }
    }
    return 0;
}

static void check_slipstream() {
    slipstream::Predictor m;
    auto step=[&](double t,int dx,int dy,int moving,bool repeat=false) {
        for(int k=0;k<15;++k) for(int y=0;y<32;++y) for(int x=0;x<32;++x) {
            const int a=x+64-(k<moving?dx:0),b=y+64-(k<moving?dy:0);
            uint32_t hash=uint32_t((repeat?a%8:a)+b*256+k*65536)*0x7feb352du;
            hash=(hash^(hash>>16))*0x846ca68bu;
            m.current()[k][y*32+x]=uint8_t(hash>>24);
        }
        return m.advance(t);
    };
    for(int count:{15,10,9,1,0}) for(int d:{-8,-4,4,8}) {
        m.reset();
        if(step(10,0,0,count).packed() || step(43,d,2,count).packed())
            throw std::runtime_error("Slipstream premature fill");
        auto v=step(76,d*2,4,count);
        if(count>=10 ? (v.dx!=d/2 || v.dy!=1 || v.mask!=(1u<<count)-1) : bool(v.packed()))
            throw std::runtime_error("Slipstream masked displacement");
        if(step(109,d*2,4,count).packed() || step(142,d,2,count).packed())
            throw std::runtime_error("Slipstream stop/reversal");
        if(step(300,0,0,count).packed() || step(333,-d,-2,count).packed())
            throw std::runtime_error("Slipstream stale guide");
    }
    m.reset();
    for(int i=0;i<5;++i)
        if(step(33*i+1,4*i,0,15,true).packed()) throw std::runtime_error("Ambiguous repeat");
    slipstream::Camera camera;
    // Smooth nonperiodic detail moving at a gradient across the view.
    auto pan=[&](double t,double frame,bool wide,bool foreground) {
        for(int k=0;k<15;++k) {
            const double dx=(4.5+.35*(k%5)-.3*(k/5))*(wide?8:1);
            const double dy=(.45*(k%5)-.8)*(wide?8:1);
            for(int y=0;y<32;y++) for(int x=0;x<32;x++) {
                auto value=[&](double scale) {
                    double u=x-frame*dx/scale,v=y-frame*dy/scale;
                    return uint8_t(std::lround(120+39*std::sin(.87*u+.3*v)+27*std::cos(.13*u-.76*v)
                           +16*std::sin(.27*u-.23*v+.15*k)+18*std::cos(.66*v+.31*u)));
                };
                m.current()[k][y*32+x]=foreground && k<5 ? 80 :
                    wide ? uint8_t(100+20*frame) : value(1);
                camera.coarse[m.index][k][y*32+x]=value(8);
            }
        }
        return camera.advance(m,t);
    };
    for(bool wide:{false,true}) {
        m.reset();
        if(pan(100,0,wide,true).packed() || pan(125,1,wide,true).packed())
            throw std::runtime_error("Camera warmup");
        auto pred=pan(150,2,wide,true);
        if(!pred.packed() || (pred.mask&31) || pred.support<8)
            throw std::runtime_error("Camera support or HUD");
        for(int k=5;k<15;++k) if(pred.mask&(1u<<k)) {
            auto word=camera.shifts[k];
            double dx=int16_t(word)/32., dy=int16_t(word>>16)/32.;
            double s=wide?8:1;
            if(std::abs(dx/s-(4.5+.35*(k%5)-.3*(k/5)))>.4 || std::abs(dy/s-(.45*(k%5)-.8))>.4)
                throw std::runtime_error("Camera gradient");
        }
        if(pan(175,1,wide,true).packed() || pan(200,1,wide,true).packed())
            throw std::runtime_error("Camera reversal/stop");
    }
    // A stationary HUD, a five-pixel background and a twelve-pixel
    // foreground. The two moving layers need different midpoint shifts.
    m.reset();
    for(int frame=0;frame<5;frame++) {
        for(int k=0;k<15;k++) for(int y=0;y<32;y++) for(int x=0;x<32;x++) {
            auto sample=[&](int d) {
                unsigned h=(unsigned(x+256-d*frame)+257*y+65537*k)*0x7feb352du;
                return uint8_t(((h^(h>>16))*0x846ca68bu)>>24);
            };
            m.current()[k][32*y+x]=sample(k<5 ? 0 : k<12 ? 5 : 12);
            camera.mid[m.index][k][32*y+x]=sample(k<12 ? 0 : 3);
            camera.coarse[m.index][k][32*y+x]=0;
        }
        auto pred=camera.advance(m,10+frame*33.);
        if(frame<2) continue;
        if(pred.mask!=0xffe0u) throw std::runtime_error("Camera depth mask");
        for(int i=5;i<15;i++)
            if(camera.shifts[i]!=slipstream::Camera::encode(i<12?2.5f:6.f,0))
                throw std::runtime_error("Camera depth velocity");
    }
    const double due=slipstream::deadline(0,.5,33.33,8.333);
    if(due<17 || due>19 || slipstream::deadline(0,10,16.67,8.333)>13)
        throw std::runtime_error("Slipstream scheduling");
    using Window=slipstream::DisplayWindow;
    using Reason=Window::Reason;
    for(bool trial:{false,true}) for(int ticks:{1,2,3,4}) {
        Window w;
        uint32_t id=0xfffffff8u,refresh=0xfffffff8u;
        double t=100;
        auto step=[&](int count,bool ok=true) {
            auto r=w.observe(t,count*8.,8.,ok,id,refresh,trial);
            w.submitted(++id,t);
            refresh+=count;
            t+=count*8.;
            return r;
        };
        for(int i=0;i<12;++i) {
            const auto reason=step(ticks);
            const bool ready=(trial && ticks==2) || ticks==4;
            if((!ready || i<5) && reason==Reason::Ready) throw std::runtime_error("Premature display forecast");
            if(i>=8 && ready && (reason!=Reason::Ready || !w.prepare()))
                throw std::runtime_error("No stable display opportunity");
        }
        if(ticks!=4 && (!trial || ticks!=2)) {
            if(w.prepare()) throw std::runtime_error("Unqualified cadence prepared motion");
            continue;
        }
        if(w.target(t,t+1,ticks*8.)>=t+1+ticks*4.+1.2)
            throw std::runtime_error("Late display target");
        for(int i=0;i<7;++i) w.motion_result(false);
        if(w.prepare()) throw std::runtime_error("Motion idle guard");
        for(int i=0;i<5;++i) step(ticks);
        if(!w.prepare()) throw std::runtime_error("Idle guard did not recover");
        w.pending=true;
        if(step(ticks)==Reason::Ready || w.prepare()) throw std::runtime_error("Ignored real backlog");
        w.pending=false;
        for(int i=0;i<3;++i) if(step(ticks)==Reason::Ready) throw std::runtime_error("GPU cooldown");
        if(step(ticks)!=Reason::Ready) throw std::runtime_error("Did not recover from backlog");
        if(step(ticks,false)!=Reason::Feedback || w.prepare()) throw std::runtime_error("Missing display stats");
        for(int i=0;i<5;++i) step(ticks);
        refresh+=4;
        if(step(ticks)==Reason::Ready) throw std::runtime_error("Ignored display stall");
        for(int i=0;i<8;++i) step(ticks);
        if(step(3)==Reason::Ready || w.prepare()) throw std::runtime_error("Missed cadence change");
        if(step(0)==Reason::Ready || w.draw || w.good) throw std::runtime_error("Invalid forecast reset");
    }
    slipstream::Budget veto;
    if(veto.power_bypass(1,25,10,false) || !veto.power_bypass(0,25,1,false) ||
       !veto.power_bypass(1,-1,10,false) || !veto.power_bypass(1,20,3000,false) ||
       !veto.power_bypass(1,45,200,false) || veto.quiet<12 || !veto.blocked ||
       !veto.power_bypass(1,20,10,true))
        throw std::runtime_error("Framewarp power bypass");
    slipstream::Budget budget;
    for(double period:{16.7,16.7,33.,16.7,16.7,33.,33.,33.}) {
        budget.cadence(period);
        if(budget.split_for_motion) throw std::runtime_error("Premature motion split");
    }
    budget.cadence(33.);
    if(!budget.split_for_motion) throw std::runtime_error("No motion split");
    budget.cadence(16.);
    if(!budget.split_for_motion) throw std::runtime_error("Single fast frame reset motion split");
    budget.cadence(16.);
    if(budget.split_for_motion) throw std::runtime_error("No return to fused graphics");
    for(int i=0;i<8;i++) {
        budget.observe(8.33,17,8.33,1,false,17);
        if(!budget.quiet || budget.recovering()) throw std::runtime_error("Warmup at full refresh");
    }
    budget.observe(33,17,8,1,false,47);
    if(budget.recovering() || budget.quiet!=12) throw std::runtime_error("Unexpected warmup under pressure");
    for(int i=0;i<9;i++) budget.observe(33,17,8,1,false,17);
    if(!budget.recovering() || !budget.economy) throw std::runtime_error("Missing recovery window");
    for(int i=0;i<9;++i) budget.observe(33,17,8,1,false,17);
    if(!budget.economy || budget.quiet) throw std::runtime_error("Missed slack");
    budget.missed();
    if(!budget.quiet) throw std::runtime_error("No backoff");
    for(int i=0;i<4;++i) budget.observe(33,30,8,1,false,18);
    if(budget.economy || budget.quiet) throw std::runtime_error("Backoff recovery");
    budget.observe(33,17,8,1,true,20);
    if(!budget.quiet) throw std::runtime_error("No thermal veto");
}
int main() try {
    check_slipstream();
    std::vector<BYTE> expected;
    if (int rc=replay(false,expected)) return rc;
    puts("11on12 direct");
    if (int rc=replay(true,expected)) return rc;
    puts("11on12 isolated render queue");
    if (int rc=replay(true,expected,true)) return rc;
    puts("11on12 compute proxy");
    if (int rc=replay(true,expected,false,true)) return rc;
    puts("11on12 compute resolve");
    if (int rc=replay(true,expected,false,true,false,true)) return rc;
    puts("11on12 alternating queues");
    if (int rc=replay(true,expected,false,true,true)) return rc;
    puts("11on12 specialized final draw with alternating queues");
    if (int rc=replay(true,expected,false,true,true,false,false,true)) return rc;
    puts("11on12 switching final shader and queue on consecutive frames");
    if (int rc=replay(true,expected,false,true,true,false,false,true,true)) return rc;
    puts("11on12 packed graphics with alternating queues");
    if (int rc=replay(true,expected,false,true,true,false,true)) return rc;
    puts("11on12 uma proxy fixed compute");
    if (int rc=replay(true,expected,false,true,false,false,false,false,false,true,false,false)) return rc;
    puts("11on12 uma proxy alternating queues");
    if (int rc=replay(true,expected,false,true,true,false,false,false,false,true,false,false)) return rc;
    puts("11on12 grid ring");
    if (int rc=replay(true,expected,false,true,true,false,false,false,false,false,true,false)) return rc;
    puts("11on12 host grid");
    if (int rc=replay(true,expected,false,true,true,false,false,false,false,false,true,true)) return rc;
    puts("11on12 host grid + discard");
    if (int rc=replay(true,expected,false,true,true,false,false,false,false,false,true,true,true)) return rc;
    puts("11on12 uma proxy + grid ring + compute resolve");
    if (int rc=replay(true,expected,false,true,false,true,false,false,false,true,true,false)) return rc;
    puts("1x_448 HDR compute + split 1");
    if (int rc=check_variant(0,0,448,256,DXGI_FORMAT_R16G16B16A16_FLOAT,true,1)) return rc;
    puts("1x_448 HDR compute resolve + split 4");
    if (int rc=check_variant(0,0,448,256,DXGI_FORMAT_R16G16B16A16_FLOAT,true,4,true)) return rc;
    puts("1x_448 HDR graphics + split 4");
    if (int rc=check_variant(0,0,448,256,DXGI_FORMAT_R16G16B16A16_FLOAT,false,4)) return rc;
    puts("1x_384 SDR BGRA8 compute + split 1");
    if (int rc=check_variant(0,0,384,224,DXGI_FORMAT_B8G8R8A8_UNORM,true,1)) return rc;
    puts("2x_320_384 SDR BGRA8 graphics + split 4");
    if (int rc=check_variant(320,192,384,224,DXGI_FORMAT_B8G8R8A8_UNORM,false,4)) return rc;

    auto percept_cpu = [](double v, double white) -> double {
        double x = std::max(0.0, v / white);
        double t = std::min(x, 1.0 - 0.0625 / std::max(x - 0.5, 0.25));
        return std::min(12.92 * t, 1.138 * std::sqrt(t) - 0.138 * t);
    };
    auto aspect_fit = [](int sw, int sh, int gw, int gh) {
        int sx = int(std::llround(double(sw) * double(gh) / double(sh)));
        int sy = int(std::llround(double(sh) * double(gw) / double(sw)));
        int fw = std::max(16, std::min(gw, sx));
        int fh = std::max(16, std::min(gh, sy));
        return std::pair<int, int>{fw, fh};
    };
    auto compile_custom = [](const std::string& src_code, const char* entry, const char* profile,
                             bool uma_proxy, bool area_proxy, bool wide_refine) {
        std::vector<D3D_SHADER_MACRO> defs;
        defs.push_back({"HEXEN_LIVE", "1"});
        if (profile[0] == 'c') defs.push_back({"HEXEN_COMPUTE_PROXY", "1"});
        if (profile[0] == 'c' && uma_proxy) defs.push_back({"HEXEN_UMA_PROXY", "1"});
        if (area_proxy) defs.push_back({"HEXEN_AREA_PROXY", "1"});
        if (wide_refine) defs.push_back({"HEXEN_WIDE_REFINE", "1"});
        defs.push_back({nullptr, nullptr});
        ComPtr<ID3DBlob> code, err;
        HRESULT hr = D3DCompile(src_code.data(), src_code.size(), nullptr, defs.data(), nullptr, entry,
                                profile, D3DCOMPILE_IEEE_STRICTNESS | D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &err);
        if (FAILED(hr) && err) throw std::runtime_error(static_cast<const char*>(err->GetBufferPointer()));
        Dx12Hybrid::check(hr, "custom shader");
        return code;
    };
    auto read_flow_2d = [](Dx12Hybrid& gpu, UINT slot) {
        const UINT fw = gpu.flow_w, fh = gpu.flow_h;
        const UINT f_pitch = (fw * 8u + 255u) & ~255u;
        BYTE* ptr = nullptr;
        auto rb = gpu.buffer(f_pitch * fh, false, &ptr);
        auto& s = gpu.ring[slot];
        Dx12Hybrid::check(s.allocator->Reset(), "flow rb alloc");
        Dx12Hybrid::check(s.list->Reset(s.allocator.Get(), nullptr), "flow rb list");
        Dx12Hybrid::barrier(s, s.flow.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_SOURCE);
        auto src_l = Dx12Hybrid::location(s.flow.Get()), dst_l = Dx12Hybrid::location(rb.Get(), fw, fh, f_pitch);
        s.list->CopyTextureRegion(&dst_l, 0, 0, 0, &src_l, nullptr);
        Dx12Hybrid::barrier(s, s.flow.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        Dx12Hybrid::check(s.list->Close(), "flow rb close");
        ID3D12CommandList* lists[] = {s.list.Get()};
        gpu.queue->ExecuteCommandLists(1, lists);
        Dx12Hybrid::check(gpu.queue->Signal(gpu.completed.Get(), ++gpu.serial), "flow rb sig");
        auto until = GetTickCount64() + 3000;
        while (gpu.retired() < gpu.serial && GetTickCount64() < until) Sleep(1);
        if (gpu.retired() < gpu.serial) throw std::runtime_error("flow readback timeout");
        std::vector<__fp16> out(size_t(fw) * fh * 4);
        for (UINT y = 0; y < fh; ++y)
            std::memcpy(out.data() + size_t(y) * fw * 4, ptr + size_t(y) * f_pitch, fw * 8);
        return out;
    };

    // 1. Area-proxy accuracy, non-zero WGC crop origin, WCG/HDR/Nyquist suppression, UMA, compute<->gfx & BGRA8 SDR
    const std::string shader_src(hexen::gpu::shaders, sizeof(hexen::gpu::shaders) - 1);
    {
        auto check = Dx12Hybrid::check;
        ComPtr<ID3D11Device> d;
        ComPtr<ID3D11DeviceContext> ctx;
        ComPtr<ID3D12CommandQueue> queue;
        Dx12Hybrid::create_capture(d, ctx, queue);
        ComPtr<IDXGIDevice> dx;
        check(d.As(&dx), "area dxgi");
        ComPtr<IDXGIAdapter> a;
        check(dx->GetAdapter(&a), "area adapter");

        constexpr UINT crop_w = 801, crop_h = 511, tex_w = 848, tex_h = 544, ox = 17, oy = 13;
        constexpr float white = 2.0f;
        std::vector<__fp16> tex_hdr(size_t(tex_w) * tex_h * 4);
        std::vector<float> crop_f32(size_t(crop_w) * crop_h * 3);
        for (UINT y = 0; y < tex_h; ++y) {
            for (UINT x = 0; x < tex_w; ++x) {
                const size_t idx = (size_t(y) * tex_w + x) * 4;
                if (x < ox || x >= ox + crop_w || y < oy || y >= oy + crop_h) {
                    tex_hdr[idx + 0] = __fp16(9.0f);
                    tex_hdr[idx + 1] = __fp16(9.0f);
                    tex_hdr[idx + 2] = __fp16(9.0f);
                    tex_hdr[idx + 3] = __fp16(1.0f);
                    continue;
                }
                const UINT lx = x - ox, ly = y - oy;
                float r = 0.08f + 0.65f * float(lx) / float(crop_w);
                float g = 0.12f + 0.55f * float(ly) / float(crop_h);
                float b = 0.18f + 0.30f * std::sin(0.03f * float(lx));
                if (lx >= 40 && lx < 180 && ly >= 40 && ly < 180) { // WCG negative + saturated HDR
                    r = -0.18f;
                    g = 0.42f;
                    b = 3.80f;
                } else if (lx >= 100 && lx < 700 && ly >= 200 && ly < 420) { // Period-2 vertical Nyquist grating
                    const float v = ((lx & 1) == 0) ? 1.85f : 0.04f;
                    r = v;
                    g = v * 0.9f;
                    b = v * 0.7f;
                }
                tex_hdr[idx + 0] = __fp16(r);
                tex_hdr[idx + 1] = __fp16(g);
                tex_hdr[idx + 2] = __fp16(b);
                tex_hdr[idx + 3] = __fp16(1.0f);
                const size_t ci = (size_t(ly) * crop_w + lx) * 3;
                crop_f32[ci + 0] = float(tex_hdr[idx + 0]);
                crop_f32[ci + 1] = float(tex_hdr[idx + 1]);
                crop_f32[ci + 2] = float(tex_hdr[idx + 2]);
            }
        }
        D3D11_TEXTURE2D_DESC td{tex_w, tex_h, 1, 1, DXGI_FORMAT_R16G16B16A16_FLOAT, {1, 0},
                                D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0};
        D3D11_SUBRESOURCE_DATA sd{tex_hdr.data(), tex_w * 8u, 0};
        ComPtr<ID3D11Texture2D> src_tex;
        check(d->CreateTexture2D(&td, &sd, &src_tex), "area src");

        auto vs_a = compile_custom(shader_src, "vs", "vs_5_0", false, true, false);
        auto ps_a = compile_custom(shader_src, "ps", "ps_5_0", false, true, false);
        auto cs_a = compile_custom(shader_src, "csProxy", "cs_5_0", false, true, false);
        auto mid_a = compile_custom(shader_src, "csAreaMid", "cs_5_0", false, true, false);
        hexen::ProxyRouter::Stats bal_a;
        Dx12Hybrid gpu_area(a.Get(), d.Get(), ctx.Get(), crop_w, crop_h, vs_a.Get(), ps_a.Get(), queue.Get(),
                            false, false, cs_a.Get(), &bal_a, nullptr, 320, 192, 384, 224,
                            DXGI_FORMAT_R16G16B16A16_FLOAT, nullptr, false, false, false, false,
                            mid_a.Get(), cs_a.Get());

        auto run_proxy_only = [&](Dx12Hybrid& g, ID3D11Texture2D* t, UINT x0, UINT y0, int is_hdr, float w_val, bool cs_run) {
            g.split_proxy = true;
            g.router.state = cs_run ? hexen::ProxyRouter::State::Compute : hexen::ProxyRouter::State::Graphics;
            Dx12Hybrid::Lease lease;
            if (!g.begin(t, x0, y0, &lease)) throw std::runtime_error("area begin failed");
            UINT slot = UINT(g.pending);
            if (g.ring[slot].async_proxy != cs_run) throw std::runtime_error("Unexpected async_proxy routing");
            g.render(nullptr, Settings{int(crop_w), int(crop_h), int(crop_w), int(crop_h), 0, is_hdr, w_val, 0},
                     Pose{}, false, false, nullptr, nullptr, true);
            check(lease.release(), "area lease");
            auto until = GetTickCount64() + 3000;
            while (g.retired() < g.serial && GetTickCount64() < until) Sleep(1);
            if (g.retired() < g.serial) throw std::runtime_error("area proxy timeout");
            std::vector<BYTE> snap(size_t(g.compact_h) * g.compact_pitch);
            std::memcpy(snap.data(), g.ring[slot].mapped, snap.size());
            g.pending = -1;
            return std::pair<std::vector<BYTE>, UINT>{std::move(snap), g.compact_pitch};
        };

        auto cs_res = run_proxy_only(gpu_area, src_tex.Get(), ox, oy, 1, white, true);
        auto gfx_res = run_proxy_only(gpu_area, src_tex.Get(), ox, oy, 1, white, false);
        const auto& cs_bytes = cs_res.first;
        const UINT area_pitch = cs_res.second;
        const auto& gfx_bytes = gfx_res.first;
        const UINT gfx_pitch = gfx_res.second;

        // Compute <-> Graphics zero bit diffs + Candidate B 2-pass reference (< 0.0015)
        const int mid_w = int((crop_w + 3u) / 4u), mid_h = int((crop_h + 3u) / 4u);
        auto build_mid_cpu = [&](const auto& crop_rgb) {
            std::vector<float> mid(size_t(mid_w) * mid_h * 3);
            for (int my = 0; my < mid_h; ++my) {
                const int y0 = my * 4, y1 = std::min(int(crop_h), y0 + 4);
                for (int mx = 0; mx < mid_w; ++mx) {
                    const int x0 = mx * 4, x1 = std::min(int(crop_w), x0 + 4);
                    double acc[3]{};
                    int cnt = 0;
                    for (int yy = y0; yy < y1; ++yy) {
                        for (int xx = x0; xx < x1; ++xx) {
                            const size_t ci = (size_t(yy) * crop_w + xx) * 3;
                            for (int c = 0; c < 3; ++c) acc[c] += double(crop_rgb[ci + c]);
                            ++cnt;
                        }
                    }
                    const size_t mi = (size_t(my) * mid_w + mx) * 3;
                    for (int c = 0; c < 3; ++c) mid[mi + c] = float(__fp16(float(acc[c] / double(cnt))));
                }
            }
            return mid;
        };
        auto eval_cand_b_box = [&](const std::vector<float>& mid, int px, int py, int fw, int fh, double out_rgb[3]) {
            const double sx = double(crop_w) / double(fw), sy = double(crop_h) / double(fh);
            const double ax = double(px) * sx, bx = double(px + 1) * sx;
            const double ay = double(py) * sy, by = double(py + 1) * sy;
            const int lo_mx = std::max(0, int(std::floor(ax * 0.25)));
            const int hi_mx = std::max(lo_mx, std::min(mid_w - 1, int(std::floor((bx - 1e-5) * 0.25))));
            const int lo_my = std::max(0, int(std::floor(ay * 0.25)));
            const int hi_my = std::max(lo_my, std::min(mid_h - 1, int(std::floor((by - 1e-5) * 0.25))));
            double acc[3]{}, wsum = 0.0;
            for (int my = lo_my; my <= hi_my; ++my) {
                const double wy = std::min(by, double(std::min<int>(int(crop_h), my * 4 + 4))) - std::max(ay, double(my * 4));
                if (wy <= 0.0) continue;
                double row_acc[3]{}, row_w = 0.0;
                for (int mx = lo_mx; mx <= hi_mx; ++mx) {
                    const double wx = std::min(bx, double(std::min<int>(int(crop_w), mx * 4 + 4))) - std::max(ax, double(mx * 4));
                    if (wx <= 0.0) continue;
                    const size_t mi = (size_t(my) * mid_w + mx) * 3;
                    for (int c = 0; c < 3; ++c) row_acc[c] += double(mid[mi + c]) * wx;
                    row_w += wx;
                }
                for (int c = 0; c < 3; ++c) acc[c] += row_acc[c] * wy;
                wsum += row_w * wy;
            }
            const double inv_w = 1.0 / std::max(wsum, 1e-6);
            for (int c = 0; c < 3; ++c) out_rgb[c] = acc[c] * inv_w;
        };
        const auto mid_hdr = build_mid_cpu(crop_f32);
        double max_ref_err = 0.0;
        size_t cs_gfx_diffs = 0;
        auto check_grid = [&](int y_off, int gw, int gh) {
            auto [fw, fh] = aspect_fit(int(crop_w), int(crop_h), gw, gh);
            const int off_x = (gw - fw) / 2, off_y = (gh - fh) / 2;
            for (int y = 0; y < gh; ++y) {
                const auto* cr = reinterpret_cast<const __fp16*>(cs_bytes.data() + size_t(y_off + y) * area_pitch);
                const auto* gr = reinterpret_cast<const __fp16*>(gfx_bytes.data() + size_t(y_off + y) * gfx_pitch);
                const int py = std::clamp(y - off_y, 0, fh - 1);
                for (int x = 0; x < gw; ++x) {
                    for (int c = 0; c < 4; ++c) {
                        if (!std::isfinite(float(cr[4 * x + c]))) throw std::runtime_error("Nonfinite area proxy");
                        if (cr[4 * x + c] != gr[4 * x + c]) ++cs_gfx_diffs;
                    }
                    const int px = std::clamp(x - off_x, 0, fw - 1);
                    double box_rgb[3]{};
                    eval_cand_b_box(mid_hdr, px, py, fw, fh, box_rgb);
                    for (int c = 0; c < 3; ++c) {
                        const double ref = percept_cpu(box_rgb[c], white);
                        max_ref_err = std::max(max_ref_err, std::abs(double(float(cr[4 * x + c])) - ref));
                    }
                }
            }
        };
        check_grid(0, 320, 192);
        check_grid(192, 384, 224);
        if (cs_gfx_diffs != 0) throw std::runtime_error("Area csProxy vs ps diff: " + std::to_string(cs_gfx_diffs));
        if (max_ref_err >= 0.0015) throw std::runtime_error("Area proxy err >= 0.0015: " + std::to_string(max_ref_err));

        // Verify UMA + Area matches non-UMA csProxy to 0 bit diffs
        auto cs_uma = compile_custom(shader_src, "csProxy", "cs_5_0", true, true, false);
        hexen::ProxyRouter::Stats bal_uma;
        Dx12Hybrid gpu_uma(a.Get(), d.Get(), ctx.Get(), crop_w, crop_h, vs_a.Get(), ps_a.Get(), queue.Get(),
                           false, false, cs_uma.Get(), &bal_uma, nullptr, 320, 192, 384, 224,
                           DXGI_FORMAT_R16G16B16A16_FLOAT, nullptr, true, false, false, false,
                           mid_a.Get(), cs_uma.Get());
        auto [uma_bytes, uma_pitch] = run_proxy_only(gpu_uma, src_tex.Get(), ox, oy, 1, white, true);
        size_t uma_diffs = 0;
        for (UINT y = 0; y < 416; ++y) {
            UINT gw = y < 192 ? 320u : 384u;
            if (std::memcmp(uma_bytes.data() + size_t(y) * uma_pitch, cs_bytes.data() + size_t(y) * area_pitch, gw * 8u))
                ++uma_diffs;
        }
        if (uma_diffs != 0) throw std::runtime_error("UMA + Area proxy diff rows: " + std::to_string(uma_diffs));

        // Verify 2-px Nyquist grating suppression vs 4-tap csProxy
        auto vs_4t = compile_custom(shader_src, "vs", "vs_5_0", false, false, false);
        auto ps_4t = compile_custom(shader_src, "ps", "ps_5_0", false, false, false);
        auto cs_4t = compile_custom(shader_src, "csProxy", "cs_5_0", false, false, false);
        hexen::ProxyRouter::Stats bal_4t;
        Dx12Hybrid gpu_4t(a.Get(), d.Get(), ctx.Get(), crop_w, crop_h, vs_4t.Get(), ps_4t.Get(), queue.Get(),
                          false, false, cs_4t.Get(), &bal_4t, nullptr, 320, 192, 384, 224,
                          DXGI_FORMAT_R16G16B16A16_FLOAT, nullptr, false);
        auto [b4t, p4t] = run_proxy_only(gpu_4t, src_tex.Get(), ox, oy, 1, white, true);
        double var_area = 0.0, var_4t = 0.0, mean_a = 0.0, mean_4 = 0.0;
        int cnt = 0;
        std::vector<double> va, v4;
        for (int y = 290; y < 370; ++y) {
            const auto* ar = reinterpret_cast<const __fp16*>(cs_bytes.data() + size_t(y) * area_pitch);
            const auto* r4 = reinterpret_cast<const __fp16*>(b4t.data() + size_t(y) * p4t);
            for (int x = 80; x < 300; ++x) {
                double fa = float(ar[4 * x]), f4 = float(r4[4 * x]);
                va.push_back(fa);
                v4.push_back(f4);
                mean_a += fa;
                mean_4 += f4;
                ++cnt;
            }
        }
        mean_a /= cnt;
        mean_4 /= cnt;
        for (int k = 0; k < cnt; ++k) {
            var_area += (va[k] - mean_a) * (va[k] - mean_a);
            var_4t += (v4[k] - mean_4) * (v4[k] - mean_4);
        }
        if (!(var_area < 0.05 * var_4t))
            throw std::runtime_error("Area proxy did not suppress period-2 Nyquist grating vs 4-tap: var_area=" +
                                     std::to_string(var_area) + " var_4t=" + std::to_string(var_4t) +
                                     " ratio=" + std::to_string(var_area / std::max(1e-12, var_4t)));

        // BGRA8 SDR check at non-zero origin
        std::vector<BYTE> tex_sdr(size_t(tex_w) * tex_h * 4, 255);
        std::vector<double> crop_sdr(size_t(crop_w) * crop_h * 3);
        for (UINT y = 0; y < tex_h; ++y) {
            for (UINT x = 0; x < tex_w; ++x) {
                BYTE* q = tex_sdr.data() + (size_t(y) * tex_w + x) * 4;
                if (x < ox || x >= ox + crop_w || y < oy || y >= oy + crop_h) {
                    q[0] = q[1] = q[2] = 250;
                    continue;
                }
                const UINT lx = x - ox, ly = y - oy;
                BYTE br = BYTE(20 + (lx * 190) / crop_w);
                BYTE bg = BYTE(30 + (ly * 170) / crop_h);
                BYTE bb = BYTE((lx % 4 < 2) ? 230 : 25);
                q[2] = br;
                q[1] = bg;
                q[0] = bb;
                const size_t ci = (size_t(ly) * crop_w + lx) * 3;
                crop_sdr[ci + 0] = double(br) / 255.0;
                crop_sdr[ci + 1] = double(bg) / 255.0;
                crop_sdr[ci + 2] = double(bb) / 255.0;
            }
        }
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        sd.pSysMem = tex_sdr.data();
        sd.SysMemPitch = tex_w * 4u;
        ComPtr<ID3D11Texture2D> sdr_tex;
        check(d->CreateTexture2D(&td, &sd, &sdr_tex), "area sdr src");
        hexen::ProxyRouter::Stats bal_sdr;
        Dx12Hybrid gpu_sdr(a.Get(), d.Get(), ctx.Get(), crop_w, crop_h, vs_a.Get(), ps_a.Get(), queue.Get(),
                           false, false, cs_a.Get(), &bal_sdr, nullptr, 320, 192, 384, 224,
                           DXGI_FORMAT_B8G8R8A8_UNORM, nullptr, false, false, false, false,
                           mid_a.Get(), cs_a.Get());
        auto [sdr_cs, spitch] = run_proxy_only(gpu_sdr, sdr_tex.Get(), ox, oy, 0, 1.0f, true);
        auto [sdr_gfx, sgpitch] = run_proxy_only(gpu_sdr, sdr_tex.Get(), ox, oy, 0, 1.0f, false);
        const auto mid_sdr = build_mid_cpu(crop_sdr);
        double max_sdr_err = 0.0;
        size_t sdr_diffs = 0;
        auto [fw2, fh2] = aspect_fit(int(crop_w), int(crop_h), 384, 224);
        const int sx2_off = (384 - fw2) / 2, sy2_off = (224 - fh2) / 2;
        for (int y = 0; y < 224; ++y) {
            const auto* cr = reinterpret_cast<const __fp16*>(sdr_cs.data() + size_t(192 + y) * spitch);
            const auto* gr = reinterpret_cast<const __fp16*>(sdr_gfx.data() + size_t(192 + y) * sgpitch);
            const int py = std::clamp(y - sy2_off, 0, fh2 - 1);
            for (int x = 0; x < 384; ++x) {
                for (int c = 0; c < 4; ++c) sdr_diffs += (cr[4 * x + c] != gr[4 * x + c]);
                const int px = std::clamp(x - sx2_off, 0, fw2 - 1);
                double box_rgb[3]{};
                eval_cand_b_box(mid_sdr, px, py, fw2, fh2, box_rgb);
                for (int c = 0; c < 3; ++c)
                    max_sdr_err = std::max(max_sdr_err, std::abs(double(float(cr[4 * x + c])) - box_rgb[c]));
            }
        }
        if (sdr_diffs != 0 || max_sdr_err >= 0.002)
            throw std::runtime_error("Area SDR proxy check failed");
        std::printf("area_proxy check: max_hdr_err=%.6f max_sdr_err=%.6f cs_gfx_diffs=%zu uma_diffs=%zu var_ratio=%.4f\n",
                    max_ref_err, max_sdr_err, cs_gfx_diffs, uma_diffs, var_area / std::max(1e-12, var_4t));

        // Direct-only non-split Dx12Hybrid full swapchain frame check (cs == nullptr, area_mid + area_out)
        ComPtr<IDXGIFactory2> factory_dir;
        check(a->GetParent(IID_PPV_ARGS(&factory_dir)), "area dir factory");
        Dx12Hybrid gpu_dir(a.Get(), d.Get(), ctx.Get(), crop_w, crop_h, vs_a.Get(), ps_a.Get(), queue.Get(),
                           false, false, nullptr, nullptr, nullptr, 320, 192, 384, 224,
                           DXGI_FORMAT_R16G16B16A16_FLOAT, nullptr, false, false, false, false,
                           mid_a.Get(), cs_a.Get());
        DXGI_SWAP_CHAIN_DESC1 sdd{};
        sdd.Width = crop_w;
        sdd.Height = crop_h;
        sdd.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        sdd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        sdd.BufferCount = 3;
        sdd.SampleDesc.Count = 1;
        sdd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        sdd.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
        ComPtr<IDXGISwapChain1> ch_dir;
        check(factory_dir->CreateSwapChainForComposition(gpu_dir.queue.Get(), &sdd, nullptr, &ch_dir), "area dir chain");
        std::vector<__fp16> zero_grid(size_t(384) * 224 * 4, __fp16(0.0f));
        gpu_dir.split_proxy = false;
        Dx12Hybrid::Lease l_dir;
        if (!gpu_dir.begin(src_tex.Get(), ox, oy, &l_dir)) throw std::runtime_error("area dir begin failed");
        const UINT dslot = UINT(gpu_dir.pending);
        gpu_dir.render(ch_dir.Get(), Settings{int(crop_w), int(crop_h), int(crop_w), int(crop_h), 0, 1, white, 0},
                       Pose{0, 0, 1.35f, 1.0f, 0, 0, 1, 0}, true, false,
                       zero_grid.data(), zero_grid.data(), false, l_dir.image.Get(), 1u);
        check(l_dir.release(), "area dir lease");
        auto until_dir = GetTickCount64() + 3000;
        while (gpu_dir.retired() < gpu_dir.serial && GetTickCount64() < until_dir) Sleep(1);
        if (gpu_dir.retired() < gpu_dir.serial) throw std::runtime_error("area dir full timeout");
        size_t cs_dir_diffs = 0, dir_nonfin = 0;
        for (UINT y = 192; y < 416; ++y) {
            if (std::memcmp(gpu_dir.ring[dslot].mapped + size_t(y) * gpu_dir.compact_pitch,
                            cs_bytes.data() + size_t(y) * area_pitch, 384u * 8u)) {
                ++cs_dir_diffs;
            }
        }
        for (UINT y = 0; y < crop_h; ++y) {
            const auto* px = reinterpret_cast<const __fp16*>(gpu_dir.pixels + size_t(y) * gpu_dir.stride);
            for (UINT x = 0; x < crop_w; ++x) {
                for (int c = 0; c < 3; ++c) {
                    if (!std::isfinite(float(px[4 * x + c]))) ++dir_nonfin;
                }
            }
        }
        if (cs_dir_diffs != 0 || dir_nonfin != 0)
            throw std::runtime_error("Area Direct full check failed: cs_dir_diffs=" + std::to_string(cs_dir_diffs) +
                                     " nonfin=" + std::to_string(dir_nonfin));
        std::printf("area_dir_full check: cs_dir_diffs=%zu nonfin=%zu\n", cs_dir_diffs, dir_nonfin);

        // Compare a fill to independently addressing a completed FP16 draw.
        // Only the test build copies the presentation image for this oracle.
        for(bool camera:{false,true}) {
        const std::string slip_src=std::string(camera?"#define HEXEN_SLIP_CAMERA 1\n":"")+"#define HEXEN_SLIP 1\n"+shader_src;
        auto slip_ps=compile_custom(slip_src,"ps","ps_5_0",false,true,false);
        auto slip_cs=compile_custom(slip_src,"csProxy","cs_5_0",false,true,false);
        for(bool uma:{false,true}) {
            auto cs=uma?compile_custom(slip_src,"csProxy","cs_5_0",true,true,false):slip_cs;
            hexen::ProxyRouter::Stats stats;
            Dx12Hybrid g(a.Get(),d.Get(),ctx.Get(),crop_w,crop_h,vs_a.Get(),camera?ps_a.Get():slip_ps.Get(),queue.Get(),
                         false,false,cs.Get(),&stats,nullptr,320,192,384,224,sdd.Format,nullptr,
                         uma,true,false,false,mid_a.Get(),cs.Get(),camera?slip_ps.Get():nullptr);
            g.slip=std::make_unique<Dx12Hybrid::Slip>();
            g.split_proxy=true;
            auto retire=[&] {
                const auto deadline=GetTickCount64()+3000;
                while(g.retired()<g.serial && GetTickCount64()<deadline) Sleep(1);
                if(g.retired()<g.serial) throw std::runtime_error("DX12 fill replay timeout");
            };
            std::vector<__fp16> edit(zero_grid.size(),__fp16(.04f)),guide(zero_grid.size(),__fp16(.35f));
            for(size_t j=3;j<guide.size();j+=4) guide[j]=__fp16(1);
            for(int frame=0;frame<4;++frame) {
                g.router.state=frame%2?hexen::ProxyRouter::State::Compute:hexen::ProxyRouter::State::Graphics;
                Dx12Hybrid::Lease lease;
                if(!g.begin(src_tex.Get(),ox,oy,&lease)) throw std::runtime_error("Slipstream checkout");
                auto& slot=*lease.slot;
                Settings params{int(crop_w),int(crop_h),int(crop_w),int(crop_h),0,1,white,0};
                g.render(nullptr,params,Pose{},false,false,nullptr,nullptr,true);
                const bool fractional=camera && frame==1;
                g.render(ch_dir.Get(),params,Pose{0,0,fractional?0.f:1.f,1,0,0,1,0},true,frame>=2,edit.data(),guide.data(),false,nullptr,1);
                retire();
                for(UINT y=0;y<416;++y) for(UINT x=0;x<(y<192?320:384);++x)
                    if(std::memcmp(slot.mapped+y*g.compact_pitch+x*8,cs_bytes.data()+y*area_pitch+x*8,6))
                        throw std::runtime_error("Motion samples changed proxy RGB");
                if(g.read_motion(slot,10+33*frame).packed()) throw std::runtime_error("Static fill");
                std::vector<BYTE> original(g.pixels,g.pixels+size_t(g.stride)*crop_h);
                const slipstream::Prediction pred{frame%2?-2:2,1,frame<2?0x7fffu:0x7fe0u,0};
                g.slip->field.shifts.fill(slipstream::Camera::encode(float(pred.dx)+(fractional?.5f:0.f),float(pred.dy)));
                const bool layered=camera && frame==3;
                if(layered) for(int i=0;i<15;i++)
                    if(i%5>=2) g.slip->field.shifts[i]=slipstream::Camera::encode(6,1);
                g.fill(ch_dir.Get(),slot,camera ? pred.mask|0x8000 : pred.packed());
                check(lease.release(),"Slipstream lease");
                retire();
                for(int y=0;y<int(crop_h);++y) for(int x=0;x<int(crop_w);++x) {
                    auto nearLayer=[&](int px){return px*5/int(crop_w)>=2;};
                    int u=x-(layered && nearLayer(x)?6:pred.dx),v=y-pred.dy;
                    if(layered && nearLayer(x)!=nearLayer(u)) { u=x; v=y; }
                    auto usable=[&](int tx,int ty) {
                        return tx>=0 && tx<int(crop_w) && ty>=0 && ty<int(crop_h) &&
                            (pred.mask&(1u<<((tx*5/crop_w)+5*(ty*3/crop_h))));
                    };
                    if(fractional && usable(x,y) && usable(u,v) && usable(u-1,v)) {
                        auto pair=reinterpret_cast<const __fp16*>(original.data()+v*g.stride+8*(u-1));
                        auto pixel=reinterpret_cast<const __fp16*>(g.pixels+y*g.stride+8*x);
                        for(int c=0;c<3;c++) {
                            float ref=.5f*(float(pair[c])+float(pair[4+c]));
                            if(!(std::abs(float(pixel[c])-ref)<.001f*std::max(1.f,std::abs(ref)))) {
                                std::fprintf(stderr,"fractional (%d,%d) ch%d inputs %.6f %.6f expect %.6f got %.6f\n",
                                    x,y,c,float(pair[c]),float(pair[4+c]),ref,float(pixel[c]));
                                throw std::runtime_error("DX12 fractional projection");
                            }
                        }
                        continue;
                    }
                    if(!usable(x,y) || !usable(u,v) || (fractional && !usable(u-1,v))) { u=x; v=y; }
                    if(std::memcmp(original.data()+v*g.stride+8*u,g.pixels+y*g.stride+8*x,8))
                        throw std::runtime_error("DX12 projected pixel mismatch");
                }
            }
            if(g.grid_uploads!=1 || g.grid_reuses!=3) throw std::runtime_error("Unexpected grid copy");
            std::printf("Slipstream camera=%d UMA=%d: exact RGB and projected pixels, one grid upload\n",int(camera),int(uma));
        }
        }
    }

    // 2. Wide8 (HEXEN_WIDE_REFINE) +6 cell shift reach + hoisted vs unhoisted exact parity
    {
        auto check = Dx12Hybrid::check;
        ComPtr<ID3D11Device> d;
        ComPtr<ID3D11DeviceContext> ctx;
        ComPtr<ID3D12CommandQueue> queue;
        Dx12Hybrid::create_capture(d, ctx, queue);
        ComPtr<IDXGIDevice> dx;
        check(d.As(&dx), "w8 dxgi");
        ComPtr<IDXGIAdapter> a;
        check(dx->GetAdapter(&a), "w8 adapter");
        ComPtr<IDXGIFactory2> factory;
        check(a->GetParent(IID_PPV_ARGS(&factory)), "w8 factory");

        constexpr UINT w = 800, h = 512;
        auto [fw, fh] = aspect_fit(int(w), int(h), 384, 224);
        const int px_shift = int(std::lround(6.0 * double(w) / double(fw))); // +6 grid cells (> +-4, <= +-8)
        auto make_patch = [&](int sx_off) {
            std::vector<__fp16> img(size_t(w) * h * 4);
            for (UINT y = 0; y < h; ++y) {
                for (UINT x = 0; x < w; ++x) {
                    const size_t k = (size_t(y) * w + x) * 4;
                    const bool in_p = (int(x) >= 160 + sx_off && int(x) < 340 + sx_off && y >= 96 && y < 304);
                    if (in_p) {
                        const int lx = int(x) - sx_off, ly = int(y);
                        auto hash = [&](int ch) {
                            unsigned v = unsigned(lx * 37 + ly * 17 + ch * 53) * 2654435761u;
                            return 0.25f + 1.15f * float((v >> 20) & 255u) / 255.0f;
                        };
                        img[k + 0] = __fp16(hash(0));
                        img[k + 1] = __fp16(hash(1));
                        img[k + 2] = __fp16(hash(2));
                    } else {
                        img[k + 0] = __fp16(0.18f);
                        img[k + 1] = __fp16(0.22f);
                        img[k + 2] = __fp16(0.26f);
                    }
                    img[k + 3] = __fp16(1.0f);
                }
            }
            return img;
        };
        auto img0 = make_patch(0), img1 = make_patch(px_shift);
        D3D11_TEXTURE2D_DESC td{w, h, 1, 1, DXGI_FORMAT_R16G16B16A16_FLOAT, {1, 0},
                                D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0};
        D3D11_SUBRESOURCE_DATA sd0{img0.data(), w * 8u, 0}, sd1{img1.data(), w * 8u, 0};
        ComPtr<ID3D11Texture2D> tex0, tex1;
        check(d->CreateTexture2D(&td, &sd0, &tex0), "w8 t0");
        check(d->CreateTexture2D(&td, &sd1, &tex1), "w8 t1");

        // Unhoisted +-8 reference shader built from shipping +-4 code
        std::string unhoisted_src = shader_src;
        auto rep1 = [&](const std::string& from, const std::string& to) {
            size_t pos = unhoisted_src.find(from);
            if (pos == std::string::npos || unhoisted_src.find(from, pos + from.size()) != std::string::npos)
                throw std::runtime_error("Unhoisted anchor error: " + from);
            unhoisted_src.replace(pos, from.size(), to);
        };
        rep1("for(int i=-1;i<81;i++)", "for(int i=-1;i<289;i++)");
        rep1("i%9-4,i/9-4", "i%17-8,i/17-8");
        rep1("if(i==40) continue;", "if(i==144) continue;");

        auto vs_s = compile_custom(shader_src, "vs", "vs_5_0", false, false, false);
        auto ps_s = compile_custom(shader_src, "ps", "ps_5_0", false, false, false);
        auto cs_s = compile_custom(shader_src, "csProxy", "cs_5_0", false, false, false);
        auto vs_w = compile_custom(shader_src, "vs", "vs_5_0", false, false, true);
        auto ps_w = compile_custom(shader_src, "ps", "ps_5_0", false, false, true);
        auto vs_u = compile_custom(unhoisted_src, "vs", "vs_5_0", false, false, false);
        auto ps_u = compile_custom(unhoisted_src, "ps", "ps_5_0", false, false, false);

        auto build_grid_from = [&](ID3D11Texture2D* tex, std::vector<__fp16>& g_out, std::vector<__fp16>& e_out) {
            Dx12Hybrid g(a.Get(), d.Get(), ctx.Get(), w, h, vs_s.Get(), ps_s.Get(), queue.Get(),
                         false, false, cs_s.Get(), nullptr, nullptr, 320, 192, 384, 224);
            g.split_proxy = true;
            Dx12Hybrid::Lease l;
            if (!g.begin(tex, 0, 0, &l)) throw std::runtime_error("w8 grid begin");
            UINT slot = UINT(g.pending);
            g.render(nullptr, Settings{int(w), int(h), int(w), int(h), 0, 1, 2.0f, 0}, Pose{}, false, false, nullptr, nullptr, true);
            check(l.release(), "w8 grid lease");
            auto until = GetTickCount64() + 3000;
            while (g.retired() < g.serial && GetTickCount64() < until) Sleep(1);
            g_out.resize(size_t(384) * 224 * 4);
            e_out.assign(size_t(384) * 224 * 4, __fp16(0.0f));
            for (int y = 0; y < 224; ++y) {
                std::memcpy(g_out.data() + size_t(y) * 384 * 4, g.ring[slot].mapped + size_t(192 + y) * g.compact_pitch, 384 * 8);
                for (int x = 0; x < 384; ++x) {
                    const size_t o = (size_t(y) * 384 + x) * 4;
                    if (float(g_out[o + 0]) > 0.35f) {
                        e_out[o + 0] = __fp16(0.14f);
                        e_out[o + 2] = __fp16(-0.06f);
                    }
                    g_out[o + 3] = __fp16(1.0f);
                }
            }
        };
        std::vector<__fp16> g0, e0, g1, e1;
        build_grid_from(tex0.Get(), g0, e0);
        build_grid_from(tex1.Get(), g1, e1);

        auto run_reconstruct = [&](ID3DBlob* vblob, ID3DBlob* pblob, bool refine,
                                   const std::vector<__fp16>& ed, const std::vector<__fp16>& gd) {
            Dx12Hybrid g(a.Get(), d.Get(), ctx.Get(), w, h, vblob, pblob, queue.Get(),
                         false, false, nullptr, nullptr, nullptr, 320, 192, 384, 224);
            DXGI_SWAP_CHAIN_DESC1 sdsc{w, h, DXGI_FORMAT_R16G16B16A16_FLOAT, FALSE, {1, 0},
                                       DXGI_USAGE_RENDER_TARGET_OUTPUT, 3, DXGI_SCALING_STRETCH,
                                       DXGI_SWAP_EFFECT_FLIP_DISCARD, DXGI_ALPHA_MODE_IGNORE, 0};
            ComPtr<IDXGISwapChain1> ch;
            check(factory->CreateSwapChainForComposition(g.queue.Get(), &sdsc, nullptr, &ch), "w8 chain");
            Dx12Hybrid::Lease l;
            if (!g.begin(tex1.Get(), 0, 0, &l)) throw std::runtime_error("w8 rec begin");
            UINT slot = UINT(g.pending);
            g.render(ch.Get(), Settings{int(w), int(h), int(w), int(h), 0, 1, 2.0f, 0},
                     Pose{0, 0, 1.35f, 1.0f, 0, 0, 1, refine ? 3 : 2}, true, refine,
                     ed.data(), gd.data(), false, l.image.Get(), 1u);
            check(l.release(), "w8 rec lease");
            auto until = GetTickCount64() + 3000;
            while (g.retired() < g.serial && GetTickCount64() < until) Sleep(1);
            if (g.retired() < g.serial) throw std::runtime_error("w8 rec timeout");
            std::vector<__fp16> pix(size_t(w) * h * 4);
            for (UINT y = 0; y < h; ++y)
                std::memcpy(pix.data() + size_t(y) * w * 4, g.pixels + size_t(y) * g.stride, w * 8);
            std::vector<__fp16> flow;
            if (refine) flow = read_flow_2d(g, slot);
            return std::pair<std::vector<__fp16>, std::vector<__fp16>>{std::move(pix), std::move(flow)};
        };

        auto [fresh_pix, _f0] = run_reconstruct(vs_s.Get(), ps_s.Get(), false, e1, g1);
        auto [ship_pix, ship_flow] = run_reconstruct(vs_s.Get(), ps_s.Get(), true, e0, g0);
        auto [wide_pix, wide_flow] = run_reconstruct(vs_w.Get(), ps_w.Get(), true, e0, g0);
        auto [unhoist_pix, unhoist_flow] = run_reconstruct(vs_u.Get(), ps_u.Get(), true, e0, g0);

        int nz_wide = 0;
        size_t flow_diffs = 0;
        for (size_t i = 0; i < wide_flow.size(); i += 4) {
            if (std::abs(float(wide_flow[i])) > 1e-3f || std::abs(float(wide_flow[i + 1])) > 1e-3f) ++nz_wide;
            for (int c = 0; c < 4; ++c) flow_diffs += (wide_flow[i + c] != unhoist_flow[i + c]);
        }
        size_t pix_diffs = 0;
        double mae_ship = 0.0, mae_wide = 0.0;
        for (size_t i = 0; i < wide_pix.size(); ++i) {
            if (wide_pix[i] != unhoist_pix[i]) ++pix_diffs;
            if ((i & 3u) == 3u) continue;
            mae_ship += std::abs(double(float(ship_pix[i])) - double(float(fresh_pix[i])));
            mae_wide += std::abs(double(float(wide_pix[i])) - double(float(fresh_pix[i])));
        }
        mae_ship /= double(size_t(w) * h * 3);
        mae_wide /= double(size_t(w) * h * 3);
        if (nz_wide == 0 || !(mae_wide < mae_ship) || flow_diffs != 0 || pix_diffs != 0)
            throw std::runtime_error("Wide8 check failed: nz=" + std::to_string(nz_wide) +
                                     " mae_ship=" + std::to_string(mae_ship) +
                                     " mae_wide=" + std::to_string(mae_wide) +
                                     " flow_diffs=" + std::to_string(flow_diffs) +
                                     " pix_diffs=" + std::to_string(pix_diffs));
        std::printf("wide8 check: nz_flow=%d mae_ship=%.6f mae_wide=%.6f flow_diffs=%zu pix_diffs=%zu\n",
                    nz_wide, mae_ship, mae_wide, flow_diffs, pix_diffs);
    }
    return 0;
} catch (const std::exception &ex) {
    fprintf(stderr, "%s\n", ex.what());
    return 1;
}
