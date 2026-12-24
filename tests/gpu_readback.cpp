#define NOMINMAX
#include "gpu_readback.hpp"
#include "presentation_policy.hpp"
#include <cassert>
#include <chrono>
#include <cstring>
#include <vector>
#include <cstdio>

using Microsoft::WRL::ComPtr;

// Optional CPU-only timing fixture. Alternate order and verify every mask.
static int benchmark_masks() {
    constexpr int w=384,h=224;
    std::vector<float> ref(3*w*h),cur(ref.size());
    auto row=[&](int y) { return ref.data()+3*w*y; };
    unsigned seed=17;
    for (auto& c:ref) {
        seed=1664525u*seed+1013904223u;
        c=(seed>>24)/255.f;
    }
    hexen::RegionGuard a,b;
    for(int stress:{0,1}) {
        std::vector<double> scalar,neon;
        for(int t=0;t<212;++t) {
            const int dx=t%9-4,dy=t%5-2;
            for(int y=0;y<h;++y)
                for(int x=0;x<w;++x)
                    for(int k=0;k<3;++k)
                        cur[3*(w*y+x)+k]=ref[3*(w*((h+y-dy)%h)+(w+x-dx)%w)+k]+
                            ((stress && x%96<16) ? .4f : .01f);
            auto measure=[&](auto& times,auto run) {
                using clock=std::chrono::steady_clock;
                auto start=clock::now();
                bool valid=run();
                auto stop=clock::now();
                if(t>=12) times.push_back(std::chrono::duration<double,std::micro>(stop-start).count());
                return valid;
            };
            bool sa=false,sb=false;
            auto control=[&]{sa=measure(scalar,[&]{return a.build<false>(row,cur.data(),w,h,dx,dy);});};
            auto candidate=[&]{sb=measure(neon,[&]{return b.build(row,cur.data(),w,h,dx,dy);});};
            if (t%2) {control(); candidate();} else {candidate(); control();}
            if(sa!=sb || a.cleared!=b.cleared || a.visibility()!=b.visibility()) return 1;
        }
        std::sort(scalar.begin(),scalar.end());
        std::sort(neon.begin(),neon.end());
        std::printf("patches=%d samples=200 scalar_us median=%.2f p95=%.2f neon_us median=%.2f p95=%.2f\n",
                    stress,scalar[99],scalar[189],neon[99],neon[189]);
    }
    return 0;
}

