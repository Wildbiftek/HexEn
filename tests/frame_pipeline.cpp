#include "camera_alignment.hpp"
#include "frame_pipeline.hpp"
#include "submission_window.hpp"
#include "late_view.hpp"
#include <cassert>
#include <vector>
#include <cstdio>
using namespace hexen::pipeline;
using namespace hexen;
static_assert(shared_sync_input(1,320,192,384,224));
static_assert(!shared_sync_input(0,320,192,384,224));
static_assert(!shared_sync_input(1,0,0,384,224));
static_assert(!shared_sync_input(1,320,192,384,256));
static_assert(matched_layout("1x_448",false,0,0,448,256));
static_assert(matched_layout("2x_512",true,0,0,512,288));
static_assert(matched_layout("2x_384_512",true,384,224,512,288));
static_assert(!matched_layout("2x_384_512",true,384,224,512,320));
static_assert(!matched_layout("2x_512",false,0,0,512,288));
static_assert(!matched_layout("1x_4k_ref",false,0,0,640,360));
static void check_submission_window() {
    FinalDrawPolicy policy;
    FinalDrawPolicy::Stats counts;
    double frame_ms=100;
    auto cadence=[&](unsigned frames, double delta, unsigned faults=0) {
        while (frames--) policy.observe(frame_ms+=delta,faults,counts);
        return policy.enabled;
    };
    assert(!cadence(60,16.67) && !cadence(31,8.33));
    assert(cadence(70,8.33) && cadence(40,12));
    assert(!cadence(1,8,1) && !cadence(20,8,1));
    assert(cadence(60,8,1) && !cadence(1,41,1));
    assert(cadence(80,8,1) && !cadence(45,16.67,1));
    assert(counts.entries==3 && counts.exits==3);
    ProxyRouter router;
    ProxyRouter::Stats stats;
    double t=10;
    auto samples=[&](int count,double frame,double delay) {
        while (count--) {
            t+=frame;
            router.begin(t,stats);
            router.observe(router.epoch,t,frame,delay,stats);
        }
    };
    samples(12,16,1);
    samples(1,16,60);
    samples(11,16,1);
    assert(!router.uses_compute());
    samples(12,35,25);
    assert(router.uses_compute() && stats.trials==1);
    router.observe(router.epoch-1,t+1,12,30,stats);
    assert(!router.count);
    samples(12,35,5);
    assert(stats.kept==1);
    samples(24,16,2);
    assert(!router.uses_compute() && stats.quiet==1);
    samples(24,33,25);
    samples(12,45,2);
    assert(!router.uses_compute() && stats.rejected==1);
    samples(48,33,25);
    samples(12,33,24);
    assert(!router.uses_compute() && stats.rejected==2);
    samples(48,33,25);
    samples(12,33,5);
    samples(24,33,28);
    assert(!router.uses_compute() && stats.slow==1);
    samples(24,33,25);
    assert(router.uses_compute());
    assert(!router.begin(t+500,stats) && stats.resets==1);
    assert(stats.no_gain==1 && stats.lost_cadence==1);
    t+=500;
    samples(12,36,26);
    assert(router.uses_compute());
    router.admission(1,stats);
    assert(!router.uses_compute() && stats.timeout_exits==1);
    SlotForecast f;
    assert(!f.predict(10));
    f.observe(10,110);
    assert(f.predict(112) && !f.predict(109) && !f.predict(361));
    f.observe(114,115);
    f.observe(116,117);
    assert(!f.predict(118));
    f.observe(500,525);
    assert(!f.predict(526));  // no stale debt after a pause
    samples(48,33,25);
    assert(router.uses_compute());
    router.admission(2,stats,t);
    assert(!router.uses_compute() && router.cooldown==36);
    router.admission(2,stats,t+2);
    assert(!stats.extensions);
    router.admission(3,stats,t+100);
    assert(router.cooldown==72 && stats.extensions==1);
    router.admission(4,stats,t+200);
    router.admission(5,stats,t+300);
    t+=300;
    samples(1,40,20);
    assert(router.cooldown==143 && stats.max_hold==144 && stats.held==1);
    samples(60,90,21);
    assert(!router.cooldown);
    router.admission(6,stats,t);
    assert(router.cooldown==36 && stats.extensions==3);
    // Steady-compute router guard (--dx12-early-pickup):
    // Tolerates natural scene-orbit frame-time swings when Node-1 compute cuts
    // proxy wait by >=8ms & >=60%, never evicts established compute on stale
    // startup period, yet still rejects true >35% slowdowns, lost wait gains,
    // quiet 60 Hz idle, and admission timeouts.
    {
        ProxyRouter sr;
        sr.steady_compute = true;
        ProxyRouter::Stats sstats;
        double st = 10.0;
        auto srun = [&](int count, double frame, double delay) {
            while (count--) {
                st += frame;
                sr.begin(st, sstats);
                sr.observe(sr.epoch, st, frame, delay, sstats);
            }
        };
        srun(12, 34.9, 28.7);
        assert(sr.uses_compute() && sstats.trials == 1);
        // Variable scene orbit: 34.9 -> 45.5 ms (+30%), but wait drops 28.7 -> 3.8 ms (-87%): KEPT!
        srun(12, 45.5, 3.8);
        assert(sr.uses_compute() && sstats.kept == 1 && sstats.rejected == 0);
        // Heavier vista mid-run (48 ms) while wait stays 3.5 ms: stays on Compute!
        srun(36, 48.0, 3.5);
        assert(sr.uses_compute() && sstats.slow == 0);
        // Quiet 60 Hz idle still returns cleanly to Graphics.
        srun(24, 16.0, 2.0);
        assert(!sr.uses_compute() && sstats.quiet == 1);
        // Severe >35% slowdown during Trial (33 -> 48 ms) is still rejected with shorter cooldown 12.
        srun(24, 33.0, 25.0);
        assert(sr.uses_compute());
        srun(12, 48.0, 3.0);
        assert(!sr.uses_compute() && sstats.rejected == 1 && sr.cooldown == 12);
        // Lost wait gain in established Compute still retreats after 2 windows.
        srun(24, 33.0, 25.0);
        assert(sr.uses_compute());
        srun(12, 33.0, 4.0);
        assert(sr.uses_compute());
        srun(24, 33.0, 24.0);
        assert(!sr.uses_compute() && sstats.slow == 1);
        // Admission timeout still retreats immediately.
        srun(24, 33.0, 25.0);
        assert(sr.uses_compute());
        sr.admission(1, sstats);
        assert(!sr.uses_compute() && sstats.timeout_exits == 1);
    }
    ProxyStage pair;
    std::vector<float> a{1,2,3},b{4,5},p{6},q{7};
    assert(!pair.take(0,p,q));
    pair.prepare(1,a,b);
    assert(!pair.take(2,p,q) && p[0]==6 && q[0]==7);
    assert(!pair.take(1,p,q));
    pair.prepare(3,b,a);
    pair.prepare(4,a,b);
    assert(pair.take(4,p,q) && p==a && q==b);
    assert(!pair.take(4,p,q));
    p[0]=8;
    assert(a[0]==1 && pair.first[0]==6 && pair.second[0]==7);
    SubmissionWindow w;
    using S=SubmissionWindow;
    assert(!w.decide(S::Pace,12,4,false).wait_ms);
    assert(!w.decide(S::Pace,38,0,true).wait_ms && w.pressure);
    assert(w.decide(S::Pace,36,3,false).wait_ms==6);
    assert(w.decide(S::Pace,48,5,false).wait_ms==2);
    assert(!w.decide(S::Pace,50,5,false).wait_ms);
    assert(!w.decide(S::Pace,38,1,false).wait_ms);
    assert(!w.decide(S::Pace,38,12,false).wait_ms);
    assert(w.decide(S::Rush,38,1,false).split);
    assert(!w.decide(S::Rush,38,5,false).split);
    assert(!w.decide(S::Rush,38,-1,false).split);
    assert(!w.decide(S::Rush,101,1,false).split && !w.pressure);
    w.decide(S::Pace,40,4,false);
    for (int i=0;i<6;i++) w.decide(S::Pace,10,5,false);
    assert(!w.pressure);
}

