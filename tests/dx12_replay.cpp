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
int replay(bool direct, std::vector<BYTE>& expected, bool isolate=false, bool compute=false, bool alternate=false,bool resolve=false,bool pack=false,bool final_shader=false,bool switch_draw=false,bool uma_proxy=false,bool grid_ring=false,bool host_grid=false,bool discard=false,bool fit=false,bool compute_flow=false,bool defer_join=false) {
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
    auto compile = [uma_proxy, compact_g2_only, fit](const char *entry, const char *profile) {
        std::vector<D3D_SHADER_MACRO> defs;
        defs.push_back({"HEXEN_LIVE", "1"});
        if(fit && profile[0]=='p') defs.push_back({"HEXEN_DRAW_FIT","1"});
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
    auto flow_cs=(compute_flow && compute && !resolve)?compile("csFlow","cs_5_0"):ComPtr<ID3DBlob>{};
    auto final_ps=final_shader?compile("psFinal","ps_5_0"):ComPtr<ID3DBlob>{};
    hexen::ProxyRouter::Stats balance;
    Dx12Hybrid gpu(a.Get(), d.Get(), ctx.Get(), w, h, vs.Get(), ps.Get(),queue.Get(),false,isolate,cs.Get(),
                   alternate?&balance:nullptr,finish.Get(),320,192,384,224,Dx12Hybrid::kGridFmt,final_ps.Get(),
                   uma_proxy,grid_ring,host_grid,discard,nullptr,nullptr,nullptr,nullptr,false,false,false,false,flow_cs.Get());
    gpu.join_at_draw=defer_join;
    gpu.draw_fit=fit;
    if(fit) {
        // Neither the displayed pair nor unretired pairs may be recycled by
        // optional early packing, even when there are no other free slots.
        if(!gpu.pack_target(1)) return 31;
        const int active=gpu.active_pair;
        for(int k=0;k<int(gpu.slots);k++) if(k!=active) gpu.pairs[k].retired=gpu.retired()+1;
        if(gpu.pack_target(0,true) || gpu.active_pair!=active || gpu.pairs[active].version!=1) return 32;
        for(auto& pair:gpu.pairs) pair.retired=0;
        if(!gpu.pack_target(0,true) || gpu.active_pair==active) return 33;
        gpu.invalidate_grids();
        for(auto& pair:gpu.pairs) if(pair.direct_packed || pair.version) return 34;
    }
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
                           r[4]<=0 || r[5]<r[4] || r[7]+.25<r[5] || r[8]<r[7]) {
        std::fprintf(stderr,"DX12 replay timestamp order failed (compute=%d resolve=%d):",int(compute),int(resolve));
        for(double value:r) std::fprintf(stderr," %.6f",value);
        std::fprintf(stderr,"\n");
        return 12;
    }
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

    {
        Dx12Hybrid::Slot slots[3]{};
        auto choose=[&](UINT keep,UINT consumed) {
            return Dx12Hybrid::prefer_spare(2,keep,consumed,slots,5,7);
        };
        if(choose(0,7)!=2 || choose(4,7)!=0 || choose(4,2)!=1 || choose(4,0)!=2 ||
           choose(5,7)!=1 || choose(7,7)!=2) return 78;
        slots[0].done=6;
        slots[1].input=8;
        if(choose(4,7)!=2) return 79;
        slots[1].input=7;
        if(choose(4,7)!=1) return 80;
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
    // Compare every displacement, including the asymmetric tail, maximum
    // contrast, ties and each border. Avoid depending on final vote masks.
    uint32_t seed=7;
    for(int sample=0;sample<66;++sample) {
        slipstream::Patch a{},b{};
        if(sample==1) b.fill(255);
        if(sample>=2) for(auto* patch:{&a,&b}) for(auto& pixel:*patch) {
            seed=1664525u*seed+1013904223u;
            pixel=uint8_t(seed>>24);
        }
        slipstream::CameraCosts costs;
        slipstream::camera_costs(a,b,costs);
        for(int i=0;i<289;++i)
            if(costs[i]!=slipstream::sad(a,b,i%17-8,i/17-8))
                throw std::runtime_error("Camera cost mismatch");
    }
    // Fused RGB unpack and standalone scoring must agree across the split
    // between the two stacked grids and both alternating camera buffers.
    {
        Dx12Hybrid::Slip slip;
        for(int n=0;n<2;n++) {
            slip.motion.index=n;
            for(int y=0;y<288;++y) for(int x=0;x<160;++x) {
                auto& layer=y<96 ? slip.motion.frames[n] : y<192 ? slip.field.mid[n] : slip.field.coarse[n];
                auto* expected=&layer[(y/32%3)*5+x/32][(y%32)*32+x%32];
                if(slip.guide_row(y,x/32)+x%32!=expected)
                    throw std::runtime_error("Fused camera guide offset");
            }
        }
    }
    // Cover negative fractions and both axes against a scalar reference.
    {
        slipstream::Patch a{},b{};
        for(auto* patch:{&a,&b}) for(auto& pixel:*patch) {
            seed=1664525u*seed+1013904223u;
            pixel=uint8_t(seed>>24);
        }
        for(int dy=-16;dy<=16;++dy) for(int dx=-16;dx<=16;++dx) {
            unsigned ref=0;
            for(int y=8;y<24;y+=2) for(int x=8;x<24;++x) {
                int u=2*x-dx,v=2*y-dy;
                auto row=[&](int j){ return (b[32*j+u/2]+b[32*j+(u+1)/2]+1)/2; };
                int sample=(row(v/2)+row((v+1)/2)+1)/2;
                ref+=std::abs(int(a[32*y+x])-sample);
            }
            if(slipstream::phase_sad(a,b,dx,dy)!=ref)
                throw std::runtime_error("Camera fractional cost mismatch");
        }
    }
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
    // Equal source steps on uneven capture ticks. The observer may find
    // additional support, but must leave the original display mask alone.
    {
        slipstream::Camera clock;
        slipstream::Predictor history;
        using A=slipstream::MotionAudit;
        A audit{};
        auto observe=[&](double t,int offset) {
            for(int i=0;i<15;++i) for(int y=0;y<32;++y) for(int x=0;x<32;++x) {
                unsigned h=unsigned(x+256-offset+257*y+65537*i)*0x7feb352du;
                history.current()[i][y*32+x]=i<5 ? 80 : uint8_t(((h^(h>>16))*0x846ca68bu)>>24);
            }
            return clock.advance(history,t,&audit,true);
        };
        observe(1,0);
        observe(26,6);
        if(observe(66,12).packed() || audit.clock[A::Verified]!=1 ||
           audit.regions[A::Stationary]!=5 || audit.regions[A::Acceleration]!=10)
            throw std::runtime_error("Uneven capture timing evidence");
        if(observe(91,6).packed() || observe(131,6).packed() || audit.clock[A::Verified]!=1)
            throw std::runtime_error("Clock probe accepted a reversal or stop");
    }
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
    // Two stepped layers can support their tips. No single-vector
    // substitution or extrapolation through a missing patch is allowed.
    {
        slipstream::Camera depth;
        depth.depth=true;
        slipstream::Predictor input;
        std::array<slipstream::Flow,15> votes{};
        for(int i=5;i<15;i++) {
            const bool fast=(i%5<2)!=(i>=10);
            votes[i]={fast?12.f:5.f,0,true,fast};
        }
        if(depth.consensus(votes).support>=10 || depth.layer_mask(votes,votes)!=0x7fe0)
            throw std::runtime_error("Stepped layer support");
        auto broken=votes;
        broken[7]={};
        if(depth.layer_mask(broken,broken)&(3u<<10))
            throw std::runtime_error("Layer crossed a missing match");
        broken=votes;
        broken[7].x=-5;
        if(depth.layer_mask(votes,broken)&(3u<<10))
            throw std::runtime_error("Layer crossed a prior reversal");
        for(int frame=0;frame<5;++frame) {
            for(int i=0;i<15;++i) for(int y=0;y<32;++y) for(int x=0;x<32;++x) {
                auto pixel=[&](int step) {
                    unsigned h=unsigned(x+256-step*frame+257*y+65537*i)*0x7feb352du;
                    return uint8_t(((h^(h>>16))*0x846ca68bu)>>24);
                };
                input.current()[i][32*y+x]=pixel(int(votes[i].x));
                depth.mid[input.index][i][32*y+x]=pixel(votes[i].wide?3:0);
            }
            auto p=depth.advance(input,10+33.*frame);
            if(frame<2 && p.packed()) throw std::runtime_error("Premature layer prediction");
            if(frame<2) continue;
            if(!depth.used_layers || p.packed()!=0x2ffe0u || p.support!=10)
                throw std::runtime_error("Layer acceptance");
            for(int i=0;i<15;++i)
                if(depth.shifts[i]!=depth.encode(.5f*votes[i].x,0))
                    throw std::runtime_error("Layer velocity changed");
        }
        if(depth.advance(input,500).packed()) throw std::runtime_error("Stale layered motion");
    }
    {
        using Camera=slipstream::Camera;
        using Flow=slipstream::Flow;
        Flow two{2,0,true,false},four{4,0,true,false},six{6,0,true,false};
        if(!Camera::consistent(two,four,six,33,33,33) ||
           !Camera::consistent({3,0,true,false},four,{5,0,true,false},24,32,40) ||
           Camera::consistent(two,four,two,33,33,33) ||
           Camera::consistent(two,four,{-6,0,true,false},33,33,33) ||
           Camera::consistent(two,{},six,33,33,33))
            throw std::runtime_error("Acceleration clock or discontinuity");
        slipstream::PollWindow window;
        for(int k=0;k<5;k++) if(window.update(33,20,1,false))
            throw std::runtime_error("Polling before sustained headroom");
        if(!window.update(33,20,1,false) || !window.update(33,26,1,false) ||
           window.update(33,20,1,true) || window.update(33,20,1,false))
            throw std::runtime_error("Polling hysteresis or motion veto");
        for(int k=0;k<6;k++) window.update(33,20,1,false);
        if(window.update(33,20,10,false) || window.update(16,5,0,false))
            throw std::runtime_error("Polling across a late pickup or cadence change");
    }
    // A three-interval ramp changes velocity too quickly for either
    // stationary-velocity tracker. Preserve the first row as a fixed HUD.
    {
        using A=slipstream::MotionAudit;
        for(bool corrupt:{false,true}) {
            slipstream::Camera camera;
            camera.acceleration=camera.tracking=true;
            slipstream::Predictor source;
            A audit;
            constexpr int displacement[]={0,2,6,12};
            for(int f=0;f<4;++f) {
                for(int i=0;i<15;++i) for(int y=0;y<32;++y) for(int x=0;x<32;++x) {
                    const int pos=i<5?0:displacement[f];
                    unsigned h=unsigned(x+256-pos+257*y+65537*i)*0x7feb352du;
                    auto v=uint8_t(((h^(h>>16))*0x846ca68bu)>>24);
                    // For a +6 forward shift the search never reads the
                    // rightmost 6 columns of the prior center. Corrupt them
                    // after the previous interval to isolate reverse rejection.
                    if(corrupt && i==7 && f==3 && x>=18 && x<24)
                        source.frames[1-source.index][i][32*y+x]^=255;
                    source.current()[i][32*y+x]=v;
                }
                auto p=camera.advance(source,1+33.*f,&audit);
                if(f<3 && p.packed()) throw std::runtime_error("Premature ramp fill");
                if(f==3 && !corrupt) {
                    if(p.packed()!=0x2ffe0u || audit.accel[A::TimedWins]!=1)
                        throw std::runtime_error("Acceleration recovery missing");
                    for(int i=0;i<15;++i) if(camera.shifts[i]!=camera.encode(i<5?0.f:3.f,0))
                        throw std::runtime_error("Ramp changed current motion");
                }
                if(f==3 && corrupt && (p.packed() || audit.accel[A::BackPassed]!=9))
                    throw std::runtime_error("Acceleration failed reverse veto");
            }
            if(camera.advance(source,900,&audit).packed() || camera.older_dt)
                throw std::runtime_error("Stale acceleration");
        }
    }
    // Exact perspective yaw + roll in patch units, plus a fixed HUD,
    // too much occlusion, a direction reversal and a broken time history.
    {
        using A=slipstream::MotionAudit;
        using Camera=slipstream::Camera;
        for(int mode=0;mode<5;++mode) {
            Camera c;
            c.tracking=c.acceleration=c.perspective=true;
            slipstream::Predictor input;
            A counts{};
            for(int f=0;f<=3;++f) {
                for(int i=0;i<15;++i) {
                    const int u=i%5-2,v=i/5-1;
                    const bool held=(mode==1 && i<4) || (mode==2 && i<5);
                    const int sx=held?0:mode==4?4:2+u*u-2*v,sy=held||mode==4?0:u*v+2*u;
                    const int step=mode==3 && f>=2?2-f:f;
                    for(int y=0;y<32;++y) for(int x=0;x<32;++x) {
                        unsigned h=unsigned(256+x-step*sx+257*(256+y-step*sy)+65537*i)*0x7feb352du;
                        input.current()[i][32*y+x]=uint8_t(((h^(h>>16))*0x846ca68bu)>>24);
                    }
                }
                auto result=c.advance(input,1+33.*f,&counts);
                if(f<2 || mode==2 || (mode==3 && f==2)) {
                    if(result.packed()) throw std::runtime_error("Unsafe perspective prediction");
                    continue;
                }
                if(mode==4) {
                    if(result.packed()!=0xffffu || c.perspective_mask || counts.lens[A::Eligible])
                        throw std::runtime_error("Changed ordinary pan");
                    continue;
                }
                // Region 12 is the stationary center of rotation.
                unsigned mask=mode==1?0x6ff0u:0x6fffu;
                if(result.packed()!=(0x28000u|mask) || c.perspective_mask!=mask)
                    throw std::runtime_error("Perspective support mode="+std::to_string(mode)+" mask="+
                        std::to_string(c.perspective_mask)+" ordinary="+std::to_string(c.base_support));
                for(int i=0;i<15;++i) {
                    const int u=i%5-2,v=i/5-1;
                    const float step=mode==3?-.5f:.5f;
                    if(c.shifts[i]!=((mask&(1u<<i))?Camera::encode(step*(2+u*u-2*v),step*(u*v+2*u)):0))
                        throw std::runtime_error("Perspective shift mismatch");
                }
            }
            if(mode==1) {
                const auto before=c.prior;
                input.current()[7].fill(0);
                c.searched=c.verified_bits=0;
                if(c.perspective_support(c.prior,before,input,1-input.index,0,&counts))
                    throw std::runtime_error("Perspective accepted disocclusion");
            }
            if(c.advance(input,600,&counts).packed() || c.perspective_mask)
                throw std::runtime_error("Perspective stale history");
        }
    }
    // Load 24 uses a fixed top row and the quantized center shifts below.
    // Compare every shader constant, including zero shifts under the HUD.
    {
        using A=slipstream::MotionAudit;
        using Camera=slipstream::Camera;
        Camera c;
        c.tracking=c.acceleration=c.perspective=true;
        slipstream::Predictor input;
        A audit{};
        for(int f=0;f<5;++f) {
            for(int i=0;i<15;++i) {
                int u=i%5-2,v=i/5-1;
                int dx=i<5?0:2+u*u-2*v+u,dy=i<5?0:u*v+2*u+v;
                for(int y=0;y<32;++y) for(int x=0;x<32;++x) {
                    unsigned h=unsigned(x+256+dx*f+257*(y+256+dy*f)+65537*i)*0x7feb352du;
                    input.current()[i][32*y+x]=uint8_t(((h^(h>>16))*0x846ca68bu)>>24);
                }
            }
            auto p=c.advance(input,1+33.*f,&audit);
            if(f<2) continue;
            if(p.packed()!=0x2ffe0u || !c.perspective_mask)
                throw std::runtime_error("Unexpected load 24 coverage");
            for(int i=0;i<15;++i) {
                int u=i%5-2,v=i/5-1;
                auto expected=i<5?0u:Camera::encode(-.5f*(2+u*u-2*v+u),-.5f*(u*v+2*u+v));
                if(c.shifts[i]!=expected) throw std::runtime_error("Wrong load 24 displacement");
            }
        }
        // Every possible 5x3 mask, including the two ends of each row.
        for(unsigned mask=0;mask<32768;++mask) {
            unsigned keep=0;
            for(int i=0;i<15;++i) if(mask&(1u<<i)) {
                int neighbors=0;
                for(int j=0;j<15;++j)
                    if((mask&(1u<<j)) && i!=j && std::abs(i%5-j%5)<=1 && std::abs(i/5-j/5)<=1)
                        ++neighbors;
                if(neighbors>=2) keep|=1u<<i;
            }
            if(Camera::neighborhood(mask)!=keep) throw std::runtime_error("Neighborhood wrap");
        }
        // Load 25. Keep the top row still, change speed on two interior
        // tiles. Require both measured intervals and exact local shifts.
        for(int test=0;test<5;++test) {
            Camera d;
            d.tracking=d.acceleration=d.perspective=true;
            d.variable_depth=test!=1;
            slipstream::Predictor guides;
            for(int f=0;f<3;++f) {
                std::array<unsigned,15> expected{};
                for(int i=0;i<15;++i) {
                    const int u=i%5-2,v=i/5-1;
                    const int twice=i<5 || (test==2 && i==7)?0:i==6?4:i==8?3:2;
                    const int dx=(2+u*u-2*v+u)*twice/2,dy=(u*v+2*u+v)*twice/2;
                    const int t=test==3 && f==2?0:f;
                    expected[i]=twice?Camera::encode(-.5f*dx,-.5f*dy):0;
                    for(int y=0;y<32;++y) for(int x=0;x<32;++x) {
                        unsigned h=unsigned(x+256+dx*t+257*(y+256+dy*t)+65537*i)*0x7feb352du;
                        guides.current()[i][32*y+x]=uint8_t(((h^(h>>16))*0x846ca68bu)>>24);
                    }
                }
                auto result=d.advance(guides,test==4 && f==2?500:1+33.*f,nullptr);
                if(!test && f==2) {
                    if(result.packed()!=0x2ffe0u || d.depth_mask!=0x7fe0 || d.perspective_mask)
                        throw std::runtime_error("Missing depth coverage "+std::to_string(result.packed()));
                    for(int i=0;i<15;++i) if(expected[i]!=d.shifts[i])
                        throw std::runtime_error("Depth shift mismatch");
                } else if(result.packed() || d.depth_mask) throw std::runtime_error("Unsafe depth "+std::to_string(test));
            }
        }
        const auto searches=audit.lens[A::Search];
        if(!c.perspective_support(c.prior,c.prior,input,1-input.index,0,&audit) ||
           searches!=audit.lens[A::Search] || audit.lens[A::Reused]!=10)
            throw std::runtime_error("Repeated a completed inverse search");
        // Vary apparent speed by depth while retaining the measured heading.
        // This is diagnostic only, with no projection or acceptance change.
        std::array<slipstream::Flow,15> depth{};
        for(int i=0;i<15;i++) {
            const float u=Camera::Lens::x(i),v=Camera::Lens::y(i);
            const float k=(i==0 || i==14)?1.f:(i&1)?.60f:1.65f;
            depth[i]={k*(3+u*u*.75f-2*v),k*(.75f*u*v+2*u),true,false};
        }
        if(Camera::perspective_fit(depth,depth,0x7fff) ||
           Camera::perspective_fit(depth,depth,0x7fff,nullptr,true)!=0x7fff)
            throw std::runtime_error("Depth diagnostic failed to isolate speed variation");
        const auto saved=c.shifts;
        c.probe_scale=true;
        c.prior=depth;
        c.searched=c.verified_bits=0;
        if(c.perspective_support(depth,depth,input,1-input.index,0,&audit) ||
           !audit.scaled[0] || c.shifts!=saved)
            throw std::runtime_error("Depth observer changed a displayed shift");
    }
    // Learned speeds must survive a short occlusion without applying the
    // hidden layer or inventing motion on the first sample of a crossing.
    {
        using Camera=slipstream::Camera;
        Camera::Region region{};
        slipstream::Flow slow{4,0,true,false},fast{12,0,true,true};
        for(int k=0;k<3;++k) {
            if(region.update(slow,false).valid || region.update(fast,false).valid)
                throw std::runtime_error("Alternating layers must abstain");
        }
        if(!region.slow.hits || !region.fast.hits || region.slow.center.x!=4 || region.fast.center.x!=12)
            throw std::runtime_error("History mixed foreground and background");
        if(region.update(slow,false).valid || region.update(slow,false).x!=4)
            throw std::runtime_error("Wrong layer on reappearance");
        if(region.update({},false).valid || region.update({},true).valid ||
           region.slow.hits || region.fast.hits)
            throw std::runtime_error("Stationary patch must clear tracks");
        for(int k=0;k<3;++k) region.update(slow,false);
        if(region.update({-4,0,true,false},false).valid)
            throw std::runtime_error("Reversal reused track");
        for(int k=0;k<6;++k) region.update({},false);
        if(region.slow.hits || region.fast.hits) throw std::runtime_error("Expired track");

        Camera tracks;
        tracks.tracking=true;
        slipstream::MotionAudit stats;
        slipstream::Predictor input;
        for(int f=0;f<6;++f) {
            for(int i=0;i<15;++i) for(int y=0;y<32;++y) for(int x=0;x<32;++x) {
                auto pixel=[&](int step) {
                    unsigned h=unsigned(x+256-step*f+257*y+65537*i)*0x7feb352du;
                    return uint8_t(((h^(h>>16))*0x846ca68bu)>>24);
                };
                const bool fast=(i%5<2)!=(i>=10);
                input.current()[i][32*y+x]=pixel(i<5?0:fast?12:5);
                tracks.mid[input.index][i][32*y+x]=pixel(fast?3:0);
            }
            const auto p=tracks.advance(input,1+33.*f,&stats);
            if(f<3 ? (tracks.used_layers || p.support>=10) : p.packed()!=0x2ffe0u)
                throw std::runtime_error("Incorrect track motion at "+std::to_string(f)+" mask "+
                    std::to_string(p.packed())+" base "+std::to_string(tracks.base_support)+
                    " mature "+std::to_string(stats.tracks[slipstream::MotionAudit::Regions])+
                    " reverse "+std::to_string(stats.tracks[slipstream::MotionAudit::Passed]));
            if(f>=3) for(int i=5;i<15;++i)
                if(tracks.shifts[i]!=Camera::encode((i%5<2)!=(i>=10)?6.f:2.5f,0))
                    throw std::runtime_error("Cross-layer shift");
        }
        // Drop one reverse match from an otherwise supported ten-region
        // field. The eligibility mask must change without erasing prior.
        const auto saved=tracks.prior[7];
        input.current()[7].fill(0);
        if(!saved.valid || tracks.tracked(input,1-input.index,0,31,nullptr).packed() ||
           !tracks.prior[7].agrees(saved,1,0))
            throw std::runtime_error("Invalid tracked reverse support or damaged prior");
        if(stats.tracks[slipstream::MotionAudit::Recovered]!=3 ||
           tracks.advance(input,600,&stats).packed() || tracks.history[7].slow.hits)
            throw std::runtime_error("Stale track");
    }
    // Same camera heading, varying parallax. Local velocity is never
    // replaced by a layer mean. Reverse evidence at a disocclusion fails.
    {
        slipstream::Camera depth;
        depth.depth=depth.parallax=true;
        slipstream::Predictor input;
        const int speed[]={0,0,0,0,0,2,5,8,3,7,6,3,5,8,2};
        for(int frame=0;frame<=2;++frame) {
            for(int i=0;i<15;++i) for(int y=0;y<32;++y) for(int x=0;x<32;++x) {
                unsigned h=unsigned(x+256-speed[i]*frame+257*y+65537*i)*0x7feb352du;
                input.current()[i][32*y+x]=uint8_t(((h^(h>>16))*0x846ca68bu)>>24);
            }
            auto p=depth.advance(input,10+frame*33.);
            if(frame<2 && p.packed()) throw std::runtime_error("Parallax warmup");
            if(frame==2 && (!depth.used_reverse || p.packed()!=0x2ffe0u || depth.inverse_valid!=10))
                throw std::runtime_error("Parallax camera");
        }
        for(int i=0;i<15;++i) if(depth.shifts[i]!=depth.encode(.5f*speed[i],0))
            throw std::runtime_error("Parallax projection");
        auto prev=depth.prior;
        input.frames[1][5].fill(0);
        if(depth.layers(prev,prev,input,0,0).packed()) throw std::runtime_error("Invalid reverse support");
        if(depth.heading(prev[5],{-3,0,true}) || depth.heading(prev[5],{2,1,true}))
            throw std::runtime_error("Parallax unrelated motion");
    }
    // Half-steps rejected by the integer residual test. The top row
    // is a stationary HUD. Both original and refined votes use one input.
    camera={};
    camera.refine=true;
    for(int scale:{1,4,8}) for(int sign:{-1,1}) {
        m.reset();
        auto fractional_pan=[&](int frame,int phase,bool stripes=false) {
            for(int k=0;k<15;++k) for(int y=0;y<32;++y) for(int x=0;x<32;++x) {
                const double u=x-(k<5 ? 0. : sign*3.5*phase);
                const uint8_t v=uint8_t(std::lround(stripes ? 120+55*std::cos(u*1.57079632679) :
                     120+43*std::sin(.89*u+.31*y)+26*std::cos(.16*u-.83*y)
                         +19*std::sin(.41*u-.27*y+.15*k)+20*std::cos(.71*y+.37*u)));
                int pos=32*y+x;
                m.current()[k][pos]=scale==1 ? v : uint8_t(k<5 ? 40 : 50+phase*9);
                camera.mid[m.index][k][pos]=scale==4 ? v : 0;
                camera.coarse[m.index][k][pos]=scale==8 ? v : 0;
            }
            return camera.advance(m,1+33.*frame);
        };
        if(fractional_pan(0,0).packed() || fractional_pan(1,1).packed())
            throw std::runtime_error("Fractional history");
        auto p=fractional_pan(2,2);
        if(p.mask!=0xffe0 || camera.base_support>=10)
            throw std::runtime_error("Fractional motion or HUD "+std::to_string(scale)+" "+std::to_string(p.support)+" "+std::to_string(camera.base_support));
        for(int k=5;k<15;++k)
            if(camera.shifts[k]!=slipstream::Camera::encode(sign*1.75f*scale,0))
                throw std::runtime_error("Fractional velocity");
        if(fractional_pan(3,1).packed() || fractional_pan(4,1).packed() ||
           fractional_pan(5,2,true).packed() || fractional_pan(6,3,true).packed() ||
           fractional_pan(7,4,true).packed()) throw std::runtime_error("Fractional reversal, stop, cut or repeat");
    }
    const double due=slipstream::deadline(0,.5,33.33,8.333);
    if(due<17 || due>19 || slipstream::deadline(0,10,16.67,8.333)>13)
        throw std::runtime_error("Slipstream scheduling");
    using Window=slipstream::DisplayWindow;
    using Reason=Window::Reason;
    {
        Window w;
        w.period=1000./120; w.ticks=4; w.good=2;
        for(bool fenced:{false,true}) for(int i=0;i<6;i++) {
            w.fence_schedule(fenced ? 38 : 18);
            w.steady=i;
            if(w.prime_camera(33.33)!=(i==3 || (i==4 && fenced)) || w.prepare()!=(i>=3) || w.prime_camera(16.67))
                throw std::runtime_error("History acquisition changed presentation");
        }
        w.steady=3;
        w.pending=true;
        if(w.prime_camera(33.33)) throw std::runtime_error("Prime under pressure");
        w.pending=false; w.rest=1;
        if(w.prime_camera(33.33)) throw std::runtime_error("Prime during rest");
    }
    {
        using P=slipstream::PlacementGuard;
        P p;
        p.arm(0xffffffffu,0xfffffffeu);
        if(p.observe(0xfffffffeu,0xfffffffeu)!=P::None || p.observe(0xffffffffu,0)!=P::None ||
           p.observe(0,2)!=P::Centered || p.observe(0,2)!=P::None)
            throw std::runtime_error("Placement wrap");
        p.arm(8,10);
        if(p.observe(9,14)!=P::Unknown || p.strikes) throw std::runtime_error("Missed observation");
        for(int n:{15,30,60,60}) {
            for(int i=0;i<3;++i) {
                p.arm(8,10);
                p.observe(8,13);
                if(p.observe(9,14)!=P::Uneven) throw std::runtime_error("Uneven spacing");
            }
            for(int i=0;i<n;++i) if(!p.skip()) throw std::runtime_error("Short cooldown");
            if(p.skip()) throw std::runtime_error("Long cooldown");
        }
        p.arm(8,10);
        p.observe(8,12);
        if(p.observe(9,14)!=P::Centered || p.level) throw std::runtime_error("Did not rearm");
    }
    for(bool allow:{false,true}) {
        constexpr double tick=1000./120;
        Window w;
        uint32_t id=1;
        double t=10;
        Window::Reason r{};
        for(int i=0;i<14;++i) {
            r=w.observe(t,5*tick,tick,true,id,5*id,true,true,allow);
            w.submitted(++id,t);
            t+=5*tick;
        }
        if((r==Window::Reason::Ready)!=allow) throw std::runtime_error("24 FPS opt-in");
        if(allow && std::abs(w.target(0,1,5*tick,true)-1-2.13*tick)>.001)
            throw std::runtime_error("24 FPS deadline");
        using G=slipstream::Governor;
        G g;
        slipstream::Budget b;
        auto plan=[&](double watts){ return g.plan(b,w,1,watts,4500,5000,false,5*tick,18,allow); };
        if(plan(38).guides!=allow) throw std::runtime_error("24 FPS plan");
        w.good=1; w.penalty=3;
        auto d=plan(39);
        if(d.guides!=allow || d.fuse || d.state!=G::Recovery)
            throw std::runtime_error("Slow guide prewarm");
        w.pending=true;
        if(plan(39).guides) throw std::runtime_error("Prewarm under GPU load");
        w.pending=false;
        if(plan(45).guides || plan(43).state!=G::Power || G::hold(1,45,4500,5000,false)!=G::Ceiling ||
           G::hold(1,41,4500,5000,true)!=G::Thermal || G::hold(1,39,2000,5000,false)!=G::Telemetry)
            throw std::runtime_error("Slow guide ignored power veto");
    }
    for(int scenario=0;scenario<12;++scenario) {
        Window w;
        constexpr double tick=1000./120;
        double t=100;
        uint32_t id=0xfffffff3u,refresh=0xffffffe7u;
        int prev=2;
        auto step=[&](int ticks,int source,bool valid=true) {
            t+=ticks*tick;
            refresh+=prev;
            prev=ticks;
            const auto r=w.observe(t,source*tick,tick,valid,id,refresh,true,scenario!=1);
            w.submitted(++id,t);
            return r;
        };
        for(int i=0;i<12;++i) step(2,2);
        if(scenario==11) { w.submitted(++id,t+tick); ++prev; }
        const bool callback_only=scenario==8;
        if(step(3,callback_only?2:3)==Reason::Ready) throw std::runtime_error("Filled a late capture");
        if(scenario==11) {
            // At the catch-up a recently shown fill can still be the last
            // confirmation. Re-reading it must never count as progress.
            const auto last=w.last_seen;
            if(w.observe(t+tick,tick,tick,true,id-1,refresh,true,true)==Reason::Ready ||
               !w.rejoining || w.good || w.last_seen!=last)
                throw std::runtime_error("Catch-up baseline counted as progress");
            if(w.observe(t+3*tick,2*tick,tick,true,id-1,refresh,true,true)==Reason::Ready || w.rejoining)
                throw std::runtime_error("Repeated feedback after catch-up");
            continue;
        }
        if(scenario==9 || scenario==10) {
            const auto r=w.observe(t+tick,tick,tick,true,scenario==9?id-1:id,refresh+8,true,true);
            if(r==Reason::Ready || w.rejoining) throw std::runtime_error("Stale or delayed catch-up feedback");
            continue;
        }
        w.pending=scenario==2;
        if(step(scenario==3?2:1,callback_only || scenario==4?2:1,scenario!=5)==Reason::Ready)
            throw std::runtime_error("Filled a catch-up capture");
        w.pending=false;
        if(scenario>=1 && scenario<=5) {
            if(w.rejoining || w.prime(2*tick)) throw std::runtime_error("Untrusted delay recovery");
            continue;
        }
        if(!w.prime(2*tick) || w.prime(tick) || w.reserve(id,id-1,t+tick))
            throw std::runtime_error("Recovery warm-up guard");
        if(scenario==6 || scenario==7) {
            w.pending=scenario==6;
            if(step(2,2,scenario!=7)==Reason::Ready || w.rejoining)
                throw std::runtime_error("Did not cancel recovery");
            continue;
        }
        if(step(2,2)==Reason::Ready || !w.prime(2*tick) || step(2,2)==Reason::Ready ||
           !w.prepare() || w.prime(2*tick) || step(2,2)!=Reason::Ready || !w.reserve(id,id-1,t+tick))
            throw std::runtime_error("Expected third clean capture to qualify");
        if(step(3,3)==Reason::Ready || step(1,1)==Reason::Ready || w.rejoining)
            throw std::runtime_error("Repeated jitter treated as isolated");
    }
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
        const auto at=t-ticks*8.;
        if(w.reserve(id,id-1,at+8.5)!=(ticks==2) || w.reserve(id,id-1,at+7.9) ||
           w.reserve(id,id,at+8.5) || w.reserve(id,id-3,at+8.5) || w.reserve(id,id-1,at+12.))
            throw std::runtime_error("Predictive slot bounds");
        w.pending=true;
        if(w.reserve(id,id-1,at+8.5)) throw std::runtime_error("Reserved over pending real");
        w.pending=false;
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
    {
        using G=slipstream::Governor;
        G gov;
        slipstream::Budget b;
        Window w;
        w.steady=w.good=8; w.ticks=2; w.period=8.333;
        auto plan=[&](int stamp,double watts,double dt=16.666,bool hot=false,int ac=1) {
            return gov.plan(b,w,ac,watts,stamp,5000,hot,dt,17);
        };
        auto fast=plan(4000,24);
        auto fuse=[&](double work) { return gov.plan(b,w,1,24,4000,5000,false,16.666,work).fuse; };
        if(!fast.guides || fast.fuse || fast.economy || !fuse(10) || !fuse(13) ||
           fuse(15) || fuse(13) || fuse(0) || plan(4000,24,8).guides)
            throw std::runtime_error("Two-tick governor");
        w.ticks=4;
        for(int i=0;i<8;i++) plan(4000,26,33.333);
        auto slow=plan(4000,26,33.333);
        if(!slow.guides || slow.fuse || !slow.economy) throw std::runtime_error("Cruise slack");
        if(std::abs(w.target(0,1,33.333,true,true)-1-1.42*w.period)>.001 ||
           w.target(0,1,33.333,true,true)>=w.target(0,1,33.333,true) ||
           w.reserve(3,2,21)) throw std::runtime_error("Loaded target needs real confirmation");
        // The 120 Hz clock can delay a fill to a better phase, but only
        // within one interval's slack and only on a fresh four-tick timeline.
        {
            slipstream::DisplayWindow p;
            p.ticks=4;
            p.period=1000./120;
            auto wake=[&](double sync, double lead=1.25) {
                return p.phase_target(99,100,117.75,sync,lead);
            };
            if(std::abs(wake(97)-120.75)>.001 || std::abs(wake(97,-.25)-122.25)>.001 ||
               wake(0)!=117.75 || wake(20)!=117.75 || wake(101)!=117.75 ||
               p.phase_target(95,100,117.75,97,1.25)!=117.75)
                throw std::runtime_error("Unsafe Framewarp phase target");
            p.steady=5;
            p.good=3;
            if(p.fence_schedule(18) || p.fence_schedule(29) || !p.fence_schedule(30) ||
               !p.fence_schedule(26) || p.fence_schedule(25.9) || p.fence_schedule(29.9) ||
               !p.fence_schedule(34) || p.fence_schedule(0) || p.fence_schedule(27))
                throw std::runtime_error("Unexpected Framewarp pressure band");
            if(std::abs(p.next_confirmation(100,103,97)-(97+p.period+.75))>.001 ||
               p.next_confirmation(100,103,110) || p.next_confirmation(100,103,10))
                throw std::runtime_error("Invalid DXGI confirmation phase");
            p.seen=UINT32_MAX;
            p.submitted(UINT32_MAX,66.67);
            p.submitted(0,100.);
            if(!p.reserve_protected(0,UINT32_MAX,109,33.33) ||
               p.reserve_protected(0,UINT32_MAX-1,109,33.33) ||
               p.reserve_protected(0,UINT32_MAX,118,33.33) ||
               p.reserve_protected(0,UINT32_MAX,109,16.67) ||
               p.reserve_protected(0,0,109,33.33))
                throw std::runtime_error("Invalid protected reservation");
            if(p.retry_confirmation(0,UINT32_MAX,109,33.33,108.5)!=110 ||
               p.retry_confirmation(0,UINT32_MAX,111,33.33,108.5) ||
               p.retry_confirmation(0,UINT32_MAX,116,33.33,116) ||
               p.retry_confirmation(0,UINT32_MAX-1,109,33.33,108.5) ||
               p.retry_confirmation(0,UINT32_MAX,109,16.67,108.5))
                throw std::runtime_error("Unsafe protected ID retry");
            if(!p.protect_real(33.34) || p.protect_real(16.66) || p.protect_real(41.67))
                throw std::runtime_error("Wrong real protection cadence");
            p.pending=true;
            if(p.protect_real(33.34)) throw std::runtime_error("Pending protection");
            if(wake(97)!=117.75) throw std::runtime_error("Pending phase");
            p.pending=false;
            p.ticks=2;
            if(wake(97)!=117.75) throw std::runtime_error("Changed two-tick phase");
        }
        w.pending=true;
        if(plan(4000,26,33.333).state!=G::Recovery) throw std::runtime_error("Real draw pressure");
        w.pending=false;
        if(plan(4000,45).state!=G::Power || plan(4100,38).state!=G::Power ||
           plan(4100,38).state!=G::Power || plan(4200,38).state!=G::Recovery ||
           plan(4300,24,33,false,0).state!=G::Power || plan(1500,15).state!=G::Power ||
           plan(4500,20,33,true).state!=G::Power)
            throw std::runtime_error("Power sample hysteresis");
    }
    {
        // DXGI reports the preceding real frame at decision time. Replay a
        // steady synthetic clock across Present ID and vblank wraparound.
        // This tests admission capacity only, not hardware presentation.
        Window w;
        slipstream::Governor gov;
        slipstream::Budget b;
        const double tick=1000./120;
        uint32_t id=0xfffffff0, last_real=id, refresh=0xfffffff0;
        int admitted=0;
        for(int n=0;n<600;++n) {
            double t=100+n*2*tick;
            const auto plan=gov.plan(b,w,1,22,t-10,t,false,2*tick,15);
            const auto status=w.observe(t,2*tick,tick,n>0,last_real,refresh,true);
            refresh+=2;
            uint32_t previous=last_real;
            last_real=++id;
            w.submitted(id,t);
            const double due=w.target(t-1,t,2*tick,true);
            if(n && (due<t+tick || due>t+tick+.26 || due>=w.target(t-1,t,2*tick)))
                throw std::runtime_error("Ground midpoint deadline outside early window");
            if(plan.guides && status==Reason::Ready &&
               w.reserve(id,previous,due) && gov.can_finish(due-(t-1),2*tick,true,false,false)) {
                ++admitted;
                w.submitted(++id,t+tick+.55);
            }
        }
        std::printf("Ground 120 Hz virtual clock: %d/600 reservations including warmup\n",admitted);
        // Five stable intervals before the first eligible midpoint.
        if(admitted!=600-5 || gov.can_finish(11,2*tick,false,false,false) ||
           !gov.can_finish(10,2*tick,false,false,false,true) ||
           gov.can_finish(10,2*tick,true,true,true))
            throw std::runtime_error("Predictive capacity or late fill");
        gov.refused(b); gov.refused(b); gov.refused(b);
        if(!b.quiet) throw std::runtime_error("No backoff for late feedback");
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

    // Checkpoint 02: unified graceful degradation (Taper vs DirectCoast)
    {
        using G=slipstream::Governor;
        using P=slipstream::PlacementGuard;
        using Policy=G::DegradePolicy;
        constexpr double tick=1000./120;
        {
            // A QPC sample can describe a later vblank. Handle counter wrap
            // and fail closed on stale or future refresh estimates.
            if(std::abs(Window::present_time(100,tick,0,0xffffffffu,105)-(100-tick))>1e-6 ||
               Window::present_time(100,tick,1,2,104)!=0 ||
               Window::present_time(100,tick,8,1,110)!=0)
                throw std::runtime_error("Incorrect sampling refresh alignment");
            Window w;
            G g;
            w.submitted(1,100);
            w.observe(133,4*tick,tick,true,1,4,true,true,false,121);
            if(!g.note_real_delay(w)) throw std::runtime_error("Lost late sample");
            w.observe(166,4*tick,tick,true,1,4,true,true,false,121);
            if(g.note_real_delay(w)) throw std::runtime_error("Double-counted stale feedback");
            slipstream::Budget b;
            w.reset();
            w.rejoining=true; w.ticks=2; w.period=tick;
            auto frame=[&](int i,double watts) {
                w.good=w.steady=i;
                return g.plan_degrade(b,w,1,watts,1000+i*10.,1001+i*10.,false,2*tick,15,Policy::Steady);
            };
            // Match the live ordering. The short half sets quiet=3 before
            // the next plan, then each real draw consumes one interval.
            b.observe(tick,15,tick,1,false,23);
            for(int i=0;i<3;++i) {
                auto step=frame(i,23);
                if(!step.guides || step.allow_fill!=(i==2) || b.quiet!=3-i)
                    throw std::runtime_error("Incorrect paired rejoin preparation");
                b.observe(2*tick,15,tick,1,false,23);
            }
            if(frame(3,45).guides || frame(4,41).guides || frame(5,41).state==G::Power ||
               frame(6,45).state!=G::Power)
                throw std::runtime_error("Steady violated strict rearm ceiling");
        }
        for(Policy pol:{Policy::Taper,Policy::DirectCoast,Policy::Steady}) {
            G g;
            slipstream::Budget b;
            Window w;
            uint32_t id=0xfffffff4u, refresh=0xfffffff0u;
            double t=1000;
            bool entered_full=false, saw_economy=false, saw_coast=false, saw_recover=false, reopened=false;
            for(int n=0;n<60;++n) {
                const bool congested=(n>=18 && n<=25);
                const bool soft_margin=(n>=12 && n<=16);
                const bool relapse=(n==28 || n==29); // only 2 clean frames at 26..27 before relapse
                const double delay=(congested || relapse) ? 21.5 : (soft_margin ? 16.0 : 12.0);
                t+=4*tick;
                refresh+=4;
                const uint32_t cur=id;
                id+=1;
                w.submitted(cur,t-1.,false);
                const double sync_t=(n>0) ? (t-1.+delay) : 0.;
                w.observe(t,4*tick,tick,n>0,cur,refresh,true,true,false,sync_t);
                g.note_real_delay(w);
                const auto dec=g.plan_degrade(b,w,1,24.,t-10.,t,false,4*tick,16.,pol,false);
                if(n==9 && dec.mode!=G::Full) throw std::runtime_error("Clean 30 FPS did not reach Full");
                if(dec.mode==G::Full && n<12) entered_full=true;
                if(soft_margin && pol==Policy::Taper && n>=14 && dec.mode==G::Economy) {
                    saw_economy=true;
                    if(!dec.fast_only || dec.fuse || !dec.guides || dec.allow_fresh_wait)
                        throw std::runtime_error("Economy did not shed speculative flags");
                }
                if(soft_margin && pol==Policy::DirectCoast && n>=14 && dec.mode==G::Coast)
                    saw_coast=true;
                if(congested && n>=20) {
                    if(dec.mode!=G::Coast || dec.guides || dec.allow_fill)
                        throw std::runtime_error("Congestion did not coast cleanly");
                    saw_coast=true;
                }
                if((relapse || n==30) && dec.allow_fill)
                    throw std::runtime_error("Brief 2-frame gap triggered premature fill");
                if(n>30 && dec.mode==G::Recover) {
                    saw_recover=true;
                    if(!dec.guides || dec.allow_fill)
                        throw std::runtime_error("Recover failed to warm safely without fills");
                }
                if(n>=48 && dec.mode==G::Full) reopened=true;
            }
            if(!entered_full || !saw_coast || !saw_recover || !reopened)
                throw std::runtime_error("Degrade state cycle incomplete");
            if(pol==Policy::Taper && !saw_economy)
                throw std::runtime_error("Taper never entered Economy on soft margin");
            if(g.dynamic_queue_margin(w)<0 || g.mode_frames[G::Full]==0 || g.transitions<3 || g.missed_real_deadlines==0)
                throw std::runtime_error("Missing Governor degrade telemetry");

            // Dedicated fill-isolation check: real_delay_ms must ignore is_fill entries
            {
                Window w_fill;
                for(int k=1;k<=5;++k) {
                    const double tk=100.+k*4*tick;
                    w_fill.submitted(uint32_t(k*2),tk-1.,false);
                    w_fill.observe(tk,4*tick,tick,true,uint32_t(k*2),uint32_t(k*4),true,true,false,tk-1.+12.0);
                }
                if(std::abs(w_fill.real_delay_ms-12.0)>1e-6)
                    throw std::runtime_error("Real baseline delay mismatch");
                w_fill.submitted(99u,100.+22*tick,true);
                w_fill.observe(100.+22.5*tick,4*tick,tick,true,99u,22u,true,true,false,100.+22*tick+4.0);
                if(std::abs(w_fill.real_delay_ms-12.0)>1e-6)
                    throw std::runtime_error("Fill delay leaked into real_delay_ms");
            }

            // Dynamic queue margin veto check
            w.delay_known=true; w.ticks=4; w.real_delay_ema=16.5; // +3.0 ms over 13.5 ms baseline
            if(g.can_finish(23.,33.33,false,false,false,false,g.dynamic_queue_margin(w)))
                throw std::runtime_error("Dynamic margin failed to veto 7.6 ms fill");
            if(!g.can_finish(23.,33.33,true,false,false,false,g.dynamic_queue_margin(w)))
                throw std::runtime_error("Dynamic margin wrongly vetoed 5.4 ms uniform fill");

            // Power / thermal / same-poll / cadence / placement guardrails under plan_degrade
            G gp; slipstream::Budget bp; Window wp;
            wp.steady=wp.good=8; wp.ticks=4; wp.period=tick;
            for(int i=0;i<6;++i) gp.plan_degrade(bp,wp,1,22.,100.+i*33.,110.+i*33.,false,4*tick,15.,pol);
            auto d_trip=gp.plan_degrade(bp,wp,1,46.,300.,310.,false,4*tick,15.,pol);
            auto d_poll1=gp.plan_degrade(bp,wp,1,38.,350.,360.,false,4*tick,15.,pol);
            auto d_dup=gp.plan_degrade(bp,wp,1,38.,350.,400.,false,4*tick,15.,pol);
            if(d_trip.mode!=G::Coast || d_poll1.mode!=G::Coast || !gp.limited || d_dup.mode!=G::Coast || !gp.limited)
                throw std::runtime_error("Identical poll timestamp rearmed degrade power trip");
            auto d_poll2=gp.plan_degrade(bp,wp,1,38.,420.,430.,false,4*tick,15.,pol);
            if(gp.limited || d_poll2.guides) throw std::runtime_error("Second distinct <42W failed to clear limit");
            // Recover from power trip back to Full, then inject two Uneven placements -> Coast -> Recover -> Full
            wp.delay_known=true; wp.real_delay_ms=12.0; wp.clean_delay_streak=6;
            for(int k=1;k<=24;++k) {
                const double tk=430.+k*4*tick;
                bp.observe(4*tick,15.,tick,1.,false,24.);
                gp.plan_degrade(bp,wp,1,24.,tk-10.,tk,false,4*tick,15.,pol);
            }
            if(gp.mode!=G::Full) throw std::runtime_error("Did not reopen Full after power recovery");
            gp.note_placement(P::Uneven); gp.note_placement(P::Uneven);
            auto d_place=gp.plan_degrade(bp,wp,1,24.,1250.,1260.,false,4*tick,15.,pol);
            if(d_place.mode!=G::Coast || !gp.placement_tripped || d_place.changed_reason!=G::TrPlacementMiss)
                throw std::runtime_error("Two uneven placements did not trigger Coast");
            bool rec_after_place=false, full_after_place=false;
            for(int k=1;k<=12;++k) {
                const double tk=1260.+k*4*tick;
                bp.observe(4*tick,15.,tick,1.,false,24.);
                auto dp=gp.plan_degrade(bp,wp,1,24.,tk-10.,tk,false,4*tick,15.,pol);
                if(dp.mode==G::Recover) rec_after_place=true;
                if(dp.mode==G::Full) full_after_place=true;
            }
            if(!rec_after_place || !full_after_place || gp.placement_tripped)
                throw std::runtime_error("Placement trip caused permanent lockout");
            // Refresh change resets
            wp.period=16.67;
            auto d_ref=gp.plan_degrade(bp,wp,1,24.,1700.,1710.,false,4*16.67,15.,pol);
            if(d_ref.mode!=G::Coast || gp.placement_tripped)
                throw std::runtime_error("Refresh rate change did not reset degrade state");
        }
    }
    // Step 1c: 2-second power-sample chatter & min-on-time PowerGate check
    {
        using PG=slipstream::PowerGate;
        // Scenario A: 44.5 W baseline + 0.6 W fill tax with 2s samples over 60s.
        // Trips OFF at 2s (45.1 W) and stays OFF for the entire remaining 58s (zero toggle chatter).
        PG gateA;
        slipstream::Budget budA;
        bool stateA=true;
        int off_on_off_cycles=0, transitionsA=0;
        for(int s=0;s<30;++s) {
            const double now=10000.+s*2000.;
            const double stamp=now-200.;
            const double watts=stateA ? 45.1 : 44.5;
            const bool next_on=!gateA.bypass(budA,1,watts,stamp,now,false);
            if(next_on!=stateA) {
                ++transitionsA;
                if(!next_on && off_on_off_cycles==0 && s>0 && transitionsA>1) ++off_on_off_cycles;
            }
            stateA=next_on;
        }
        if(transitionsA!=1 || off_on_off_cycles!=0 || stateA || !gateA.limited)
            throw std::runtime_error("PowerGate chattered on 44.5W + 0.6W 2s samples");

        // Scenario B: oscillating 41.5 W / 45.1 W with 2s samples:
        // Requires 2 distinct <42 W samples (4s) to rearm, holds ON for >=4s kMinOnMs at 45.1 W,
        // and trips immediately on thermal hot, battery, stale telemetry, or >=48 W hard ceiling.
        PG gateB;
        slipstream::Budget budB;
        PG::Hold why=PG::Ready;
        if(gateB.bypass(budB,1,45.1,9800,10000,false,&why) == false || why!=PG::Ceiling)
            throw std::runtime_error("PowerGate failed initial 45.1 W trip");
        // Duplicate stamp 9800 must not count toward cool samples
        if(!gateB.bypass(budB,1,41.5,9800,11000,false,&why) || why!=PG::Rearm || gateB.cool_samples!=0)
            throw std::runtime_error("PowerGate counted duplicate stamp");
        // Sample 1 at 41.5 W (12s) -> still limited (Rearm); Sample 2 at 41.5 W (14s) -> rearms
        if(!gateB.bypass(budB,1,41.5,11800,12000,false,&why) || why!=PG::Rearm)
            throw std::runtime_error("PowerGate rearmed after 1 cool sample");
        if(gateB.bypass(budB,1,41.5,13800,14000,false,&why) || why!=PG::Ready || gateB.limited)
            throw std::runtime_error("PowerGate did not rearm after 2 distinct <42 W samples");
        // At 16s (now - armed_at = 2s < 4s kMinOnMs), 45.1 W stays ON; at 18s (now - armed_at = 4s >= kMinOnMs), trips
        if(gateB.bypass(budB,1,45.1,15800,16000,false,&why) || why!=PG::Ready)
            throw std::runtime_error("PowerGate dropped before kMinOnMs min on-time");
        if(!gateB.bypass(budB,1,45.1,17800,18000,false,&why) || why!=PG::Ceiling || !gateB.limited)
            throw std::runtime_error("PowerGate failed to trip after kMinOnMs");
        // Rearm again and verify immediate trips on >=48 W, hot, ac=0, and stale telemetry
        gateB.bypass(budB,1,40.0,19800,20000,false);
        if(gateB.bypass(budB,1,40.0,21800,22000,false,&why) || why!=PG::Ready)
            throw std::runtime_error("Second rearm failed");
        if(!gateB.bypass(budB,1,48.5,22800,23000,false,&why) || why!=PG::Ceiling)
            throw std::runtime_error("Hard ceiling (>=48W) bypassed by min on-time");
        PG gateC;
        if(!gateC.bypass(budB,1,30.0,9800,10000,true,&why) || why!=PG::Thermal ||
           !gateC.bypass(budB,0,30.0,9800,10000,false,&why) || why!=PG::Supply ||
           !gateC.bypass(budB,1,30.0,6000,10000,false,&why) || why!=PG::Telemetry)
            throw std::runtime_error("Immediate safety vetoes failed");
    }
}
int main(int argc,char** argv) try {
    const bool real_cost=argc==2 && std::string(argv[1])=="--draw-cost";
    const bool cost_only=real_cost || (argc==2 && std::string(argv[1])=="--ground-cost");
    check_slipstream();
    std::vector<BYTE> expected;
    if(!cost_only) {
    if (int rc=replay(false,expected)) return rc;
    puts("11on12 direct");
    if (int rc=replay(true,expected)) return rc;
    puts("11on12 precomputed grid fit with direct ring");
    if (int rc=replay(true,expected,false,true,true,false,false,false,false,false,true,false,false,true)) return rc;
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
    puts("11on12 compute flow (csFlow) + host grid + defer join");
    if (int rc=replay(true,expected,false,true,false,false,false,false,false,false,true,true,false,false,true,true)) return rc;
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

    }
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

        // Matched Sync (resident_guide=true) + Area Proxy + Adaptive UMA (shared=false vs true) HDR & SDR parity
        {
            auto compile_matched_cs = [&](bool uma) {
                std::vector<D3D_SHADER_MACRO> defs{
                    {"HEXEN_LIVE", "1"},
                    {"HEXEN_MATCHED_GUIDE", "1"},
                    {"HEXEN_DRAW_FIT", "1"},
                    {"HEXEN_COMPUTE_PROXY", "1"},
                    {"HEXEN_AREA_PROXY", "1"},
                };
                if (uma) {
                    defs.push_back({"HEXEN_UMA_PROXY", "1"});
                    defs.push_back({"HEXEN_ADAPT_INPUT", "1"});
                }
                defs.push_back({nullptr, nullptr});
                ComPtr<ID3DBlob> code, err;
                HRESULT hr = D3DCompile(shader_src.data(), shader_src.size(), nullptr, defs.data(), nullptr,
                                        "csProxy", "cs_5_0", D3DCOMPILE_IEEE_STRICTNESS | D3DCOMPILE_OPTIMIZATION_LEVEL3,
                                        0, &code, &err);
                if (FAILED(hr) && err) throw std::runtime_error(static_cast<const char*>(err->GetBufferPointer()));
                check(hr, "matched area cs compile");
                return code;
            };
            auto vs_m = compile_custom(shader_src, "vs", "vs_5_0", false, true, false);
            auto ps_m = compile_custom(shader_src, "ps", "ps_5_0", false, true, false);
            auto cs_m = compile_matched_cs(true);

            auto verify_matched_area = [&](DXGI_FORMAT t_fmt, ID3D11Texture2D* tex, int is_hdr, float w_val,
                                           const std::vector<BYTE>& ref_bytes, UINT ref_pitch) {
                Dx12Hybrid g(a.Get(), d.Get(), ctx.Get(), crop_w, crop_h, vs_m.Get(), ps_m.Get(), queue.Get(),
                             false, false, cs_m.Get(), nullptr, nullptr, 320, 192, 384, 224,
                             t_fmt, nullptr, true, false, false, false, mid_a.Get(), cs_m.Get(),
                             nullptr, nullptr, true, true, false, false);
                std::vector<BYTE> snap_false;
                for (bool sh : {false, true, false}) {
                    g.shared_input = sh;
                    g.split_proxy = true;
                    Dx12Hybrid::Lease lease;
                    if (!g.begin(tex, ox, oy, &lease)) throw std::runtime_error("matched area begin failed");
                    const UINT slot = UINT(g.pending);
                    g.render(nullptr, Settings{int(crop_w), int(crop_h), int(crop_w), int(crop_h), 0, is_hdr, w_val, 0},
                             Pose{}, false, false, nullptr, nullptr, true, nullptr, 0, 0, 0, nullptr, int(slot));
                    check(lease.release(), "matched area lease");
                    auto until = GetTickCount64() + 3000;
                    while (g.retired() < g.serial && GetTickCount64() < until) Sleep(1);
                    if (g.retired() < g.serial) throw std::runtime_error("matched area timeout");
                    size_t row_diffs = 0, nonfin = 0;
                    for (UINT y = 0; y < 416; ++y) {
                        const UINT gw = y < 192 ? 320u : 384u;
                        const auto* row = reinterpret_cast<const __fp16*>(g.ring[slot].mapped + size_t(y) * g.compact_pitch);
                        for (UINT x = 0; x < gw * 4u; ++x)
                            if (!std::isfinite(float(row[x]))) ++nonfin;
                        if (std::memcmp(g.ring[slot].mapped + size_t(y) * g.compact_pitch,
                                        ref_bytes.data() + size_t(y) * ref_pitch, gw * 8u))
                            ++row_diffs;
                        if (!snap_false.empty() && std::memcmp(g.ring[slot].mapped + size_t(y) * g.compact_pitch,
                                                               snap_false.data() + size_t(y) * g.compact_pitch, gw * 8u))
                            ++row_diffs;
                    }
                    if (row_diffs != 0 || nonfin != 0)
                        throw std::runtime_error("Matched area adaptive check failed: sh=" + std::to_string(sh) +
                                                 " diffs=" + std::to_string(row_diffs) + " nonfin=" + std::to_string(nonfin));
                    if (snap_false.empty()) {
                        snap_false.resize(size_t(g.compact_h) * g.compact_pitch);
                        std::memcpy(snap_false.data(), g.ring[slot].mapped, snap_false.size());
                    }
                    g.pending = -1;
                }
            };
            verify_matched_area(DXGI_FORMAT_R16G16B16A16_FLOAT, src_tex.Get(), 1, white, cs_bytes, area_pitch);
            verify_matched_area(DXGI_FORMAT_B8G8R8A8_UNORM, sdr_tex.Get(), 0, 1.0f, sdr_cs, spitch);
            std::printf("resident_area_adaptive check: hdr_diffs=0 sdr_diffs=0\n");
        }

        // Compare a fill to independently addressing a completed FP16 draw.
        // Only the test build copies the presentation image for this oracle.
        if(cost_only) {
            constexpr UINT W=2880,H=1800;
            auto big=sdd;
            big.Width=W; big.Height=H;
            auto source=td;
            source.Width=W; source.Height=H; source.Format=big.Format;
            std::vector<__fp16> data(W*H*4);
            for(size_t i=0;i<data.size();i++) data[i]=__fp16(i%4==3 ? 1.f : (int((i*719)%2111)-180)*.001f);
            D3D11_SUBRESOURCE_DATA initial{data.data(),W*8,0};
            ComPtr<ID3D11Texture2D> full;
            check(d->CreateTexture2D(&source,&initial,&full),"ground surface");
            std::vector<__fp16> data_b(W*H*4);
            for(UINT y=0;y<H;y++) {
                for(UINT x=0;x<W;x++) {
                    const UINT sx=(x+12)%W;
                    for(UINT c=0;c<4;c++) data_b[(size_t(y)*W+x)*4+c]=data[(size_t(y)*W+sx)*4+c];
                }
            }
            D3D11_SUBRESOURCE_DATA initial_b{data_b.data(),W*8,0};
            ComPtr<ID3D11Texture2D> full_b;
            check(d->CreateTexture2D(&source,&initial_b,&full_b),"ground surface b");
            const auto camera=std::string("#define HEXEN_SLIP 1\n#define HEXEN_SLIP_CAMERA 1\n")+shader_src;
            auto cs=compile_custom(camera,"csProxy","cs_5_0",false,true,false);
            auto hold_cs=compile_custom("#define HEXEN_HOLD_MASK_CS 1\n#define HEXEN_SLIP_CAMERA 1\n"+shader_src,"csHoldMask","cs_5_0",false,false,false);
            std::vector<BYTE> real_reference[2];
            for(bool variant:{false,true,true,false}) {
                const bool cubic=!real_cost && variant;
                auto real_ps=real_cost ? compile_custom("#define HEXEN_DRAW_FIT 1\n"+shader_src,"ps","ps_5_0",false,true,false) : ComPtr<ID3DBlob>{};
                auto ps=compile_custom((cubic?"#define HEXEN_GROUND_CUBIC 1\n":"")+camera,"ps","ps_5_0",false,true,false);
                hexen::ProxyRouter::Stats stats;
                Dx12Hybrid g(a.Get(),d.Get(),ctx.Get(),W,H,vs_a.Get(),ps_a.Get(),queue.Get(),
                    false,false,cs.Get(),&stats,nullptr,320,192,384,224,big.Format,real_ps.Get(),
                    false,true,false,false,mid_a.Get(),cs.Get(),ps.Get(),hold_cs.Get());
                g.slip=std::make_unique<Dx12Hybrid::Slip>();
                g.time_real=real_cost;
                auto trial=std::move(g.final_pso);
                const auto standard=g.output_pso;
                g.split_proxy=true;
                ComPtr<IDXGISwapChain1> chain;
                check(factory_dir->CreateSwapChainForComposition(g.queue.Get(),&big,nullptr,&chain),"ground swapchain");
                UINT64 hz=0;
                check(g.queue->GetTimestampFrequency(&hz),"ground frequency");
                D3D12_QUERY_HEAP_DESC desc{D3D12_QUERY_HEAP_TYPE_TIMESTAMP,2,0};
                check(g.dev->CreateQueryHeap(&desc,IID_PPV_ARGS(&g.fill_clock)),"ground clock");
                BYTE* mapped=nullptr;
                g.fill_times=g.buffer(16,false,&mapped);
                auto wait=[&] {
                    auto end=GetTickCount64()+3000;
                    while(g.retired()<g.serial && GetTickCount64()<end) Sleep(1);
                    if(g.retired()<g.serial) throw std::runtime_error("Ground cost timeout");
                };
                std::vector<__fp16> edit(zero_grid.size(),__fp16(.04f)),guide(zero_grid.size(),__fp16(.35f));
                if(real_cost) for(size_t i=0;i<guide.size()/4;i++) {
                    guide[4*i+3]=__fp16((i/16)%23!=0 ? 1.f : 0.f);
                    edit[4*i]=__fp16(float(int(i%73)-36)*.003f);
                }
                std::vector<double> times[8];
                std::vector<BYTE> reference[2];
                for(int n=0;n<(real_cost?576:288);n++) {
                    // Alternate whole eight-frame sequences ABBA to balance DVFS
                    // and ensure both pipelines see identical input transitions.
                    const int sample=n%8;
                    const bool alternate=real_cost && ((n/8)%4==1 || (n/8)%4==2);
                    if(real_cost) {
                        g.output_pso=alternate ? trial : standard;
                        g.draw_fit=alternate;
                    }
                    ID3D11Texture2D* src_tex=(sample==6)?full_b.Get():full.Get();
                    Dx12Hybrid::Lease lease;
                    if(!g.begin(src_tex,0,0,&lease)) throw std::runtime_error("Ground cost checkout");
                    Settings params{W,H,W,H,0,1,white,0};
                    g.render(nullptr,params,Pose{},false,false,nullptr,nullptr,true);
                    g.render(chain.Get(),params,Pose{0,0,1,1,0,0,1,real_cost?7:0},true,true,edit.data(),guide.data(),false,nullptr,1);
                    wait();
                    if(real_cost) {
                        // Query timestamps bracket only the real draw, before snapshot/readback.
                        check(lease.release(),"Real cost lease");
                        if(n<16 && (sample==5 || sample==6)) {
                            auto& ref=real_reference[sample-5];
                            if(ref.empty()) ref.assign(g.pixels,g.pixels+size_t(H)*g.stride);
                            else for(UINT y=0;y<H;++y)
                                if(std::memcmp(ref.data()+size_t(y)*g.stride,g.pixels+size_t(y)*g.stride,W*8))
                                    throw std::runtime_error("Real draw changed HDR pixels");
                        }
                        UINT64 t[2]; std::memcpy(t,mapped,sizeof(t));
                        if(!hz || t[1]<=t[0]) throw std::runtime_error("Invalid real clock");
                        if(n>=64) times[alternate].push_back(1000.*(t[1]-t[0])/hz);
                        continue;
                    }
                    g.slip->field.shifts.fill(slipstream::Camera::encode(sample==0?2.f:2.5f,sample==2?.625f:0.f));
                    if(sample==3 || sample==5) for(int k=0;k<15;++k) if(k%5>=3)
                        g.slip->field.shifts[k]=slipstream::Camera::encode(6,0);
                    // Cases 6 (hold off) and 7 (hold on) alternate full_b/full so csHoldMask hits hold==0 moving pan.
                    const bool with_hold=(sample==7);
                    g.fill(chain.Get(),*lease.slot,(sample==4 || sample==5)?0x4ffff:0xffff,with_hold);
                    check(lease.release(),"Ground cost lease");
                    wait();
                    // Verify the shortcuts with the full correction active, outside the
                    // measured samples. Skip row padding, which D3D12 leaves undefined.
                    if(n<8 && (sample==1 || sample==3 || sample==4 || sample==5)) {
                        auto& ref=reference[sample==3 || sample==5];
                        if(sample<4) ref.assign(g.pixels,g.pixels+size_t(H)*g.stride);
                        else {
                            for(UINT y=0;y<H;++y)
                                if(std::memcmp(ref.data()+size_t(y)*g.stride,g.pixels+size_t(y)*g.stride,W*8))
                                    throw std::runtime_error("Ground specialized projection differs from general shader");
                            std::vector<BYTE>().swap(ref);
                        }
                    }
                    UINT64 t[2]; std::memcpy(t,mapped,sizeof(t));
                    if(!hz || t[1]<=t[0]) throw std::runtime_error("Invalid draw clock");
                    if(n>=32) times[sample].push_back(1000.*(t[1]-t[0])/hz);
                }
                if(real_cost) {
                    for(int arm=0;arm<2;arm++) {
                        auto& v=times[arm];
                        std::sort(v.begin(),v.end());
                        std::printf("Real draw fit=%d n=%zu p50=%.4f p95=%.4f ms\n",
                                    arm,v.size(),v[v.size()/2],v[(v.size()*95)/100]);
                    }
                    break;
                }
                for(int i=0;i<8;i++) {
                    auto& v=times[i];
                    std::sort(v.begin(),v.end());
                    std::printf("Ground draw cubic=%d case=%d n=%zu p50=%.3f p95=%.3f ms\n",
                              int(cubic),i,v.size(),v[v.size()/2],v[(v.size()*95)/100]);
                }
                const double no_hold=times[6][times[6].size()/2], on_hold=times[7][times[7].size()/2];
                const double delta=on_hold-no_hold;
                std::printf("Ground hold_delta cubic=%d: %.3f -> %.3f ms (delta=%+.3f ms)\n",
                            int(cubic),no_hold,on_hold,delta);
                if(delta>0.10)
                    throw std::runtime_error("csHoldMask GPU delta exceeded 0.10 ms");
            }
            return 0;
        }
        auto hold_cs=compile_custom("#define HEXEN_HOLD_MASK_CS 1\n#define HEXEN_SLIP_CAMERA 1\n"+shader_src,"csHoldMask","cs_5_0",false,false,false);
        for(int variant:{0,1,2}) {
        const bool camera=variant!=0,cubic=variant==2;
        const std::string slip_src=std::string(cubic?"#define HEXEN_GROUND_CUBIC 1\n":"")+std::string(camera?"#define HEXEN_SLIP_CAMERA 1\n":"")+"#define HEXEN_SLIP 1\n"+shader_src;
        auto slip_ps=compile_custom(slip_src,"ps","ps_5_0",false,true,false);
        auto slip_cs=compile_custom(slip_src,"csProxy","cs_5_0",false,true,false);
        for(bool uma:{false,true}) {
            auto cs=uma?compile_custom(slip_src,"csProxy","cs_5_0",true,true,false):slip_cs;
            hexen::ProxyRouter::Stats stats;
            Dx12Hybrid g(a.Get(),d.Get(),ctx.Get(),crop_w,crop_h,vs_a.Get(),camera?ps_a.Get():slip_ps.Get(),queue.Get(),
                         false,false,cs.Get(),&stats,nullptr,320,192,384,224,sdd.Format,nullptr,
                         uma,true,false,false,mid_a.Get(),cs.Get(),camera?slip_ps.Get():nullptr,camera?hold_cs.Get():nullptr);
            g.slip=std::make_unique<Dx12Hybrid::Slip>();
            g.split_proxy=true;
            auto retire=[&] {
                const auto deadline=GetTickCount64()+3000;
                while(g.retired()<g.serial && GetTickCount64()<deadline) Sleep(1);
                if(g.retired()<g.serial) throw std::runtime_error("DX12 fill replay timeout");
            };
            std::vector<__fp16> edit(zero_grid.size(),__fp16(.04f)),guide(zero_grid.size(),__fp16(.35f));
            for(size_t j=3;j<guide.size();j+=4) guide[j]=__fp16(1);
            std::vector<BYTE> full_rows;
            for(int frame=0;frame<4;++frame) {
                g.trim_proxy=!uma && frame>=2;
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
                if(!uma) {
                    if(frame==0) full_rows.assign(slot.mapped,slot.mapped+size_t(g.compact_pitch)*416);
                    if(g.trim_proxy) for(UINT y=0;y<416;++y) {
                        const size_t off=size_t(y)*g.compact_pitch;
                        if(std::memcmp(full_rows.data()+off,slot.mapped+off,(y<192?320:384)*8))
                            throw std::runtime_error("Trim changed active FP16 proxy or motion samples");
                    }
                }
                if(g.trim_proxy && g.skipped_proxy_bytes!=uint64_t(frame-1)*96*1024)
                    throw std::runtime_error("Wrong proxy padding count");
                if(g.read_motion(slot,10+33*frame).packed()) throw std::runtime_error("Static fill");
                std::vector<BYTE> original(g.pixels,g.pixels+size_t(g.stride)*crop_h);
                const slipstream::Prediction pred{frame%2?-2:2,1,frame<2?0x7fffu:0x7fe0u,0};
                g.slip->field.shifts.fill(slipstream::Camera::encode(float(pred.dx)+(fractional?.5f:0.f),float(pred.dy)));
                const bool layered=camera && frame==3;
                if(layered) for(int i=0;i<15;i++)
                    if(i%5>=2) g.slip->field.shifts[i]=slipstream::Camera::encode(6,1);
                g.fill(ch_dir.Get(),slot,camera ? pred.mask|0x8000 : pred.packed(),false);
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
                            float a=float(pair[c]), b=float(pair[4+c]);
                            float ref=.5f*(a+b);
                            auto tile=[&](int px,int py){return px*5/int(crop_w)+5*(py*3/int(crop_h));};
                            if(cubic && u>=2 && u+1<int(crop_w) && v>=1 && v+2<int(crop_h) &&
                               tile(u-2,v-1)==tile(x,y) && tile(u+1,v+2)==tile(x,y)) {
                                float raw=(9*(a+b)-float(pair[c-4])-float(pair[c+8]))/16;
                                ref=std::clamp(raw,std::min(a,b),std::max(a,b));
                            }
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
            std::printf("Slipstream camera=%d cubic=%d UMA=%d: exact RGB and projected pixels, one grid upload\n",int(camera),int(cubic),int(uma));
            // Use the live DX12 alpha guides, CPU matcher and fill shader on
            // continuous synthetic motion. The reference is evaluated at t=2.5
            // without using the fitted field. Hold edges and rejected regions
            // count toward the score. A zero edit isolates spatial fidelity.
            if(camera && !uma) for(int scene=0;scene<6;++scene) {
                const char* names[]={"pan","fractional","rotation","layers","hud","stop"};
                auto signal=[&](int x,int y,double time) {
                    double u=x,v=y;
                    if(scene==2) {
                        const double theta=time*.004;
                        u=400+(x-400)*std::cos(theta)+(y-255)*std::sin(theta)-time*4;
                        v=255-(x-400)*std::sin(theta)+(y-255)*std::cos(theta)-time;
                    } else if(scene!=4 || y*3>=int(crop_h)) {
                        u-= (scene==3 && x*5>=int(crop_w)*3 ? 12. :
                             scene==1 ? 3.5 : 5.)*(scene==5?std::min(time,1.):time);
                        if(scene==1) v-=time*1.25;
                    }
                    double t=.78+.26*std::sin(.79*u+.3*v)+.2*std::cos(.13*u-.76*v)
                               +.11*std::sin(.27*u-.23*v)+.14*std::cos(.66*v+.31*u);
                    return float(__fp16(t));
                };
                g.slip->motion.reset();
                for(int frame=0;frame<3;++frame) {
                    for(int y=0;y<int(crop_h);++y) for(int x=0;x<int(crop_w);++x) {
                        auto* rgb=&tex_hdr[4*((y+oy)*tex_w+x+ox)];
                        rgb[0]=rgb[1]=rgb[2]=__fp16(signal(x,y,frame));
                    }
                    ComPtr<ID3D11Texture2D> texture;
                    D3D11_TEXTURE2D_DESC motion_desc{};
                    src_tex->GetDesc(&motion_desc);
                    D3D11_SUBRESOURCE_DATA hdr_data{tex_hdr.data(),tex_w*8u,0};
                    check(d->CreateTexture2D(&motion_desc,&hdr_data,&texture),"motion source");
                    Dx12Hybrid::Lease lease;
                    if(!g.begin(texture.Get(),ox,oy,&lease)) throw std::runtime_error("motion checkout");
                    auto& slot=*lease.slot;
                    Settings params{int(crop_w),int(crop_h),int(crop_w),int(crop_h),0,1,white,0};
                    g.render(nullptr,params,Pose{},false,false,nullptr,nullptr,true);
                    g.render(ch_dir.Get(),params,Pose{0,0,0,1,0,0,1,0},true,false,
                             zero_grid.data(),guide.data(),false,nullptr,1);
                    retire();
                    auto motion=g.read_motion(slot,100+frame*(1000./60));
                    if(frame<2 && motion.packed()) throw std::runtime_error("No warmup");
                    if(frame==2) {
                        if((scene==5 && motion.packed()) || (scene==4 && (motion.mask&31)))
                            throw std::runtime_error("Stop or stationary HUD projected");
                        bool active=motion.packed() && motion.support>=10;
                        if(active) { g.fill(ch_dir.Get(),slot,motion.packed()); retire(); }
                        double hold=0,error=0;
                        for(int y=0;y<int(crop_h);++y) for(int x=0;x<int(crop_w);++x) {
                            const float latest=float(tex_hdr[4*((y+oy)*tex_w+x+ox)]);
                            const float ref=signal(x,y,2.5);
                            const float value=active?float(reinterpret_cast<const __fp16*>(g.pixels+y*g.stride)[4*x]):latest;
                            if(!std::isfinite(value) || (scene==4 && y*3<int(crop_h) && value!=latest))
                                throw std::runtime_error("Invalid motion pixel");
                            hold+=std::abs(latest-ref);
                            error+=std::abs(value-ref);
                        }
                        std::printf("Ground %s cubic=%d support=%d active=%d hold=%.6f predicted=%.6f\n",
                              names[scene],int(cubic),int(motion.support),int(active),hold/(crop_w*crop_h),error/(crop_w*crop_h));
                        if(scene==0 && (!active || error>=hold)) throw std::runtime_error("No pan gain");
                    }
                    check(lease.release(),"motion lease");
                }
            }
        }
        }
    }

    // 1b. Fixed HUD boxes on 2880x1800 pans (8, 12, 20 px/frame) without vs with 3x3 csHoldMask
    {
        auto check = Dx12Hybrid::check;
        ComPtr<ID3D11Device> d;
        ComPtr<ID3D11DeviceContext> ctx;
        ComPtr<ID3D12CommandQueue> queue;
        Dx12Hybrid::create_capture(d, ctx, queue);
        ComPtr<IDXGIDevice> dx;
        check(d.As(&dx), "hud dxgi");
        ComPtr<IDXGIAdapter> a;
        check(dx->GetAdapter(&a), "hud adapter");
        ComPtr<IDXGIFactory2> factory;
        check(a->GetParent(IID_PPV_ARGS(&factory)), "hud factory");

        constexpr UINT W = 2880, H = 1800;
        const auto cam_src = std::string("#define HEXEN_SLIP 1\n#define HEXEN_SLIP_CAMERA 1\n") + shader_src;
        auto vs_s = compile_custom(shader_src, "vs", "vs_5_0", false, true, false);
        auto ps_s = compile_custom(shader_src, "ps", "ps_5_0", false, true, false);
        auto mid_s = compile_custom(shader_src, "csAreaMid", "cs_5_0", false, true, false);
        auto cs_c = compile_custom(cam_src, "csProxy", "cs_5_0", false, true, false);
        auto ps_c = compile_custom(cam_src, "ps", "ps_5_0", false, true, false);
        auto hcs = compile_custom("#define HEXEN_HOLD_MASK_CS 1\n#define HEXEN_SLIP_CAMERA 1\n" + shader_src,
                                  "csHoldMask", "cs_5_0", false, false, false);

        hexen::ProxyRouter::Stats bal;
        Dx12Hybrid g(a.Get(), d.Get(), ctx.Get(), W, H, vs_s.Get(), ps_s.Get(), queue.Get(),
                     false, false, cs_c.Get(), &bal, nullptr, 320, 192, 384, 224,
                     DXGI_FORMAT_R16G16B16A16_FLOAT, nullptr, false, true, false, false,
                     mid_s.Get(), cs_c.Get(), ps_c.Get(), hcs.Get());
        g.slip = std::make_unique<Dx12Hybrid::Slip>();
        g.split_proxy = true;
        DXGI_SWAP_CHAIN_DESC1 sd{W, H, DXGI_FORMAT_R16G16B16A16_FLOAT, FALSE, {1, 0},
                                 DXGI_USAGE_RENDER_TARGET_OUTPUT, 3, DXGI_SCALING_STRETCH,
                                 DXGI_SWAP_EFFECT_FLIP_DISCARD, DXGI_ALPHA_MODE_IGNORE, 0};
        ComPtr<IDXGISwapChain1> chain;
        check(factory->CreateSwapChainForComposition(g.queue.Get(), &sd, nullptr, &chain), "hud chain");

        struct Box { const char* name; int x0, y0, x1, y1; };
        const Box boxes[] = {
            {"health",    80,   60,  600,  110},
            {"subtitles", 1040, 1600, 1840, 1680},
            {"ammo",      2500, 1640, 2800, 1720},
            {"quest",     2380,  420, 2800,  640},
            {"minimap",   80,   1380,  420, 1720},
        };
        auto box_idx = [&](int x, int y) -> int {
            for (int b = 0; b < 5; ++b)
                if (x >= boxes[b].x0 && x < boxes[b].x1 && y >= boxes[b].y0 && y < boxes[b].y1) return b;
            return -1;
        };

        std::vector<__fp16> zero_grid(size_t(384) * 224 * 4, __fp16(0.0f));
        std::vector<__fp16> guide_grid(size_t(384) * 224 * 4, __fp16(1.0f));
        std::vector<__fp16> img(size_t(W) * H * 4);
        D3D11_TEXTURE2D_DESC td{W, H, 1, 1, DXGI_FORMAT_R16G16B16A16_FLOAT, {1, 0},
                                D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0};

        auto render_pan = [&](double pan_px, std::vector<__fp16>& dst) {
            for (int y = 0; y < int(H); ++y) {
                for (int x = 0; x < int(W); ++x) {
                    const size_t k = (size_t(y) * W + x) * 4;
                    const int b = box_idx(x, y);
                    if (b >= 0) {
                        const bool edge = (x - boxes[b].x0 < 3 || boxes[b].x1 - 1 - x < 3 ||
                                           y - boxes[b].y0 < 3 || boxes[b].y1 - 1 - y < 3);
                        const bool glyph = ((x + 2 * y) % 11 < 4);
                        const float u = float(x - boxes[b].x0) / float(std::max(1, boxes[b].x1 - boxes[b].x0));
                        const float v = float(y - boxes[b].y0) / float(std::max(1, boxes[b].y1 - boxes[b].y0));
                        const float fine = 0.14f * std::sin(0.31f * float(x) + 0.23f * float(y));
                        const float grad = 0.40f * u + 0.28f * v + fine;
                        dst[k + 0] = __fp16(edge ? 0.95f : (glyph ? 0.65f : 0.22f) + grad + 0.04f * b);
                        dst[k + 1] = __fp16(edge ? 0.88f : (glyph ? 0.60f : 0.25f) + 0.8f * grad + 0.04f * (4 - b));
                        dst[k + 2] = __fp16(edge ? 0.35f : (glyph ? 0.58f : 0.28f) + 0.40f * (1.f - u) + 0.28f * v - fine);
                    } else {
                        const double u = double(x) - pan_px, v = double(y);
                        const double bg0 = 0.45 + 0.22 * std::sin(0.065 * u + 0.025 * v) + 0.15 * std::cos(0.11 * u - 0.08 * v);
                        const double bg1 = 0.42 + 0.20 * std::cos(0.055 * u - 0.035 * v) + 0.14 * std::sin(0.09 * v + 0.04 * u);
                        const double bg2 = 0.38 + 0.18 * std::sin(0.045 * u + 0.065 * v);
                        dst[k + 0] = __fp16(bg0);
                        dst[k + 1] = __fp16(bg1);
                        dst[k + 2] = __fp16(bg2);
                    }
                    dst[k + 3] = __fp16(1.0f);
                }
            }
        };
        auto retire = [&] {
            const auto deadline = GetTickCount64() + 3000;
            while (g.retired() < g.serial && GetTickCount64() < deadline) Sleep(1);
            if (g.retired() < g.serial) throw std::runtime_error("HUD replay timeout");
        };

        std::string hud_fail;
        for (int pan : {8, 12, 20}) {
            // Confirm failing unheld baseline first, then enabled 3x3 hold.
            for (bool enable_hold : {false, true}) {
                g.slip->motion.reset();
                g.invalidate_grids();
                uint16_t final_mask = 0;
                Dx12Hybrid::Slot* final_slot = nullptr;
                ComPtr<ID3D11Texture2D> hold_tex;
                Dx12Hybrid::Lease hold_lease;
                for (int frame = 0; frame < 3; ++frame) {
                    render_pan(double(frame) * pan, img);
                    D3D11_SUBRESOURCE_DATA sd_init{img.data(), W * 8u, 0};
                    ComPtr<ID3D11Texture2D> tex;
                    check(d->CreateTexture2D(&td, &sd_init, &tex), "hud src");
                    Dx12Hybrid::Lease lease;
                    if (!g.begin(tex.Get(), 0, 0, &lease)) throw std::runtime_error("hud begin");
                    auto& slot = *lease.slot;
                    Settings params{W, H, W, H, 0, 1, 2.0f, 0};
                    g.render(nullptr, params, Pose{}, false, false, nullptr, nullptr, true);
                    g.render(chain.Get(), params, Pose{0, 0, 0, 1, 0, 0, 1, 0}, true, false,
                             zero_grid.data(), guide_grid.data(), false, nullptr, 1);
                    retire();
                    auto motion = g.read_motion(slot, 100.0 + frame * (1000.0 / 30.0));
                    if (frame < 2) {
                        check(lease.release(), "hud release");
                    } else {
                        final_mask = motion.mask;
                        final_slot = &slot;
                        hold_tex = tex;
                        hold_lease.owner = lease.owner;
                        hold_lease.slot = lease.slot;
                        hold_lease.image = std::move(lease.image);
                        hold_lease.src = std::move(lease.src);
                        lease.owner = nullptr;
                    }
                }
                if (!final_mask || (final_mask & (1u << 10)))
                    throw std::runtime_error("HUD minimap patch did not veto tile 10 at pan=" + std::to_string(pan));
                if(enable_hold && !g.can_hold()) throw std::runtime_error("Missing HUD reference");
                g.fill(chain.Get(), *final_slot, final_mask | 0x8000u, enable_hold);
                if(enable_hold && g.ring[g.slip->prev_real_slot].done!=g.serial)
                    throw std::runtime_error("HUD reference retired before fill");
                check(hold_lease.release(), "hud final lease");
                retire();

                uint64_t hud_total[5]{}, hud_moved[5]{};
                int hmin_x[5]{9999,9999,9999,9999,9999}, hmax_x[5]{-1,-1,-1,-1,-1};
                int hmin_y[5]{9999,9999,9999,9999,9999}, hmax_y[5]{-1,-1,-1,-1,-1};
                uint64_t bg_eligible = 0, bg_held = 0;
                for (int y = 0; y < int(H); ++y) {
                    const int ty = (y * 3) / int(H);
                    const auto* out_r = reinterpret_cast<const __fp16*>(g.pixels + size_t(y) * g.stride);
                    const auto* src_r = img.data() + size_t(y) * W * 4;
                    for (int x = 0; x < int(W); ++x) {
                        const int tid = ((x * 5) / int(W)) + 5 * ty;
                        const int b = box_idx(x, y);
                        float max_d = 0.0f;
                        for (int c = 0; c < 3; ++c)
                            max_d = std::max(max_d, std::abs(float(out_r[4 * x + c]) - float(src_r[4 * x + c])));
                        const bool changed = max_d > 0.004f;
                        if (b >= 0) {
                            ++hud_total[b];
                            if (changed) {
                                ++hud_moved[b];
                                hmin_x[b]=std::min(hmin_x[b],x); hmax_x[b]=std::max(hmax_x[b],x);
                                hmin_y[b]=std::min(hmin_y[b],y); hmax_y[b]=std::max(hmax_y[b],y);
                            }
                        } else if (final_mask & (1u << tid)) {
                            const float hx = float(int16_t(g.slip->field.shifts[tid])) / 64.0f;
                            const float hy = float(int16_t(g.slip->field.shifts[tid] >> 16)) / 64.0f;
                            const int sx = int(std::round(float(x) - hx)), sy = int(std::round(float(y) - hy));
                            // Exclude true disocclusion/tile seams that even unheld projection keeps stationary.
                            if (sx >= 8 && sx < int(W) - 8 && sy >= 8 && sy < int(H) - 8 &&
                                (((sx * 5) / int(W)) + 5 * ((sy * 3) / int(H))) == tid) {
                                ++bg_eligible;
                                if (!changed) ++bg_held;
                            }
                        }
                    }
                }
                const uint64_t f4_tot = hud_total[0] + hud_total[1] + hud_total[2] + hud_total[3];
                const uint64_t f4_mov = hud_moved[0] + hud_moved[1] + hud_moved[2] + hud_moved[3];
                const double f4_pct = 100.0 * double(f4_mov) / double(f4_tot);
                const double mm_pct = 100.0 * double(hud_moved[4]) / double(hud_total[4]);
                const double bg_pct = 100.0 * double(bg_held) / double(std::max<uint64_t>(1, bg_eligible));
                std::printf("HUD hold=%d pan=%d: 4boxes_moved=%.3f%% (h=%.2f%% s=%.2f%% a=%.2f%% q=%.2f%%) minimap=%.3f%% bg_held=%.3f%%\n",
                            int(enable_hold), pan, f4_pct,
                            100.0 * hud_moved[0] / hud_total[0], 100.0 * hud_moved[1] / hud_total[1],
                            100.0 * hud_moved[2] / hud_total[2], 100.0 * hud_moved[3] / hud_total[3],
                            mm_pct, bg_pct);
                if (enable_hold && f4_mov > 0) {
                    for (int b = 0; b < 4; ++b) if (hud_moved[b] > 0)
                        std::printf("  box %s moved=%llu [%d..%d, %d..%d]\n", boxes[b].name,
                                    (unsigned long long)hud_moved[b], hmin_x[b], hmax_x[b], hmin_y[b], hmax_y[b]);
                }
                if (!enable_hold) {
                    if ((f4_pct < 90.0 || mm_pct > 0.0) && hud_fail.empty())
                        hud_fail = "Expected failing unheld HUD baseline did not reproduce at pan=" + std::to_string(pan);
                } else {
                    if ((f4_pct > 0.0 || mm_pct > 0.0) && hud_fail.empty())
                        hud_fail = "HUD pixels visibly moved with hold enabled at pan=" + std::to_string(pan) + ": " + std::to_string(f4_pct) + "%";
                    if (bg_pct >= 1.0 && hud_fail.empty())
                        hud_fail = "Background wrongly held >= 1% at pan=" + std::to_string(pan) + ": " + std::to_string(bg_pct) + "%";
                }
            }
        }
        if (!hud_fail.empty()) throw std::runtime_error(hud_fail);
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

        // Continuous Two-Band Async check (regional | 8 and regional | 16):
        // Verify pan border pixels (left 16 cols with dx=+16) and detached mismatch tiles retain
        // smooth broad ambient lighting instead of returning raw un-enhanced base pixels.
        auto run_cont = [&](int reg_bits, float dx_shift, const std::vector<__fp16>& ed, const std::vector<__fp16>& gd) {
            Dx12Hybrid g(a.Get(), d.Get(), ctx.Get(), w, h, vs_s.Get(), ps_s.Get(), queue.Get(),
                         false, false, nullptr, nullptr, nullptr, 320, 192, 384, 224);
            DXGI_SWAP_CHAIN_DESC1 sdsc{w, h, DXGI_FORMAT_R16G16B16A16_FLOAT, FALSE, {1, 0},
                                       DXGI_USAGE_RENDER_TARGET_OUTPUT, 3, DXGI_SCALING_STRETCH,
                                       DXGI_SWAP_EFFECT_FLIP_DISCARD, DXGI_ALPHA_MODE_IGNORE, 0};
            ComPtr<IDXGISwapChain1> ch;
            check(factory->CreateSwapChainForComposition(g.queue.Get(), &sdsc, nullptr, &ch), "cont chain");
            Dx12Hybrid::Lease l;
            if (!g.begin(tex1.Get(), 0, 0, &l)) throw std::runtime_error("cont begin");
            g.render(ch.Get(), Settings{int(w), int(h), int(w), int(h), 0, 1, 2.0f, 0},
                     Pose{dx_shift, 0, 1.35f, 1.0f, 0, 0, 1, reg_bits}, true, false,
                     ed.data(), gd.data(), false, l.image.Get(), 1u);
            check(l.release(), "cont lease");
            auto until = GetTickCount64() + 3000;
            while (g.retired() < g.serial && GetTickCount64() < until) Sleep(1);
            if (g.retired() < g.serial) throw std::runtime_error("cont timeout");
            std::vector<__fp16> pix(size_t(w) * h * 4);
            for (UINT y = 0; y < h; ++y)
                std::memcpy(pix.data() + size_t(y) * w * 4, g.pixels + size_t(y) * g.stride, w * 8);
            return pix;
        };
        std::vector<__fp16> uniform_ed(size_t(384) * 224 * 4, __fp16(0.0f));
        std::vector<__fp16> mismatch_gd(size_t(384) * 224 * 4, __fp16(0.0f));
        for (size_t i = 0; i < size_t(384) * 224; ++i) {
            uniform_ed[i * 4 + 0] = __fp16(0.12f);
            uniform_ed[i * 4 + 1] = __fp16(0.10f);
            uniform_ed[i * 4 + 2] = __fp16(0.08f);
            mismatch_gd[i * 4 + 0] = __fp16(0.95f); // strong surface mismatch against dark tex1
            mismatch_gd[i * 4 + 3] = __fp16(1.0f);
        }
        auto base_pix = run_cont(0, 0.0f, std::vector<__fp16>(uniform_ed.size(), __fp16(0.0f)), g1);
        auto old_border = run_cont(1, 28.0f, uniform_ed, g1);
        auto new_border = run_cont(1 | 8, 28.0f, uniform_ed, g1);
        auto old_mismatch = run_cont(1, 0.0f, uniform_ed, mismatch_gd);
        auto new_mismatch = run_cont(1 | 8, 0.0f, uniform_ed, mismatch_gd);
        auto new_amb_only = run_cont(1 | 8 | 16, 0.0f, uniform_ed, g1);
        // On left pan border (x=8, coord.x~20.2 - 28.0 = -7.8 < -0.5), legacy returns exact base (diff=0),
        // while continuous (regional | 8) retains smooth broad ambient lighting.
        const size_t bp = (size_t(h / 2) * w + 8) * 4;
        const size_t mp = (size_t(h / 2) * w + w / 2) * 4;
        const float old_b_diff = std::fabs(float(old_border[bp]) - float(base_pix[bp]));
        const float new_b_diff = std::fabs(float(new_border[bp]) - float(base_pix[bp]));
        const float old_m_diff = std::fabs(float(old_mismatch[mp]) - float(base_pix[mp]));
        const float new_m_diff = std::fabs(float(new_mismatch[mp]) - float(base_pix[mp]));
        const float new_a_diff = std::fabs(float(new_amb_only[mp]) - float(base_pix[mp]));
        if (old_b_diff > 1e-4f || new_b_diff < 0.05f || old_m_diff > 1e-4f || new_m_diff < 0.05f || new_a_diff < 0.05f)
            throw std::runtime_error("Continuous two-band Async check failed: old_b=" + std::to_string(old_b_diff) +
                                     " new_b=" + std::to_string(new_b_diff) +
                                     " old_m=" + std::to_string(old_m_diff) +
                                     " new_m=" + std::to_string(new_m_diff) +
                                     " new_a=" + std::to_string(new_a_diff));
        std::printf("continuous two-band check: old_border=%.5f new_border=%.5f old_mismatch=%.5f new_mismatch=%.5f amb_only=%.5f\n",
                    old_b_diff, new_b_diff, old_m_diff, new_m_diff, new_a_diff);

        // 3. SDR (BGRA8_UNORM) Framewarp + HUD hold + Standalone action=0 GPU Frame Gen check
        {
            constexpr UINT sw = 960, sh = 540;
            const std::string cam_src = "#define HEXEN_SLIP 1\n#define HEXEN_SLIP_CAMERA 1\n" + shader_src;
            auto vs_fg = compile_custom(shader_src, "vs", "vs_5_0", false, true, false);
            auto ps_fg = compile_custom(shader_src, "ps", "ps_5_0", false, true, false);
            auto mid_fg = compile_custom(shader_src, "csAreaMid", "cs_5_0", false, true, false);
            auto cs_fg = compile_custom(cam_src, "csProxy", "cs_5_0", false, true, false);
            auto cam_ps_fg = compile_custom(cam_src, "ps", "ps_5_0", false, true, false);
            auto hold_fg = compile_custom("#define HEXEN_HOLD_MASK_CS 1\n#define HEXEN_SLIP_CAMERA 1\n" + shader_src,
                                          "csHoldMask", "cs_5_0", false, false, false);

            Dx12Hybrid fg(a.Get(), d.Get(), ctx.Get(), sw, sh, vs_fg.Get(), ps_fg.Get(), queue.Get(),
                          false, false, nullptr, nullptr, nullptr, 320, 192, 384, 224,
                          DXGI_FORMAT_B8G8R8A8_UNORM, nullptr, false, false, false, false,
                          mid_fg.Get(), cs_fg.Get(), cam_ps_fg.Get(), hold_fg.Get());
            fg.slip = std::make_unique<Dx12Hybrid::Slip>();
            fg.patches_only_readback = true;
            fg.slip->field.tracking = true;
            fg.slip->field.acceleration = true;
            DXGI_SWAP_CHAIN_DESC1 sdsc{sw, sh, DXGI_FORMAT_B8G8R8A8_UNORM, FALSE, {1, 0},
                                       DXGI_USAGE_RENDER_TARGET_OUTPUT, 3, DXGI_SCALING_STRETCH,
                                       DXGI_SWAP_EFFECT_FLIP_DISCARD, DXGI_ALPHA_MODE_IGNORE, 0};
            ComPtr<IDXGISwapChain1> ch;
            check(factory->CreateSwapChainForComposition(fg.queue.Get(), &sdsc, nullptr, &ch), "sdr fg chain");

            auto make_sdr = [&](float ox, float oy) {
                std::vector<uint8_t> img(size_t(sw) * sh * 4);
                for (UINT y = 0; y < sh; ++y) {
                    for (UINT x = 0; x < sw; ++x) {
                        const size_t k = (size_t(y) * sw + x) * 4;
                        // Fixed HUD box (40..220, 30..70) that must NOT shift during camera pan
                        const bool hud = (x >= 40 && x < 220 && y >= 30 && y < 70);
                        if (hud) {
                            const bool stripe = ((x + y) & 8) != 0;
                            img[k + 0] = stripe ? 30 : 210;
                            img[k + 1] = stripe ? 220 : 60;
                            img[k + 2] = stripe ? 240 : 40;
                            img[k + 3] = 255;
                            continue;
                        }
                        const float sx = float(x) - ox, sy = float(y) - oy;
                        const float v1 = 0.5f + 0.5f * std::sin(sx * 0.09f) * std::cos(sy * 0.08f);
                        const float v2 = 0.5f + 0.5f * std::sin(sx * 0.21f + sy * 0.17f);
                        const float v3 = 0.5f + 0.5f * std::cos(sx * 0.05f - sy * 0.13f);
                        img[k + 0] = uint8_t(std::clamp(int(std::lround((0.12f + 0.72f * v1) * 255.0f)), 0, 255));
                        img[k + 1] = uint8_t(std::clamp(int(std::lround((0.10f + 0.76f * v2) * 255.0f)), 0, 255));
                        img[k + 2] = uint8_t(std::clamp(int(std::lround((0.14f + 0.70f * v3) * 255.0f)), 0, 255));
                        img[k + 3] = 255;
                    }
                }
                return img;
            };
            D3D11_TEXTURE2D_DESC td{sw, sh, 1, 1, DXGI_FORMAT_B8G8R8A8_UNORM, {1, 0},
                                    D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0};
            auto upload_sdr = [&](const std::vector<uint8_t>& buf) {
                D3D11_SUBRESOURCE_DATA init{buf.data(), sw * 4u, 0};
                ComPtr<ID3D11Texture2D> t;
                check(d->CreateTexture2D(&td, &init, &t), "sdr fg tex");
                return t;
            };
            // 3 real panning frames (+12, +4) px/frame + ground-truth half-step target (+30, +10)
            const auto f0_b = make_sdr(0.f, 0.f);
            const auto f1_b = make_sdr(12.f, 4.f);
            const auto f2_b = make_sdr(24.f, 8.f);
            const auto target_b = make_sdr(30.f, 10.f);
            ComPtr<ID3D11Texture2D> t0 = upload_sdr(f0_b), t1 = upload_sdr(f1_b), t2 = upload_sdr(f2_b);

            slipstream::Prediction pred{};
            Dx12Hybrid::Lease lease2;
            int slot2 = -1;
            ID3D11Texture2D* seq[3] = {t0.Get(), t1.Get(), t2.Get()};
            for (int f = 0; f < 3; ++f) {
                Dx12Hybrid::Lease local_lease;
                auto& use_lease = (f == 2) ? lease2 : local_lease;
                if (!fg.begin(seq[f], 0, 0, &use_lease)) throw std::runtime_error("sdr fg begin");
                const int si = fg.pending;
                if (f == 2) slot2 = si;
                fg.render(ch.Get(), Settings{int(sw), int(sh), int(sw), int(sh), 0, 0, 1.0f, 1},
                          Pose{}, false, false, nullptr, nullptr, false);
                auto until = GetTickCount64() + 3000;
                while (fg.retired() < fg.ring[si].done && GetTickCount64() < until) Sleep(1);
                if (fg.retired() < fg.ring[si].done) throw std::runtime_error("sdr fg real timeout");
                pred = fg.read_motion(fg.ring[si], 100.0 + f * 33.333);
                if (f < 2) check(use_lease.release(), "sdr fg release");
            }
            if (!pred.packed() || pred.support < 10)
                throw std::runtime_error("SDR Framewarp failed to track pan: support=" + std::to_string(pred.support));

            fg.fill(ch.Get(), fg.ring[slot2], pred.packed(), true);
            auto until = GetTickCount64() + 3000;
            while (fg.retired() < fg.ring[slot2].done && GetTickCount64() < until) Sleep(1);
            if (fg.retired() < fg.ring[slot2].done) throw std::runtime_error("sdr fg fill timeout");
            check(lease2.release(), "sdr fg release2");

            double hold_err = 0.0, warp_err = 0.0;
            size_t bg_cnt = 0, hud_moved = 0, hud_total = 0;
            for (UINT y = 40; y < sh - 40; ++y) {
                const uint8_t* row = fg.pixels + size_t(y) * fg.stride;
                for (UINT x = 40; x < sw - 40; ++x) {
                    const size_t k = (size_t(y) * sw + x) * 4;
                    const bool hud = (x >= 48 && x < 212 && y >= 38 && y < 62);
                    if (hud) {
                        ++hud_total;
                        int maxd = 0;
                        for (int c = 0; c < 3; ++c)
                            maxd = std::max(maxd, std::abs(int(row[x * 4 + c]) - int(f2_b[k + c])));
                        if (maxd > 1) ++hud_moved;
                    } else if (x >= 260) {
                        for (int c = 0; c < 3; ++c) {
                            hold_err += std::abs(int(f2_b[k + c]) - int(target_b[k + c]));
                            warp_err += std::abs(int(row[x * 4 + c]) - int(target_b[k + c]));
                        }
                        ++bg_cnt;
                    }
                }
            }
            hold_err /= double(bg_cnt * 3);
            warp_err /= double(bg_cnt * 3);
            const double hud_pct = 100.0 * double(hud_moved) / double(std::max<size_t>(1, hud_total));
            if (!(warp_err < hold_err * 0.45) || hud_pct > 0.0)
                throw std::runtime_error("SDR Framewarp action=0 check failed: hold_err=" + std::to_string(hold_err) +
                                         " warp_err=" + std::to_string(warp_err) +
                                         " hud_moved_pct=" + std::to_string(hud_pct));
            std::printf("sdr framewarp action=0 check: support=%u hold_mae=%.2f warp_mae=%.2f hud_moved=%.3f%%\n",
                        pred.support, hold_err, warp_err, hud_pct);
        }
    }
    return 0;
} catch (const std::exception &ex) {
    fprintf(stderr, "%s\n", ex.what());
    return 1;
}