int main(int argc,char** argv) {
    if(argc==2 && !std::strcmp(argv[1],"--mask-bench")) return benchmark_masks();
    {
        using namespace hexen;
        FeatureProfile x{73,true,false,true}, x2{81,true,true,true}, unknown{0,false,false,false};
        assert(x.initial_boost_index()==2 && x.initial_preset("preset-b")=="1x_384");
        assert(x.initial_preset("preset-a")=="1x_320");
        assert(x2.initial_boost_index()==1 && x2.initial_preset("preset-b")=="1x_640");
        assert(x2.initial_preset("preset-a")=="1x_384" && x2.initial_preset("custom").empty());
        assert(unknown.initial_preset("preset-b")=="1x_384");
        assert(!x.sparse_motion() && !x.auto_output() && x.matches("v73") && !x.matches("v81"));
        assert(x2.sparse_motion() && x2.auto_output() && !x2.matches("v73") && x2.matches("v81"));
        assert(!unknown.auto_output() && !unknown.sparse_motion() && unknown.matches(""));
        x2.hdr_texture=false;
        assert(!x2.auto_output() && x2.sparse_motion());
        x2.hdr_texture=true; x2.adreno_ready=false;
        assert(!x2.auto_output() && x2.sparse_motion());
        x2.npu_ready=false;
        assert(!x2.sparse_motion());
        for(int q=-1;q<=2;++q) {
            assert(FeatureProfile::sync_midpoints(q,false,true)==(q==0 || q==2));
            assert(!FeatureProfile::sync_midpoints(q,true,true));
            assert(!FeatureProfile::sync_midpoints(q,false,false));
        }
        assert(next_output(Output::Auto)==Output::Compatible);
        assert(next_output(Output::Compatible)==Output::Auto);
        assert(next_rate(Rate::Full)==Rate::Adaptive && next_rate(Rate::Adaptive)==Rate::AdaptiveHalf && next_rate(Rate::AdaptiveHalf)==Rate::Full);
        assert(next_rate(Rate::Quarter)==Rate::Full && next_rate(Rate::Half)==Rate::Full);
        for (auto p:{Output::Auto,Output::Compatible,Output::LabPadded,Output::LabOpaque})
            for(int mask=0;mask<64;++mask) {
                const bool gpu=mask&1;
                const bool actual=exact_window(p,gpu,mask&2,mask&4,mask&8,mask&16,mask&32);
                const bool allowed=(mask&62)==30 && (p==Output::Auto || (gpu && p==Output::LabOpaque));
                assert(actual==allowed);
            }
        for(auto rate:{Rate::Full,Rate::Half,Rate::Quarter}) {
            EffectClock clock;
            for(int i=0;i<16;++i) {
                assert(clock.take(1+16*i,0,rate)==(i%int(rate)==0));
                assert(!clock.take(1+16*i,0,rate));
            }
            assert(clock.take(250,.45f,rate) && clock.reset_at==250);
            clock.urgent=true;
            assert(clock.take(270,0,rate));
            assert(clock.take(500,0,rate) && clock.reset_at==500);
        }
        EffectClock smart;
        const auto mode=Rate::AdaptiveHalf;
        for(int i=0;i<20;++i) {
            const double at=10+i*20;
            assert(smart.take(at,.015f,mode,18)==(i%2==0));
            assert(smart.claim_warp(at)==bool(i%2));
            assert(!smart.claim_warp(at));
            assert(!smart.take(at,.4f,mode));
        }
        assert(smart.take(410,.14f,mode) && smart.take(430,.01f,mode));
        assert(!smart.take(450,.01f,mode));
        smart.urgent=true;
        assert(smart.take(470,.01f,mode) && !smart.claim_warp(450));
        assert(smart.take(490,.4f,mode) && smart.cut_at==490);
        assert(smart.take(510,.01f,mode,60) && smart.saturated);
        assert(!smart.take(530,.01f,mode,15) && !smart.saturated);
        EffectClock load;
        for(int i=1;i<=16;++i)
            assert(load.take(i*16,.05f,Rate::Adaptive,42));
        assert(load.interval==1 && load.saturated);
        assert(!load.take(272,.05f,Rate::Adaptive,20));
        assert(load.interval==2 && !load.saturated);
        for(int i=18;i<=26;++i) load.take(i*16,.005f,Rate::Adaptive,42);
        assert(load.interval==4 && !load.saturated);
        HostCadence host;
        std::vector<float> grid(3*384*224,.75f);
        assert(!host.defer(grid,384,224,100,Rate::Quarter));
        assert(host.defer(grid,384,224,116,Rate::Quarter));
        std::fill(grid.begin(),grid.end(),.01f);
        assert(!host.defer(grid,384,224,132,Rate::Quarter) && host.clock.cut_at==132);
        host.reset();
        assert(host.clock.cut_at==0 && !host.defer(grid,384,224,150,Rate::Full));
        EffectClock adaptive;
        for(int i=1;i<=12;++i) adaptive.take(i*12,.007f,Rate::Adaptive);
        assert(adaptive.interval==4);
        assert(adaptive.take(170,.18f,Rate::Adaptive) && adaptive.interval==1);
        assert(adaptive.take(184,0,Rate::Quarter) && adaptive.reset_at==184);
        assert(!adaptive.take(200,0,Rate::Quarter));
        assert(adaptive.take(305,0,Rate::Quarter));
    }
    {
        using hexen::hybrid_age_weight;
        assert(hybrid_age_weight(110,12,8,52,false,true)==1);
        assert(hybrid_age_weight(110,12,8,52,false,false)==0);
        assert(hybrid_age_weight(110,84,8,52,false,true)==0);
        assert(hybrid_age_weight(95,12,8,17,false,true)==0);
        assert(hybrid_age_weight(130,12,8,52,false,true)==.5f);
        assert(hybrid_age_weight(161,12,33,100,false,true)==0);
        assert(hybrid_age_weight(800,12,8,52,true,true)==1);
        assert(hybrid_age_weight(1,12,8,NAN,false,true)==0);
        hexen::RegionGuard guard;
        // Cover full and partial tiles, offscreen borders, nonfinite inputs,
        // threshold ties and the 25/26-of-64 rejection boundary.
        for(int width:{23,384}) {
            const int height=27;
            std::vector<float> a(width*height*3,.25f),b(a);
            for (int n:{0,25,26,63}) {
                b=a;
                for(int i=0;i<n;++i) b[3*((i/8)*width+i%8)]+=1.f;
                b[3*(width+9)]=NAN;
                b[3*(width+16)]=.70f;
                auto sample=[&](int y){ return a.data()+3*y*width; };
                for(int dx:{-5,0,3}) for(int dy:{-1,0,4}) {
                    hexen::RegionGuard scalar;
                    bool expected=scalar.build<false>(sample,b.data(),width,height,dx,dy);
                    assert(guard.build(sample,b.data(),width,height,dx,dy)==expected);
                    assert(guard.cleared==scalar.cleared && guard.visibility()==scalar.visibility());
                }
            }
        }
        constexpr int w=192,h=112;
        std::vector<float> ref(w*h*3);
        for (int i=0;i<w*h*3;++i) ref[i]=float((unsigned(i)*2654435761u>>24)&255)/255;
        auto current=ref;
        for (int y=48;y<64;++y) for (int x=80;x<104;++x)
            std::fill_n(current.data()+(y*w+x)*3,3,0.f);
        int dx=9,dy=9;
        assert(hexen::RegionGuard::recover(ref.data(),current.data(),w,h,dx,dy));
        assert(!dx && !dy);
        auto row=[&](int y){return ref.data()+3*y*w;};
        assert(guard.build(row,current.data(),w,h,dx,dy));
        assert(!guard.valid(50*w+93) && guard.valid(45*w+93));
        assert(guard.cleared==16*24);
        assert(guard.build(row,ref.data(),w,h,0,0) && guard.cleared==0);
        std::fill(current.begin(),current.end(),1.f);
        assert(!guard.build(row,current.data(),w,h,0,0));
        assert(!hexen::RegionGuard::recover(ref.data(),current.data(),w,h,dx,dy));
        assert(!hexen::RegionGuard::recover(current.data(),current.data(),w,h,dx,dy));
        assert(!hexen::RegionGuard::refine(ref.data(),current.data(),w,h,dx,dy));
        assert(!hexen::RegionGuard::refine(ref.data(),ref.data(),w,h,dx,dy));
        // Independent pseudo-random texture so the vote cannot use a
        // repeating row pattern. Translate in both axes and both directions.
        unsigned seed=31;
        for (float& sample:ref) {
            seed=seed*1664525u+1013904223u;
            sample=float(seed>>24)/255.f;
        }
        for (int dir : {-1,1}) {
            for (int y=2;y<h-2;++y) for (int x=5;x<w-5;++x)
                std::copy_n(ref.data()+3*(y*w+x),3,current.data()+3*((y-2*dir)*w+x+5*dir));
            dx=dy=0;
            assert(hexen::RegionGuard::refine(ref.data(),current.data(),w,h,dx,dy));
            assert(dx==5*dir && dy==-2*dir);
            assert(!hexen::RegionGuard::refine(ref.data(),current.data(),w,h,dx,dy));
            float sx=.5f,sy=.5f;
            assert(hexen::RegionGuard::phase(ref.data(),current.data(),w,h,dx,dy,sx,sy));
            assert(std::abs(sx)<.03f && std::abs(sy)<.03f);
        }
        hexen::EffectPredictor predictor;
        std::vector<float> old(ref.size(),.02f), key(ref.size(),.03f), newer=ref, next=ref;
        for(auto& c:newer) c+=.01f;
        for(auto& c:next) c+=.02f;
        assert(&predictor.apply(ref,old,w,h,10,20,newer.data(),0,0)==&old);
        const auto& advanced=predictor.apply(newer,key,w,h,50,90,next.data(),0,0);
        assert(advanced[0]>.03f && advanced[0]<=.03251f && key[0]==.03f);
        const auto& reversed=predictor.apply(newer,key,w,h,50,91,ref.data(),0,0);
        assert(reversed[0]<.03f && reversed[0]>=.02449f);
        assert(predictor.apply(newer,key,w,h,50,94,newer.data(),0,0)==key);
        assert(&predictor.apply(newer,key,w,h,50,205,next.data(),0,0)==&key);
        predictor.clear();
        assert(&predictor.apply(newer,key,w,h,50,90,next.data(),0,0)==&key);
        assert(&predictor.apply(ref,old,w,h,75,74,next.data(),0,0)==&old);
        dx=21;
        assert(!hexen::RegionGuard::refine(ref.data(),current.data(),w,h,dx,dy));

        // Continuous-scene detection and extended Async age curve (never blank on continuous pan spikes)
        assert(hexen::is_continuous_scene(ref.data(), ref.data(), w, h));
        // Translated same-scene frame stays continuous
        std::vector<float> panned(ref.size(), 0.25f);
        for (int y = 0; y < h; ++y)
            for (int x = 18; x < w; ++x)
                std::copy_n(ref.data() + 3 * (y * w + (x - 18)), 3, panned.data() + 3 * (y * w + x));
        assert(hexen::is_continuous_scene(ref.data(), panned.data(), w, h));
        // True scene cut (dark scene vs bright white menu) is rejected
        std::vector<float> dark(ref.size(), 0.08f), bright(ref.size(), 0.88f);
        assert(!hexen::is_continuous_scene(dark.data(), bright.data(), w, h));
        assert(hexen::continuous_async_age_weight(110, 12, 8, 52, false, true, true) == 1.0f);
        assert(hexen::continuous_async_age_weight(220, 40, 16, 20, false, true, true) == 0.72f);
        assert(hexen::continuous_async_age_weight(220, 40, 16, 20, false, true, false) == 0.0f);
        assert(hexen::continuous_async_age_weight(395, 40, 16, 20, false, true, true) > 0.30f);
        assert(hexen::continuous_async_age_weight(460, 40, 16, 20, false, true, true) == 0.0f);
    }
    {
        using B=hexen::RefreshBudget;
        assert(B::join_budget(10,19)==21);
        assert(B::join_budget(22,18)==20);
        assert(B::join_budget(23,20)==0);
        assert(B::join_budget(10,22)==0);
        assert(B::join_budget(10,0)==0);
        assert(B::join_budget(-1,18)==0);
        assert(B::power_limited(3100,101,43,1,true));
        assert(B::power_limited(500,100,24,0,true));
        assert(!B::power_limited(3100,100,51,1,true));
        assert(!B::power_limited(500,100,42,1,true));
        assert(!B::power_limited(500,100,60,-1,true));
        assert(!B::power_limited(500,100,60,1,false));
        assert(!B::power_limited(500,510,55,1,true));
        // Phase 1C adaptive stall delay & VBlank phase snap checks
        assert(B::adaptive_delay_ms(36, 0.0) == 36);
        assert(B::adaptive_delay_ms(36, 8.33) == 36);   // 120 FPS unchanged
        assert(B::adaptive_delay_ms(36, 16.67) == 36);  // 60 FPS unchanged
        assert(B::adaptive_delay_ms(36, 22.22) == 36);  // 45 FPS unchanged
        assert(B::adaptive_delay_ms(36, 32.8) == 42);   // 30.5 FPS bandwidth
        assert(B::adaptive_delay_ms(36, 37.0) == 48);   // 27 FPS Clair Obscur
        assert(B::adaptive_delay_ms(36, 48.0) == 56);   // 20.8 FPS clamped at 56 ms
        assert(B::adaptive_delay_ms(0, 37.0) == 0);
        // VBlank snap: raw_left=10, compose=5.5, finish=17.0, 120Hz (8.33ms), next_vb=4.0 -> grid 20.66ms -> slack=3.66ms -> extra=3.16ms
        {
            const double snapped = B::snap_remaining_to_vblank(10.0, 30.0, 5.5, 8.3333, 4.0);
            assert(snapped > 13.0 && snapped < 13.3);
            // Respect 58 ms total ceiling: elapsed=46 + raw_left=10 -> headroom=2.0 ms
            const double capped = B::snap_remaining_to_vblank(10.0, 46.0, 5.5, 8.3333, 4.0);
            assert(std::fabs(capped - 12.0) < 1e-6);
            // Invalid period or zero left returns raw_left unchanged
            assert(B::snap_remaining_to_vblank(0.0, 30.0, 5.5, 8.3333, 4.0) == 0.0);
            assert(B::snap_remaining_to_vblank(10.0, 30.0, 5.5, 0.0, 4.0) == 10.0);
        }
        HANDLE event=CreateEventW(nullptr,TRUE,FALSE,nullptr);
        assert(event);
        {
            hexen::CompletionProbe probe;
            assert(probe.start(event,[] { return 123.; }));
            for (int i=1;i<=10;++i) {
                ResetEvent(event);
                probe.watch(i);
                assert(probe.observed()==-i);
                SetEvent(event);
                for (int t=0;t<200 && probe.observed()<0;++t) Sleep(1);
                assert(probe.observed()==123.);
            }
            ResetEvent(event);
            probe.watch(11); // shutdown must not depend on GPU progress
        }
        CloseHandle(event);
    }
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
    ring.init(device.Get(),2,true,true,diagnostic.trace.clock);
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
                    assert(!adaptive.can_handoff());
                    assert(adaptive.submit(device.Get(),ctx.Get(),src.Get(),full,{70})==S_OK);
                    assert(WaitForSingleObject(adaptive.oldest_event(),3000)==WAIT_OBJECT_0);
                    assert(adaptive.can_handoff());
                    assert(!adaptive.allow_handoff(105,false));
                    assert(adaptive.allow_handoff(105,true));
                    assert(!adaptive.allow_handoff(135,true));
                    adaptive.observe(65,1);
                    for (int i=0;i<6;++i) {
                        assert(!adaptive.allow_handoff(105,true));
                        adaptive.observe(35,1);
                    }
                    assert(adaptive.allow_handoff(105,true));
                    // Normal admission cannot use the spare while limited.
                    assert(adaptive.submit(device.Get(),ctx.Get(),src.Get(),full,{71})==E_UNEXPECTED);
                    std::fill(pixels.begin(),pixels.end(),93);
                    ctx->UpdateSubresource(src.Get(),0,nullptr,pixels.data(),pitch,0);
                    assert(adaptive.submit(device.Get(),ctx.Get(),src.Get(),full,{72},true)==S_OK);
                    assert(memory.handoffs==1 && !adaptive.can_handoff());
                    assert(adaptive.submit(device.Get(),ctx.Get(),src.Get(),full,{73},true)==E_UNEXPECTED);
                    HANDLE retired=CreateEventW(nullptr,TRUE,FALSE,nullptr);
                    assert(retired && SUCCEEDED(queue->EnqueueSetEvent(retired)));
                    assert(WaitForSingleObject(retired,3000)==WAIT_OBJECT_0);
                    CloseHandle(retired);
                    assert(adaptive.take(ctx.Get(),retained,mapped,stamp)==S_OK && stamp.arrival==72);
                    for (UINT y=0;y<d.Height;++y)
                        assert(!std::memcmp(static_cast<unsigned char*>(mapped.pData)+y*mapped.RowPitch,
                                            pixels.data()+y*pitch,pitch));
                    ctx->Unmap(retained.Get(),0);
                    // The second slot stays available while handoffs are
                    // common, then returns to the usual release policy.
                    for (int i=0;i<59;++i) adaptive.observe(35,1);
                    assert(memory.spare_releases==2);
                    adaptive.observe(35,1);
                    assert(memory.spare_releases==3);
                    assert(adaptive.submit(device.Get(),ctx.Get(),src.Get(),full,{74})==S_OK);
                    adaptive.invalidate();
                    assert(!adaptive.can_handoff());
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