static void check_sync_input() {
    SyncInputPolicy gate;
    double t=0;
    auto window=[&](double gap,int slow) {
        for(int i=0;i<32;++i) {
            t+=gap;
            gate.observe(t,t+(i<slow ? 5 : 1));
        }
        return gate.shared;
    };
    assert(!window(33,32));
    assert(!window(20,7));
    assert(window(20,8));
    assert(window(26,0));
    assert(!window(30,0));
    assert(window(22,16));
    for(int i=0;i<15;i++) assert(window(19,0));
    assert(!window(19,0)); // periodic control to detect cleared contention
    assert(window(21,16));
    gate.observe(t+200,t+201);
    assert(!gate.shared && !gate.samples);
    gate.observe(t,t-1);
    assert(!gate.shared && !gate.samples);
}

static void check_matched_sync_blocker() {
    auto eligible = []() {
        MatchedSyncGate g;
        g.sync_player = true;
        g.tested_hardware = true;
        g.target_window = true;
        g.hdr = true;
        g.family_ok = true;
        g.pure_proxy = true;
        g.grid_layout_ok = true;
        return g;
    };
    assert(matched_sync_blocker(eligible()) == nullptr);
    auto check_blocked = [&](auto mutate, const char* needle) {
        MatchedSyncGate g = eligible();
        mutate(g);
        const char* reason = matched_sync_blocker(g);
        assert(reason != nullptr);
        assert(std::string_view(reason).find(needle) != std::string_view::npos);
    };
    check_blocked([](MatchedSyncGate& g) { g.enabled = false; }, "Effect is off");
    check_blocked([](MatchedSyncGate& g) { g.sync_player = false; }, "disabled");
    check_blocked([](MatchedSyncGate& g) { g.tested_hardware = false; }, "32.0.187.1");
    check_blocked([](MatchedSyncGate& g) {
        g.tested_hardware = false; g.selfcheck_enabled = true; g.selfcheck_checked = true; g.selfcheck_passed = false;
    }, "self-check failed");
    check_blocked([](MatchedSyncGate& g) {
        g.tested_hardware = false; g.selfcheck_enabled = true; g.selfcheck_checked = false; g.selfcheck_passed = false;
    }, "Adreno X2-90");
    {
        MatchedSyncGate g = eligible();
        g.tested_hardware = false;
        g.selfcheck_enabled = true;
        g.selfcheck_checked = true;
        g.selfcheck_passed = true;
        assert(matched_sync_blocker(g) == nullptr);
    }
    check_blocked([](MatchedSyncGate& g) { g.dx12_failed = true; }, "DX12 failed");
    check_blocked([](MatchedSyncGate& g) { g.output = Output::Dx11; }, "Auto, DX12 or Vulkan");
    check_blocked([](MatchedSyncGate& g) { g.output = Output::Vulkan; g.vk_available = false; }, "Vulkan 1.4 Apex unavailable");
    // Explicit Output::Vulkan faulting in Sync MUST cascade Vulkan -> DX12 Sync -> CPU Sync!
    {
        MatchedSyncGate g = eligible();
        g.output = Output::Vulkan;
        g.vk_available = true;
        g.vk_failed = true;
        g.dx12_failed = false;
        assert(!matched_sync_prefers_vk(g));
        assert(matched_sync_blocker(g) == nullptr); // DX12 Sync takes over!
        g.tested_hardware = false;
        g.selfcheck_enabled = true;
        g.selfcheck_checked = true;
        g.selfcheck_passed = true;
        assert(matched_sync_blocker(g) == nullptr); // Unknown driver with DX12 selfcheck also falls back to DX12 Sync!
        g.dx12_failed = true;
        const char* both = matched_sync_blocker(g);
        assert(both != nullptr && std::string_view(both).find("Vulkan and DX12 failed") != std::string_view::npos);
    }
    {
        MatchedSyncGate g = eligible();
        g.output = Output::Vulkan;
        g.vk_available = true;
        g.tested_hardware = false;
        g.dx12_failed = true;
        assert(matched_sync_prefers_vk(g));
        assert(matched_sync_blocker(g) == nullptr);
        g.hdr = false;
        g.allow_sdr = true;
        assert(matched_sync_blocker(g) == nullptr);
    }
    // Auto + Sync (--auto-vk-sync) gating and Vulkan -> DX12 -> CPU cascade:
    {
        // Default (auto_vk_sync=false): Auto stays on DX12 Sync even when Vulkan is available.
        MatchedSyncGate g = eligible();
        g.output = Output::Auto;
        g.vk_available = true;
        g.auto_vk_sync = false;
        assert(!matched_sync_prefers_vk(g));
        assert(matched_sync_blocker(g) == nullptr);

        // Opt-in --auto-vk-sync on verified X2 whitelist -> selects Vulkan Sync (even if DX12 previously failed).
        g.auto_vk_sync = true;
        assert(matched_sync_prefers_vk(g));
        assert(matched_sync_blocker(g) == nullptr);
        g.dx12_failed = true;
        assert(matched_sync_prefers_vk(g));
        assert(matched_sync_blocker(g) == nullptr);

        // Unverified driver WITHOUT cached --verify-vk-sync pass -> NEVER selects Vulkan Sync!
        g.dx12_failed = false;
        g.tested_hardware = false;
        g.vk_sync_verified = false;
        assert(!matched_sync_prefers_vk(g));
        assert(matched_sync_blocker(g) != nullptr);

        // Unverified driver WITH cached --verify-vk-sync pass -> selects Vulkan Sync!
        g.vk_sync_verified = true;
        assert(matched_sync_prefers_vk(g));
        assert(matched_sync_blocker(g) == nullptr);

        // Cascade: Vulkan fault (vk_failed=true) on Auto + Sync MUST cascade to DX12 Sync (never skip DX12!).
        g = eligible();
        g.output = Output::Auto;
        g.auto_vk_sync = true;
        g.vk_available = true;
        g.tested_hardware = true;
        assert(matched_sync_prefers_vk(g));
        assert(matched_sync_blocker(g) == nullptr);
        g.vk_failed = true;
        assert(!matched_sync_prefers_vk(g));
        assert(matched_sync_blocker(g) == nullptr); // DX12 Sync takes over cleanly!

        // Second fault (dx12_failed=true after vk_failed=true) cascades cleanly to CPU Sync.
        g.dx12_failed = true;
        assert(!matched_sync_prefers_vk(g));
        const char* cpu_reason = matched_sync_blocker(g);
        assert(cpu_reason != nullptr && std::string_view(cpu_reason).find("DX12 failed") != std::string_view::npos);
    }
    check_blocked([](MatchedSyncGate& g) { g.sync_frame_gen = true; }, "Frame Gen");
    check_blocked([](MatchedSyncGate& g) { g.target_window = false; }, "Window WGC");
    check_blocked([](MatchedSyncGate& g) { g.hdr = false; }, "Windows HDR");
    {
        MatchedSyncGate g = eligible();
        g.hdr = false;
        g.allow_sdr = true;
        assert(matched_sync_blocker(g) == nullptr);
    }
    {
        MatchedSyncGate g = eligible();
        g.auto_preset = true;
        g.calibrated_preset = true;
        g.image_active = true;
        g.history_active = true;
        g.split_mode = 1;
        assert(matched_sync_blocker(g) == nullptr);
        g.split_mode = 4;
        assert(matched_sync_blocker(g) == nullptr);
    }
    check_blocked([](MatchedSyncGate& g) { g.split_mode = 5; }, "Loupe");
    check_blocked([](MatchedSyncGate& g) { g.post_extras = true; }, "Foveation");
    check_blocked([](MatchedSyncGate& g) { g.family_ok = false; }, "Preset A or B");
    check_blocked([](MatchedSyncGate& g) { g.pure_proxy = false; }, "pure proxy");
    check_blocked([](MatchedSyncGate& g) { g.grid_layout_ok = false; }, "native A or B grid");
    check_blocked([](MatchedSyncGate& g) { g.present_mailbox = true; }, "Mailbox");
}

