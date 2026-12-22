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
#include <cmath>
struct Settings {
    int width, height, out_width, out_height, action, hdr;
    float white;
    int rounded;
};
struct Pose {
    float x, y, gain, age;
    int cx, cy, lock, regional;
};
int replay(bool direct, std::vector<BYTE>& expected, bool isolate=false, bool compute=false, bool alternate=false,bool resolve=false,bool pack=false,bool final_shader=false,bool switch_draw=false,bool uma_proxy=false,bool grid_ring=false,bool host_grid=false) {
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
        D3D_SHADER_MACRO defs[] = {{"HEXEN_LIVE", "1"}, {"HEXEN_REPLAY_WARP", "1"},
                                  {profile[0]=='c'?"HEXEN_COMPUTE_PROXY":nullptr,"1"},
                                  {(profile[0]=='c' && uma_proxy)?"HEXEN_UMA_PROXY":nullptr,"1"},
                                  {(profile[0]=='c' && compact_g2_only)?"HEXEN_COMPACT_G2_ONLY":nullptr,"1"},
                                  {nullptr, nullptr}};
        ComPtr<ID3DBlob> code, err;
        Dx12Hybrid::check(
            D3DCompile(hexen::gpu::shaders, sizeof(hexen::gpu::shaders) - 1, nullptr, defs, nullptr, entry,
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
                   uma_proxy,grid_ring,host_grid);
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
        D3D_SHADER_MACRO defs[] = {{"HEXEN_LIVE", "1"},
                                  {profile[0] == 'c' ? "HEXEN_COMPUTE_PROXY" : nullptr, "1"},
                                  {nullptr, nullptr}};
        ComPtr<ID3DBlob> code, err;
        Dx12Hybrid::check(
            D3DCompile(hexen::gpu::shaders, sizeof(hexen::gpu::shaders) - 1, nullptr, defs, nullptr, entry,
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

int main() try {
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
    return check_variant(320,192,384,224,DXGI_FORMAT_B8G8R8A8_UNORM,false,4);
} catch (const std::exception &ex) {
    fprintf(stderr, "%s\n", ex.what());
    return 1;
}
