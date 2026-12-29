// Deterministic WARP-compatible concurrency & timeout test for Dx12ComputeInputProducer::wait().
// Covers all four r34 Step 2 cases (A, B, C, D) without requiring Adreno hardware (CI-safe via WARP):
//   A: 90 ms job, 40 ms limit, no watcher         -> late (false), < 70 ms, 1 timeout
//   B: 90 ms job, 40 ms limit, watcher first      -> late (false), < 70 ms, 1 timeout (watcher finishes READY)
//   C: stuck job, 40 ms limit, watcher first      -> late (false), < 70 ms (never ~187 ms)
//   D: job 1 timed out, waiting on job 2 when     -> must NOT spuriously return READY; must agree with poll()
//      job 1 finishes

#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11_4.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "vk_contention_policy.hpp"
#include "vk_dx12_input_producer.hpp"

using Microsoft::WRL::ComPtr;

namespace {

void require(bool cond, const char* msg) {
    if (!cond) throw std::runtime_error(std::string("[vk_dx12_wait_cases] ") + msg);
}

double now_ms() {
    static const auto t0 = std::chrono::steady_clock::now();
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
}

ComPtr<ID3D12Resource> make_test_src(ID3D12Device* dev, UINT w, UINT h) {
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Width = w;
    rd.Height = h;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    ComPtr<ID3D12Resource> res;
    require(SUCCEEDED(dev->CreateCommittedResource(
        &hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&res))),
        "CreateCommittedResource(src)");
    return res;
}

hexen::vk_input::FrameDesc make_desc(uint64_t fenceVal) {
    hexen::vk_input::FrameDesc d{};
    d.width = 64;
    d.height = 64;
    d.grid2W = 32;
    d.grid2H = 32;
    d.hdr = true;
    d.white = 1.0f;
    d.useAreaBox = false;
    d.captureFenceValue = fenceVal;
    d.skipWaitIfSignaled = true;
    return d;
}

} // namespace