int main() {
    check_matched_sync_blocker();
    check_sync_input();
    check_submission_window();
    camera::ResidualWindow input;
    camera::RealBase real{1, 30000, true};
    camera::Calibration gain{1, 8000, .001f, -.001f, true};
    assert(!input.resolve(real, gain, 33000).active);
    input.start(1, 1000);
    input.add(1, 20000, 100, 100);
    input.add(1, 25000, 5, 0);
    auto pose = input.resolve(real, gain, 33000);
    assert(pose.active && std::abs(pose.yaw - .005f) < 1e-6);
    assert(input.resolve(real, gain, 39000).yaw == pose.yaw);
    assert(!input.resolve(real, gain, 99000).active);
    input.add(1, 40000, -5, 0);
    assert(!input.resolve(real, gain, 41000).active);
    input.add(2, 42000, 7, 0);
    assert(!input.resolve(real, gain, 43000).active);
    input.start(1, 0);
    for (int i = 0; i < 300; ++i)
        input.add(1, 24000 + i, 1, 0);
    assert(!input.resolve(real, gain, 30000).active);
    Plan p;
    p.pair = true;
    p.rate = Rate::AdaptiveHalf;
    auto route = resolve(p);
    assert(route.fork && route.contains(Stage::Base) && route.contains(Stage::P2));
    assert(route.has(Stage::Base, Stage::Alignment, Route::Feed::Guide));
    assert(route.has(Stage::Base, Stage::Reconstruct, Route::Feed::Image));
    assert(route.has(Stage::Capture, Stage::Rate, Route::Feed::Image));
    assert(p.supports_tiles() && !route.contains(Stage::Prediction));
    p.mode = Mode::Sync;
    p.midpoint = true;
    assert(p.effective() == Rate::Full && resolve(p).contains(Stage::Midpoint));
    assert(!resolve(p).contains(Stage::Rate) && resolve(p).contains(Stage::Deadline));
    p.mode = Mode::Frames;
    assert(!resolve(p, true).contains(Stage::P1) && resolve(p).contains(Stage::Pair));
    p.enabled = false;
    assert(resolve(p).count == 1 && resolve(p).contains(Stage::Bypass));
    for (int mask = 0; mask < 16; ++mask) {
        Renderer r{Output::Dx12, bool(mask & 1), bool(mask & 2), bool(mask & 4), bool(mask & 8)};
        assert(r.dx12() == (mask == 7));
        for (auto request : {Output::Auto,Output::Dx12,Output::Vulkan,Output::Dx11,Output::Compatible,
                             Output::LabOpaque,Output::LabPadded}) {
            r.request=request;
            bool eligible=mask==7 && (request==Output::Auto || request==Output::Dx12);
            assert(r.dx12()==eligible && r.overlap(true,2)==eligible);
            assert(!r.overlap(false,2) && !r.overlap(true,1) && !r.overlap(true,0));
        }
    }
    constexpr int w = 384, h = 224;
    std::vector<float> a(w * h * 3), b(a.size());
    auto view = camera::View::fit(w, h, 2880, 1800, 90);
    assert(std::abs(view.f - 179.2f) < .01);
    auto texture = [](float x, float y) {
        return .5f + .15f * std::sin(x * .44f + y * .27f) + .15f * std::sin(x * .22f - y * .38f) +
               .08f * std::cos(x * .054f * y * .047f);
    };
    auto check = [&](float dx, float dy, bool rotate) {
        camera::Rotation truth(view, -std::atan(dx / view.f), std::atan(dy / view.f));
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x) {
                auto q = rotate ? truth.source(x, y) : camera::Point{x - dx, y - dy};
                for (int i = 0; i < 3; ++i) {
                    a[3 * (y * w + x) + i] = texture(x, y);
                    b[3 * (y * w + x) + i] = texture(q.x, q.y);
                }
            }
        auto est = camera::estimate(a.data(), b.data(), w, h, 2880, 1800, 90, dx, dy);
        assert(est.accepted == rotate);
        if (rotate) {
            auto q = truth.source(43, 86), r = est.inverse.source(43, 86);
            assert(std::hypot(q.x - r.x, q.y - r.y) < .4);
        }
    };
    check(0, 0, false);
    check(5.25f, -2, false);
    check(5, -2, true);
    check(-6, 3, true);
    assert(!camera::estimate(a.data(), b.data(), w, h, 0, 0, 90, -6, 3).accepted);
    std::fill(b.begin(), b.end(), .4f);
    assert(!camera::estimate(a.data(), b.data(), w, h, 2880, 1800, 90, -6, 3).accepted);
}
