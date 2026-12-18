#define NOMINMAX
#include "gpu_readback.hpp"
#include <cassert>
#include <chrono>
#include <cstring>
#include <vector>

using Microsoft::WRL::ComPtr;

int main() {
    {
        hexen::RedrawStudy audit;
        audit.seed=11;
        const bool first=audit.begin(140,100,103,90,true);
        audit.published(144,90,90,true,first);
        assert(audit.release_once(145)==first);
        assert(!audit.release_once(146));
        audit.mapped(151,103);
        audit.published(155,103,90,true,false);
        audit.published(163,112,103,false,false);
        assert(audit.trials[0].correction<0);
        audit.published(173,135,103,true,false);
        const auto& sample=audit.trials[0];
        assert(sample.gap==40 && sample.pending==37 && sample.map==11 && sample.present==15);
        assert(sample.correction==33 && sample.age==70 && !audit.start);
        assert((sample.redraw==4)==first);
        assert(first!=audit.begin(200,150,160,120,true));
        audit.begin(310,270,268,222,false);
        assert(!audit.release_once(311));
        audit.published(320,222,222,true,true);
        assert(!audit.release_once(411));
        audit.begin(500,455,460,415,false);
        audit.published(510,415,415,true,true);
        assert(audit.release_once(561) && !audit.release_once(562));
    }
    {
        constexpr int w=240,h=100;
        std::vector<uint8_t> a(3*w*h),b(a.size());
        for (int y=0;y<h;++y)
            for (int x=0;x<w;++x)
                a[3*(y*w+x)+1]=uint8_t((x*x*3+y*5+x*y)%251);
        for (int y=0;y<h;++y)
            for (int x=0;x<w-4;++x)
                b[3*(y*w+x)+1]=a[3*(y*w+x+4)+1];
        assert(hexen::PanAudit::direction(a.data(),b.data(),w,h)==-1);
        assert(hexen::PanAudit::direction(b.data(),a.data(),w,h)==1);
        assert(hexen::PanAudit::direction(b.data(),b.data(),w,h)==0);
        std::copy(a.begin()+3*w*30,a.end(),b.begin()+3*w*30);
        assert(hexen::PanAudit::direction(a.data(),b.data(),w,h)==0);
        hexen::PanAudit audit;
        audit.observe(2,-1);
        audit.observe(2,0);
        assert(audit.seconds.size()==3 && audit.seconds[2].left==1 && audit.seconds[2].samples==2);
    }
    {
        hexen::ReadbackStats stats;
        hexen::CaptureLoad load;
        auto feed=[&](unsigned count,double ms,double present=1) {
            for (unsigned i=0;i<count;++i) load.observe(ms,present,stats);
        };
        feed(23,30);
        assert(load.state==load.Normal);
        assert(load.redraw_delay(36,true)==36);
        feed(1,30);
        assert(load.state==load.Moderate && stats.load_entries==1);
        assert(load.redraw_delay(36,true)==36);
        feed(16,8);
        assert(load.state==load.Moderate);
        feed(1,8);
        assert(load.state==load.Normal && stats.load_exits==1);
        feed(24,25);
        feed(1,68);
        assert(load.state==load.Moderate);
        feed(1,69);
        assert(load.state==load.Heavy);
        assert(load.redraw_delay(36,true)==48 && load.redraw_delay(36,false)==36);
        assert(load.redraw_delay(52,true)==52);
        feed(23,26);
        assert(load.state==load.Heavy);
        feed(1,26);
        assert(load.state==load.Moderate);
        feed(1,96);
        assert(load.state==load.Heavy);
        feed(24,12);
        assert(load.state==load.Normal);
        feed(1,13,8);
        assert(load.state==load.Heavy);
        feed(23,30);
        assert(load.state==load.Heavy);
        feed(1,30);
        assert(load.state==load.Moderate && stats.load_entries==4);
        load.observe(96,1,stats,true);
        assert(load.state==load.Heavy && load.recovery==120);
        for (int i=0;i<119;++i) load.observe(27,1,stats,true);
        assert(load.state==load.Heavy && load.recovery==1);
        load.observe(103,1,stats,true);
        assert(load.recovery==120);
        for (int i=0;i<120;++i) load.observe(27,1,stats,true);
        assert(load.state==load.Moderate && load.recovery==0);
    }
    hexen::GateBudget gate_budget;
    for (int i=0;i<24;++i) assert(!gate_budget.observe(i<7));
    for (int i=0;i<23;++i) assert(!gate_budget.observe(i<8));
    assert(gate_budget.observe(false) && gate_budget.hold==120);
    for (int i=0;i<120;++i) {
        assert(!gate_budget.observe(true));
        gate_budget.presented();
    }
    assert(!gate_budget.hold && !gate_budget.waits && !gate_budget.misses);
    assert(hexen::GateBudget::allowance(32,36,0.)==28);
    assert(hexen::GateBudget::allowance(32,36,11.25)==16);
    assert(hexen::GateBudget::allowance(8,36,1.)==8);
    assert(hexen::GateBudget::allowance(32,36,30.)==0);
    assert(!gate_budget.observe(true,true));
    assert(!gate_budget.observe(false,true));
    assert(!gate_budget.observe(true,true));
    assert(gate_budget.observe(true,true));
    assert(gate_budget.hold==120 && !gate_budget.consecutive && !gate_budget.waits);
    hexen::UploadGate guarded;
    hexen::ReadbackStats counters;
    guarded.spike(counters);
    guarded.spike(counters);
    assert(counters.gate_spikes==1 && counters.gate_backoffs==1 && guarded.budget.hold==120);
    guarded.invalidate();
    assert(!guarded.budget.hold);
    hexen::ReadbackPolicy base;
    auto normal=base.effective(false), stall=base.effective(true);
    assert(!normal.refresh && !normal.stall && !normal.queue && !normal.depth && !normal.delay);
    assert(stall.refresh && stall.budget && stall.stall && stall.delay==36 && stall.depth==-1 && stall.queue==2);
    assert(stall.early_wait_ms()==2 && normal.early_wait_ms()==0);
    assert(stall.early_wait_ms(0)==0 && stall.early_wait_ms(8)==8);
    auto custom=stall;
    custom.queue=1;
    assert(custom.early_wait_ms()==0);
    custom=stall;
    custom.depth=1;
    assert(custom.early_wait_ms()==0);
    base={1,-1,0,true,true,false};
    assert(base.effective(true).delay==0 && base.effective(true).queue==-1 && base.effective(true).depth==1);
    hexen::RefreshBudget budget;
    hexen::ReadbackStats risk;
    assert(!budget.hybrid_at(100,104,36));
    budget.observe_gap(68,true,risk);
    assert(budget.hybrid_at(100,104,36)==152);
    assert(!budget.hybrid_at(100,0,36));
    assert(budget.hybrid_at(100,124,36)==160);
    assert(budget.hybrid_at(100,125,36)==0);
    budget.resume_ms=155;
    assert(budget.hybrid_at(100,104,36)==155);
    budget.resume_ms=161;
    assert(!budget.hybrid_at(100,104,36));
    budget.resume_ms=0;
    budget.observe_gap(10,false,risk);
    assert(budget.risk==12);
    for (int i=0;i<12;++i) budget.observe_gap(30,true,risk);
    assert(!budget.risk && risk.risk_entries==1 && !budget.hybrid_at(100,104,36));
    assert(budget.eligible(0));
    budget.published(100,10,true);
    assert(!budget.opens_by(100,143,36));
    assert(budget.opens_by(100,144,36));
    assert(budget.opens_by(144,125,36));
    assert(budget.rescue_at(128,137,36)==180);
    assert(budget.rescue_at(127,137,36)==0);
    assert(budget.rescue_at(132,150,36)==0);
    assert(budget.rescue_at(136,150,36)==186);
    assert(budget.rescue_at(136,0,36)==0);
    assert(budget.catchup_at(136,137,36)==180);
    assert(budget.catchup_at(136,158,36)==194);
    assert(!budget.catchup_at(136,159,36));
    assert(!budget.catchup_at(110,111,36));
    assert(!budget.catchup_at(136,0,36));
    assert(budget.cooldown_wait(175,135,137,36,40)==5);
    assert(budget.cooldown_wait(179.75,135,137,36,40)==1);
    assert(budget.cooldown_wait(175,135,140,36,40)==40);
    assert(budget.cooldown_wait(175,135,0,36,40)==40);
    assert(budget.cooldown_wait(180,135,137,36,40)==40);
    assert(budget.cooldown_wait(135,85,95,36,40)==40);
    assert(!budget.opens_by(190,0,36));
    assert(budget.defer(1,false) && !budget.defer(1,true) && !budget.defer(0,false));
    assert(budget.remaining(120,95,110,36)==26);
    assert(budget.remaining(120,110,95,36)==26);
    assert(budget.remaining(147,110,95,36)==0);
    assert(!budget.eligible(179) && budget.eligible(180));
    assert(budget.admitted(140,40));
    assert(!budget.defer(1,false));
    assert(!budget.eligible(299) && budget.eligible(300));
    assert(!budget.admitted(200,50) && budget.eligible(300));
    budget.published(320,1,true);
    assert(!budget.admitted(327,7) && budget.eligible(368));
    budget.published(400,90,false);
    assert(!budget.admitted(460,60) && budget.eligible(640));
    budget.published(700,28,true,20);
    assert(budget.resume_ms==764);
    assert(budget.admitted(750,30) && budget.resume_ms==870);
    budget.published(900,88,true,80);
    assert(budget.resume_ms==980);
    budget.tracked_request=840;
    budget.tracked_present=900;
    budget.mapped(840,960,risk);
    assert(budget.delay_for(36,true)==50 && budget.delay_for(36,false)==36);
    for (int i=0;i<3;++i) budget.mapped(970+i,980+i,risk);
    assert(budget.delay_for(36,true)==36);
    budget.tracked_request=1000;
    budget.tracked_present=1050;
    budget.mapped(1010,1150,risk);
    assert(!budget.tail && !budget.tracked_request);
    hexen::ReadbackPressure pressure;
    pressure.observe(6,8);
    for (int i=0;i<11;++i) pressure.observe(5,1);
    assert(pressure.limited());
    pressure.observe(24,1);
    for (int i=0;i<11;++i) pressure.observe(5,1);
    assert(pressure.limited());
    pressure.observe(8,1);
    assert(!pressure.limited());
    pressure.observe(34,0);
    assert(!pressure.limited());
    for (int i=0;i<3;++i) pressure.observe(10,0);
    pressure.observe(34,0);
    assert(!pressure.limited());
    pressure.observe(11,0);
    pressure.observe(11,0);
    pressure.observe(36,0);
    assert(pressure.limited());
    for (int i=0;i<12;++i) pressure.observe(10,1);
    assert(!pressure.limited());
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> ctx;
    HRESULT hr=D3D11CreateDevice(nullptr,D3D_DRIVER_TYPE_HARDWARE,nullptr,0,nullptr,0,
                                 D3D11_SDK_VERSION,&device,nullptr,&ctx);
    if (FAILED(hr)) return 77;
    hexen::ReadbackStats stats;
    hexen::ReadbackStats traced;
    hexen::GpuReadback diagnostic(traced);
    diagnostic.init(device.Get(),1);
    diagnostic.trace.clock=[] {
        return std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count();
    };
    hexen::GpuReadback ring(stats);
    assert(!ring.enabled());
    ring.init(device.Get(),2,true,true);
    assert(ring.enabled());
    ComPtr<ID3D11Texture2D> last;
    for (auto format : {DXGI_FORMAT_B8G8R8A8_UNORM,DXGI_FORMAT_R16G16B16A16_FLOAT,
                        DXGI_FORMAT_R10G10B10A2_UNORM}) {
        const UINT bpp=format==DXGI_FORMAT_R16G16B16A16_FLOAT ? 8 : 4;
        const UINT pitch=127*bpp;
        D3D11_TEXTURE2D_DESC d{};
        d.Width=127; d.Height=47; d.Format=format;
        d.MipLevels=d.ArraySize=d.SampleDesc.Count=1;
        d.Usage=D3D11_USAGE_DEFAULT;
        ComPtr<ID3D11Texture2D> src;
        assert(SUCCEEDED(device->CreateTexture2D(&d,nullptr,&src)));
        std::vector<unsigned char> pixels(pitch*d.Height);
        D3D11_MAPPED_SUBRESOURCE mapped{};
        hexen::ReadbackStamp stamp{};
        // Exercise release, in-flight protection and reallocation with real
        // textures for each format. The most recent image must survive.
        {
            hexen::ReadbackStats memory;
            hexen::GpuReadback adaptive(memory);
            adaptive.init(device.Get(),-1);
            ComPtr<IDXGIDevice2> queue;
            assert(SUCCEEDED(device.As(&queue)));
            D3D11_BOX full{0,0,0,d.Width,d.Height,1};
            ComPtr<ID3D11Texture2D> retained;
            assert(!adaptive.limited());
            adaptive.upload_gate.wait(1,memory);
            assert(!memory.gate_waits && !memory.gate_issued);
            for (int gate=0;gate<3;++gate) {
                ctx->UpdateSubresource(src.Get(),0,nullptr,pixels.data(),pitch,0);
                adaptive.mark_upload();
                adaptive.upload_gate.wait(1500,memory);
                assert(memory.gate_issued==uint64_t(gate+1));
                assert(!memory.gate_failures && !memory.gate_expired);
            }
            for (int pass=0;pass<3;++pass) {
                for (int i=0;i<2;++i) {
                    std::fill(pixels.begin(),pixels.end(),static_cast<unsigned char>(pass*2+i));
                    ctx->UpdateSubresource(src.Get(),0,nullptr,pixels.data(),pitch,0);
                    assert(adaptive.submit(device.Get(),ctx.Get(),src.Get(),full,{double(pass*2+i)})==S_OK);
                }
                assert(adaptive.pending()==2);
                if (pass==1) {
                    adaptive.observe(35,9);
                    assert(adaptive.limited());
                    for (int i=0;i<60;++i) adaptive.observe(35,1);
                    assert(!memory.spare_releases);
                }
                HANDLE done=CreateEventW(nullptr,TRUE,FALSE,nullptr);
                assert(done && SUCCEEDED(queue->EnqueueSetEvent(done)));
                assert(WaitForSingleObject(done,3000)==WAIT_OBJECT_0);
                CloseHandle(done);
                assert(adaptive.take(ctx.Get(),retained,mapped,stamp)==S_OK);
                assert(stamp.arrival==pass*2+1);
                for (UINT y=0;y<d.Height;++y)
                    assert(!std::memcmp(static_cast<unsigned char*>(mapped.pData)+y*mapped.RowPitch,
                                        pixels.data()+y*pitch,pitch));
                ctx->Unmap(retained.Get(),0);
                if (pass==1) {
                    adaptive.observe(35,1);
                    assert(memory.spare_releases==1);
                    for (int i=0;i<12;++i) adaptive.observe(9,1);
                }
                if (pass==2) {
                    adaptive.observe(35,9);
                    for (int i=0;i<59;++i) adaptive.observe(35,1);
                    assert(memory.spare_releases==1);
                    adaptive.observe(35,1);
                    assert(memory.spare_releases==2);
                }
            }
        }
        for (int n=1;n<=12;++n) {
            const D3D11_BOX box=n>=10 ? D3D11_BOX{0,0,0,d.Width,d.Height,1}
                                      : D3D11_BOX{7,4,0,UINT(n>6?119:121),43,1};
            auto submit=[&](int key) {
                for (size_t i=0;i<pixels.size();++i) pixels[i]=(i*13+key)%251;
                ctx->UpdateSubresource(src.Get(),0,nullptr,pixels.data(),pitch,0);
                assert(ring.submit(device.Get(),ctx.Get(),src.Get(),box,{double(key)})==S_OK);
            };
            const bool pair=n%2==0;
            if (pair) submit(0);
            submit(n);
            assert(ring.full()==pair);
            if (pair) assert(FAILED(ring.submit(device.Get(),ctx.Get(),src.Get(),box,{})));
            if (n==1) ring.invalidate();
            // A separate fence makes both slots ready before selection.
            ComPtr<IDXGIDevice2> dxgi;
            assert(SUCCEEDED(device.As(&dxgi)));
            HANDLE fence=CreateEventW(nullptr,TRUE,FALSE,nullptr);
            assert(fence && SUCCEEDED(dxgi->EnqueueSetEvent(fence)));
            assert(WaitForSingleObject(fence,3000)==WAIT_OBJECT_0);
            CloseHandle(fence);
            assert(WaitForSingleObject(ring.oldest_event(),1000)==WAIT_OBJECT_0);
            hr=ring.take(ctx.Get(),last,mapped,stamp);
            if (n==1) { assert(hr==S_FALSE && !ring.pending()); continue; }
            assert(hr==S_OK && stamp.arrival==n);
            for (UINT y=0;y<box.bottom-box.top;++y)
                assert(!std::memcmp(static_cast<unsigned char*>(mapped.pData)+y*mapped.RowPitch,
                                    pixels.data()+(y+box.top)*pitch+box.left*bpp,(box.right-box.left)*bpp));
            ctx->Unmap(last.Get(),0);
            assert(ring.take(ctx.Get(),last,mapped,stamp)==S_FALSE);
            assert(!ring.pending());
            diagnostic.trace_acquire(ctx.Get());
            hexen::ReadbackStamp request{double(n)};
            request.pre_wait=.25;
            assert(diagnostic.submit(device.Get(),ctx.Get(),src.Get(),box,request)==S_OK);
            assert(diagnostic.pending_since()==double(n)-.25);
            diagnostic.observe_trace();
            assert(!traced.trace_failures);
            assert(diagnostic.take(ctx.Get(),last,mapped,stamp)==S_OK && stamp.arrival==n);
            assert(stamp.pre_wait==.25);
            diagnostic.trace.finish(traced,stamp.arrival,stamp.arrival+1,stamp.arrival-0.5);
            diagnostic.trace_cpu(ctx.Get());
            diagnostic.trace_upload(ctx.Get());
            diagnostic.trace_presentation(ctx.Get());
            const auto& sample=traced.trace.back();
            assert(sample.thread_id==GetCurrentThreadId() && sample.start_ms>=0);
            assert(sample.callback_age==0.5 && sample.source_offset==-1);
            assert(sample.queued<=sample.touched && sample.touched<=sample.completed &&
                   sample.completed<=sample.mapped && sample.before_acquire<=sample.queued);
            for (UINT y=0;y<box.bottom-box.top;++y)
                assert(!std::memcmp(static_cast<unsigned char*>(mapped.pData)+y*mapped.RowPitch,
                                    pixels.data()+(y+box.top)*pitch+box.left*bpp,(box.right-box.left)*bpp));
            ctx->Unmap(last.Get(),0);
        }
    }
    assert(stats.submitted==54 && stats.invalidated==3 && stats.consumed==33 &&
           stats.superseded==18 && stats.peak==2 && !stats.fallback);
    assert(stats.full_copies==15);
    assert(traced.trace.size()==33 && traced.trace.front().before_acquire==-1);
    assert(traced.trace[1].prior_present>=0 && traced.trace[1].prior_present<=traced.trace[1].before_acquire);
    assert(traced.trace[1].prior_upload>=0 && traced.trace[1].prior_upload<=traced.trace[1].before_acquire);
    assert(traced.trace[1].prior_cpu>=0 && traced.trace[1].prior_cpu<=traced.trace[1].before_acquire);
    assert(traced.trace[1].cpu_to_upload>=0 && traced.trace.front().prior_cpu<0);
    assert(!traced.trace[0].surface && traced.trace[1].surface &&
           traced.trace[2].surface && !traced.trace[3].surface && traced.trace[1].before_acquire>=0);
    assert(stats.gpu_ms.size()+stats.timing_missed<=stats.consumed);
}