int main() {
    try {
        ComPtr<IDXGIFactory4> factory;
        require(SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))), "CreateDXGIFactory1");
        ComPtr<IDXGIAdapter> warpAdapter;
        require(SUCCEEDED(factory->EnumWarpAdapter(IID_PPV_ARGS(&warpAdapter))), "EnumWarpAdapter");

        ComPtr<ID3D12Device> d3d12Dev;
        require(SUCCEEDED(D3D12CreateDevice(warpAdapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&d3d12Dev))),
                "D3D12CreateDevice(WARP)");

        ComPtr<ID3D11Device> d3d11Base;
        ComPtr<ID3D11DeviceContext> ctxBase;
        D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_1;
        require(SUCCEEDED(D3D11CreateDevice(warpAdapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0,
                                            &fl, 1, D3D11_SDK_VERSION, &d3d11Base, nullptr, &ctxBase)),
                "D3D11CreateDevice(WARP)");
        ComPtr<ID3D11Device5> d3d11Dev5;
        ComPtr<ID3D11DeviceContext4> d3d11Ctx4;
        require(SUCCEEDED(d3d11Base.As(&d3d11Dev5)), "Query ID3D11Device5");
        require(SUCCEEDED(ctxBase.As(&d3d11Ctx4)), "Query ID3D11DeviceContext4");

        ComPtr<ID3D11Fence> capFence11;
        require(SUCCEEDED(d3d11Dev5->CreateFence(0, D3D11_FENCE_FLAG_SHARED, IID_PPV_ARGS(&capFence11))),
                "CreateFence(shared)");

        // Separate D3D12 command queue on the same WARP adapter to signal the opened shared fence cleanly from any thread.
        HANDLE fh = nullptr;
        require(SUCCEEDED(capFence11->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &fh)), "CreateSharedHandle");
        ComPtr<ID3D12Fence> capFence12;
        const HRESULT openHr = d3d12Dev->OpenSharedHandle(fh, IID_PPV_ARGS(&capFence12));
        CloseHandle(fh);
        require(SUCCEEDED(openHr), "OpenSharedHandle(capFence12)");

        auto signalCaptureFence = [&](uint64_t v) {
            require(SUCCEEDED(capFence12->Signal(v)), "capFence12->Signal");
        };

        auto prod = hexen::vk_input::make_dx12_input_producer(
            d3d12Dev.Get(), capFence11.Get(), 32, 32, hexen::vk_input::ReadbackPath::CopyReadback,
            /*singleInFlight=*/false);
        auto srcTex = make_test_src(d3d12Dev.Get(), 64, 64);

        // --- CASE A: 90 ms job, 40 ms limit, no watcher -> late (< 70 ms), +1 timeout ---
        {
            const uint64_t toBefore = prod->stats().timeouts;
            uint64_t ticket = 0;
            bool skipped = false;
            require(prod->submit(0, srcTex.Get(), make_desc(1), ticket, skipped) && !skipped, "Case A submit");
            std::thread releaser([&]() {
                Sleep(90);
                signalCaptureFence(1);
            });
            hexen::vk_input::ProducedSlot out{};
            const double t0 = now_ms();
            const bool ok = prod->wait(0, ticket, 40, out);
            const double dt = now_ms() - t0;
            const uint64_t toDelta = prod->stats().timeouts - toBefore;
            releaser.join();
            // Let the job complete before next case
            require(prod->wait(0, ticket, 500, out) && out.host_rgba16f != nullptr, "Case A final drain");
            std::printf("  [Case A] ok=%d elapsed=%.1fms timeouts_delta=%llu\n",
                        int(ok), dt, (unsigned long long)toDelta);
            require(!ok, "Case A must time out");
            require(dt >= 35.0 && dt < 70.0, "Case A elapsed must be in [35, 70) ms");
            require(toDelta == 1, "Case A must record exactly 1 timeout");
        }

        // --- CASE B: 90 ms job, 40 ms limit, watcher starts FIRST (150 ms limit) ---
        // Required: draw returns late (< 70 ms, +1 timeout), watcher succeeds at ~90 ms.
        {
            const uint64_t toBefore = prod->stats().timeouts;
            uint64_t ticket = 0;
            bool skipped = false;
            require(prod->submit(1, srcTex.Get(), make_desc(2), ticket, skipped) && !skipped, "Case B submit");

            std::atomic<bool> watcherEntered{false};
            std::atomic<bool> watcherOk{false};
            double watcherDt = 0.0;
            std::thread watcher([&]() {
                watcherEntered.store(true, std::memory_order_release);
                hexen::vk_input::ProducedSlot wout{};
                const double wt0 = now_ms();
                const bool ok = prod->wait(1, ticket, 250, wout);
                watcherDt = now_ms() - wt0;
                watcherOk.store(ok && wout.host_rgba16f != nullptr, std::memory_order_release);
            });
            while (!watcherEntered.load(std::memory_order_acquire)) Sleep(1);
            Sleep(12); // ensure watcher is already blocked inside WaitForSingleObject!

            std::thread releaser([&]() {
                Sleep(90);
                signalCaptureFence(2);
            });

            hexen::vk_input::ProducedSlot dout{};
            const double t0 = now_ms();
            const bool drawOk = prod->wait(1, ticket, 40, dout);
            const double drawDt = now_ms() - t0;
            const uint64_t toDeltaAtDraw = prod->stats().timeouts - toBefore;

            releaser.join();
            watcher.join();
            std::printf("  [Case B] draw_ok=%d draw_elapsed=%.1fms timeouts_delta=%llu | watcher_ok=%d watcher_elapsed=%.1fms\n",
                        int(drawOk), drawDt, (unsigned long long)toDeltaAtDraw,
                        int(watcherOk.load()), watcherDt);
            require(!drawOk, "Case B draw must time out (not wait behind watcher!)");
            require(drawDt >= 35.0 && drawDt < 70.0, "Case B draw elapsed must be < 70 ms");
            require(toDeltaAtDraw == 1, "Case B draw must record 1 timeout");
            require(watcherOk.load(), "Case B watcher must succeed when job finishes");
        }

        // --- CASE C: stuck job, 40 ms limit, watcher starts FIRST (150 ms limit) ---
        // Required: draw returns late (< 70 ms), never blocked behind watcher's 150 ms wait!
        {
            uint64_t ticket = 0;
            bool skipped = false;
            require(prod->submit(2, srcTex.Get(), make_desc(3), ticket, skipped) && !skipped, "Case C submit");

            std::atomic<bool> watcherEntered{false};
            std::atomic<bool> watcherOk{true};
            double watcherDt = 0.0;
            std::thread watcher([&]() {
                watcherEntered.store(true, std::memory_order_release);
                hexen::vk_input::ProducedSlot wout{};
                const double wt0 = now_ms();
                const bool ok = prod->wait(2, ticket, 150, wout);
                watcherDt = now_ms() - wt0;
                watcherOk.store(ok, std::memory_order_release);
            });
            while (!watcherEntered.load(std::memory_order_acquire)) Sleep(1);
            Sleep(12);

            hexen::vk_input::ProducedSlot dout{};
            const double t0 = now_ms();
            const bool drawOk = prod->wait(2, ticket, 40, dout);
            const double drawDt = now_ms() - t0;

            watcher.join();
            signalCaptureFence(3);
            require(prod->wait(2, ticket, 500, dout), "Case C cleanup wait");
            std::printf("  [Case C] draw_ok=%d draw_elapsed=%.1fms | watcher_ok=%d watcher_elapsed=%.1fms\n",
                        int(drawOk), drawDt, int(watcherOk.load()), watcherDt);
            require(!drawOk, "Case C draw must time out");
            require(drawDt >= 35.0 && drawDt < 70.0, "Case C draw elapsed must be < 70 ms (not ~187 ms)");
            require(!watcherOk.load(), "Case C watcher must also time out on stuck job");
        }

        // --- CASE D: job 1 timed out, now waiting on job 2 on SAME thread when job 1 finishes ---
        // Required: job 1 completing MUST NOT falsely satisfy job 2's wait(); wait() must agree with poll().
        {
            uint64_t t1 = 0, t2 = 0;
            bool s1 = false, s2 = false;
            require(prod->submit(0, srcTex.Get(), make_desc(4), t1, s1) && !s1, "Case D submit job 1");
            require(prod->submit(1, srcTex.Get(), make_desc(5), t2, s2) && !s2, "Case D submit job 2");
            require(t2 > t1, "Case D monotonic tickets");

            hexen::vk_input::ProducedSlot out1{};
            require(!prod->wait(0, t1, 15, out1), "Case D job 1 must time out first (leaving SetEventOnCompletion armed)");

            // Release job 1 at 30 ms while main thread is waiting 80 ms on job 2 (job 2 stays blocked on fence 5!)
            std::thread releaser([&]() {
                Sleep(30);
                signalCaptureFence(4);
            });

            hexen::vk_input::ProducedSlot out2{};
            const double t0 = now_ms();
            const bool wait2Ok = prod->wait(1, t2, 80, out2);
            const double wait2Dt = now_ms() - t0;
            hexen::vk_input::ProducedSlot poll2Out{};
            const bool poll2Ok = prod->poll(1, t2, poll2Out);
            releaser.join();

            // Verify job 1 really finished while job 2 stayed unfinished!
            hexen::vk_input::ProducedSlot poll1Out{};
            const bool poll1Ok = prod->poll(0, t1, poll1Out);

            // Now release job 2 and confirm both wait() and poll() agree READY.
            signalCaptureFence(5);
            const bool finalOk = prod->wait(1, t2, 500, out2);
            const bool finalPoll = prod->poll(1, t2, poll2Out);

            std::printf("  [Case D] job1_done=%d | job2_wait=%d (%.1fms) job2_poll=%d | after_signal: wait=%d poll=%d\n",
                        int(poll1Ok), int(wait2Ok), wait2Dt, int(poll2Ok), int(finalOk), int(finalPoll));
            require(poll1Ok, "Case D job 1 should have completed during job 2's wait");
            require(!wait2Ok, "Case D job 2 wait() MUST NOT return READY when only job 1 completed!");
            require(wait2Ok == poll2Ok, "Case D wait() must agree with poll()");
            require(wait2Dt >= 70.0, "Case D job 2 must wait out its full timeout despite spurious job 1 wake");
            require(finalOk && finalPoll && out2.host_rgba16f != nullptr, "Case D job 2 must succeed once fence 5 signaled");
        }

        prod->drain();

        // --- STEP 3 (WARP): Hold first look back by 0, 8, 15, 20 ms ---
        // Required: GPU end-timestamp service time stays within 1 ms of the 0 ms baseline at all
        // hold-backs, and Dx12ServiceBackoff NEVER trips! Also verify post-wait fallback samples
        // are counted and NEVER feed Dx12ServiceBackoff when GPU timestamps are forced off.
        {
            std::printf("  [Step 3 WARP delayed first-look test]\n");
            auto run_delay = [&](int holdMs, bool forceFallback, bool afterPresentWait,
                                 double& outSvcP50, uint64_t& outGpuSamples,
                                 uint64_t& outFbSamples, uint64_t& outFbPostWait,
                                 uint64_t& outBackoffSamples, uint64_t& outTrips) {
                auto p = hexen::vk_input::make_dx12_input_producer(
                    d3d12Dev.Get(), capFence11.Get(), 32, 32,
                    hexen::vk_input::ReadbackPath::CopyReadback, /*singleInFlight=*/true);
                p->set_force_fallback_timer(forceFallback);
                hexen::vk_contention::Dx12ServiceBackoff bo;
                const int N = 60;
                // Warm up 3 frames so shader/PSO caches don't skew the 0 ms baseline
                for (int w = 0; w < 3; ++w) {
                    uint64_t tk = 0; bool sk = false;
                    require(p->submit(w % 3, srcTex.Get(), make_desc(0), tk, sk), "step3 warmup submit");
                    hexen::vk_input::ProducedSlot ps{};
                    require(p->wait(w % 3, tk, 500, ps), "step3 warmup wait");
                }
                auto pMeas = hexen::vk_input::make_dx12_input_producer(
                    d3d12Dev.Get(), capFence11.Get(), 32, 32,
                    hexen::vk_input::ReadbackPath::CopyReadback, /*singleInFlight=*/true);
                pMeas->set_force_fallback_timer(forceFallback);
                for (int i = 0; i < N; ++i) {
                    const int slot = i % 3;
                    uint64_t tk = 0; bool sk = false;
                    require(pMeas->submit(slot, srcTex.Get(), make_desc(0), tk, sk), "step3 submit");
                    if (holdMs > 0) Sleep(DWORD(holdMs));
                    hexen::vk_input::ProducedSlot ps{};
                    require(pMeas->wait(slot, tk, 500, ps, /*count_timeout=*/true, afterPresentWait),
                            "step3 wait");
                    const auto st = pMeas->stats();
                    bo.observe(st.submits, st.late_draw_fallbacks, st.busy_skips,
                               st.backoff_service_samples, st.last_backoff_service_ms, now_ms());
                }
                const auto st = pMeas->stats();
                pMeas->drain();
                p->drain();
                outSvcP50 = st.service_ms_p50;
                outGpuSamples = st.service_gpu_stamp_samples;
                outFbSamples = st.service_fallback_samples;
                outFbPostWait = st.service_fallback_post_wait_samples;
                outBackoffSamples = st.backoff_service_samples;
                outTrips = bo.total_backoffs();
            };

            double baseP50 = 0.0;
            for (int hold : {0, 8, 15, 20}) {
                double p50 = 0.0;
                uint64_t gpuN = 0, fbN = 0, fbPost = 0, boN = 0, trips = 0;
                run_delay(hold, /*forceFallback=*/false, /*afterPresentWait=*/(hold > 0),
                          p50, gpuN, fbN, fbPost, boN, trips);
                if (hold == 0) baseP50 = p50;
                std::printf("    hold=%2dms | svc_p50=%.2fms (delta=%+.2fms) gpu_stamps=%llu fb=%llu bo_samples=%llu trips=%llu\n",
                            hold, p50, p50 - baseP50,
                            (unsigned long long)gpuN, (unsigned long long)fbN,
                            (unsigned long long)boN, (unsigned long long)trips);
                require(gpuN >= 55, "Step 3 WARP: expected GPU clock calibration timestamps to be used");
                require(std::fabs(p50 - baseP50) <= 1.0,
                        "Step 3 WARP: service_ms_p50 drifted by > 1.0 ms under delayed first look!");
                require(trips == 0, "Step 3 WARP: Dx12ServiceBackoff must NOT trip under delayed first look!");
            }

            // Forced fallback AFTER present wait: must NEVER feed backoff or trip!
            {
                double p50 = 0.0;
                uint64_t gpuN = 0, fbN = 0, fbPost = 0, boN = 0, trips = 0;
                run_delay(20, /*forceFallback=*/true, /*afterPresentWait=*/true,
                          p50, gpuN, fbN, fbPost, boN, trips);
                std::printf("    fallback post-wait 20ms | gpu=%llu fb=%llu fb_post_wait=%llu bo_samples=%llu trips=%llu\n",
                            (unsigned long long)gpuN, (unsigned long long)fbN,
                            (unsigned long long)fbPost, (unsigned long long)boN, (unsigned long long)trips);
                require(gpuN == 0 && fbN == 60 && fbPost == 60, "Step 3 WARP: forced fallback post-wait counters wrong");
                require(boN == 0 && trips == 0, "Step 3 WARP: post-wait fallback samples MUST NOT feed backoff!");
            }
            // Forced fallback PRE-wait (Step 2 early observer): still feeds backoff cleanly without tripping
            {
                double p50 = 0.0;
                uint64_t gpuN = 0, fbN = 0, fbPost = 0, boN = 0, trips = 0;
                run_delay(0, /*forceFallback=*/true, /*afterPresentWait=*/false,
                          p50, gpuN, fbN, fbPost, boN, trips);
                std::printf("    fallback pre-wait   0ms | svc_p50=%.2fms gpu=%llu fb=%llu fb_post_wait=%llu bo_samples=%llu trips=%llu\n",
                            p50, (unsigned long long)gpuN, (unsigned long long)fbN,
                            (unsigned long long)fbPost, (unsigned long long)boN, (unsigned long long)trips);
                require(gpuN == 0 && fbN == 60 && fbPost == 0 && boN == 60 && trips == 0,
                        "Step 3 WARP: pre-wait fallback samples must still feed backoff cleanly");
            }
        }

        // --- r36 STEP 1: O(1) fast_stats() vs stats() parity & 4,096-sample X2 microbenchmark ---
        {
            std::printf("  [r36 Step 1 fast_stats() vs stats() parity & 4096-sample cost]\n");
            auto pFast = hexen::vk_input::make_dx12_input_producer(
                d3d12Dev.Get(), capFence11.Get(), 32, 32,
                hexen::vk_input::ReadbackPath::CopyReadback, /*singleInFlight=*/true);
            hexen::vk_contention::Dx12ServiceBackoff boFull, boFast;
            double simT = 1000.0;
            // 1. Live submissions: verify every counter + last_* matches and Dx12ServiceBackoff
            //    produces identical state when fed via stats() vs fast_stats().
            for (int i = 0; i < 40; ++i) {
                uint64_t tk = 0; bool sk = false;
                require(pFast->submit(i % 3, srcTex.Get(), make_desc(0), tk, sk), "step1 submit");
                hexen::vk_input::ProducedSlot ps{};
                require(pFast->wait(i % 3, tk, 500, ps), "step1 wait");
                const auto sFull = pFast->stats();
                const auto sFast = pFast->fast_stats();
                require(sFast.submits == sFull.submits &&
                        sFast.waits_skipped == sFull.waits_skipped &&
                        sFast.waits_issued == sFull.waits_issued &&
                        sFast.timeouts == sFull.timeouts &&
                        sFast.busy_skips == sFull.busy_skips &&
                        sFast.backoff_service_samples == sFull.backoff_service_samples &&
                        sFast.last_backoff_service_ms == sFull.last_backoff_service_ms &&
                        sFast.last_service_ms == sFull.last_service_ms &&
                        sFast.last_gpu_ms == sFull.last_gpu_ms,
                        "fast_stats() counters/last_* must match stats() identically");
                simT += 30.0;
                boFull.observe(sFull.submits, sFull.late_draw_fallbacks, sFull.busy_skips,
                               sFull.backoff_service_samples, sFull.last_backoff_service_ms, simT);
                boFast.observe(sFast.submits, sFast.late_draw_fallbacks, sFast.busy_skips,
                               sFast.backoff_service_samples, sFast.last_backoff_service_ms, simT);
                require(boFull.is_backed_off(simT) == boFast.is_backed_off(simT) &&
                        boFull.total_backoffs() == boFast.total_backoffs() &&
                        boFull.total_reprobes() == boFast.total_reprobes(),
                        "Dx12ServiceBackoff decisions diverged between stats() and fast_stats()");
            }
            // 2. Recorded stress trace (triggers backoff, cooldown, re-probe, recovery) through both.
            {
                hexen::vk_contention::Dx12ServiceBackoff refFull, refFast;
                uint64_t subs = 0, lates = 0, bsam = 0;
                double t = 5000.0;
                for (int f = 0; f < 600; ++f) {
                    ++subs;
                    ++bsam;
                    const bool bad = (f >= 40 && f < 220);
                    if (bad && (f % 5 == 0)) ++lates; // 20% late draws -> trips backoff
                    const double svc = bad ? 11.5 : 2.1;
                    t += (f == 250) ? 46000.0 : 28.0; // jump across 45 s cooldown to test re-probe
                    refFull.observe(subs, lates, 0, bsam, svc, t);
                    refFast.observe(subs, lates, 0, bsam, svc, t);
                    require(refFull.is_backed_off(t) == refFast.is_backed_off(t) &&
                            refFull.total_backoffs() == refFast.total_backoffs() &&
                            refFull.total_reprobes() == refFast.total_reprobes() &&
                            refFull.reprobe_recoveries() == refFast.reprobe_recoveries(),
                            "Recorded-trace backoff parity failed");
                }
                require(refFast.total_backoffs() >= 1 && refFast.total_reprobes() >= 1,
                        "Recorded trace must exercise backoff + reprobe");
            }
            // 3. Seed 4,096 samples and benchmark stats() vs fast_stats() on this CPU.
            pFast->seed_timing_samples_for_test(4096);
            const auto stSeeded = pFast->stats();
            require(stSeeded.service_ms_p50 > 1.0 && stSeeded.service_ms_p95 >= stSeeded.service_ms_p50,
                    "seeded service percentiles invalid");
            require(stSeeded.gpu_ms_p50 > 0.5 && stSeeded.gpu_ms_p95 >= stSeeded.gpu_ms_p50,
                    "seeded gpu percentiles invalid");
            const int kFullIters = 200;
            const int kFastIters = 10000;
            volatile double sink = 0.0;
            const double tFull0 = now_ms();
            for (int i = 0; i < kFullIters; ++i) sink += pFast->stats().service_ms_p95;
            const double fullMsPerCall = (now_ms() - tFull0) / double(kFullIters);
            const double tFast0 = now_ms();
            for (int i = 0; i < kFastIters; ++i) sink += pFast->fast_stats().last_service_ms;
            const double fastMsPerCall = (now_ms() - tFast0) / double(kFastIters);
            std::printf("    4096 samples: stats()=%.4f ms/call (2-sort), fast_stats()=%.6f ms/call (speedup=%.0fx, sink=%.1f)\n",
                        fullMsPerCall, fastMsPerCall, fullMsPerCall / std::max(1e-7, fastMsPerCall), double(sink));
            require(fastMsPerCall < 0.02, "fast_stats() at 4096 samples MUST be < 0.02 ms/call!");
            pFast->drain();
        }

        std::printf("[vk_dx12_wait_cases] ALL WARP CONCURRENCY + STEP 3 TIMER + STEP 1 FAST_STATS PASSED\n");
        return 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "[vk_dx12_wait_cases] FAILED: %s\n", e.what());
        return 1;
    }
}
