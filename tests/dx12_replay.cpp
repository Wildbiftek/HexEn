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
int replay(bool direct, std::vector<BYTE>& expected, bool isolate=false, bool compute=false, bool alternate=false) {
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
    auto compile = [](const char *entry, const char *profile) {
        D3D_SHADER_MACRO defs[] = {{"HEXEN_LIVE", "1"}, {"HEXEN_REPLAY_WARP", "1"},
                                  {profile[0]=='c'?"HEXEN_COMPUTE_PROXY":nullptr,"1"}, {nullptr, nullptr}};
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
    hexen::ProxyRouter::Stats balance;
    Dx12Hybrid gpu(a.Get(), d.Get(), ctx.Get(), w, h, vs.Get(), ps.Get(),queue.Get(),false,isolate,cs.Get(),
                   alternate?&balance:nullptr);
    if (direct && (gpu.queue.Get()!=queue.Get())!=isolate) return 13;
    gpu.schedule=std::make_unique<Dx12Hybrid::Schedule>(gpu,direct ? hexen::SubmissionWindow::Rush :
                                                       hexen::SubmissionWindow::Pace,scheduling);
    if (!compute) {
        gpu.trace=std::make_unique<Dx12QueueTrace>();
        gpu.trace->init(gpu,d.Get(),rows,true);
    }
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
    const int count=direct && !compute ? 37 : 25;
    for (int t = 0; t < count; ++t) {
        gpu.schedule->admit(gpu);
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
        gpu.render(chain.Get(), params, pose, phase >= 3, !bridge && phase >= 6,
                   phase < 9 ? zero.data() : input.data(),
                   bridge ? validity.data() : input.data(),false,lease.image.Get());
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
    if ((!compute && rows.size()<size_t(count-3)) || scheduling.checks!=uint64_t(count-1) || scheduling.pending) return 11;
    for (auto& r:rows) if (r.size()!=12 || r[11]<r[10]-.25 || r[11]>r[4] ||
                           r[4]<=0 || r[5]<r[4] || r[7]<r[5] || r[8]<r[7]) return 12;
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
    puts("11on12 alternating queues");
    return replay(true,expected,false,true,true);
} catch (const std::exception &ex) {
    fprintf(stderr, "%s\n", ex.what());
    return 1;
}
