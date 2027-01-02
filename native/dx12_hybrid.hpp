#pragma once
#include "dx12_queue_trace.hpp"
#include "submission_window.hpp"
#include "slipstream.hpp"
#include "foveated_nr.hpp"
#include "late_apex_telemetry.hpp"
#include "dx12_flow_steps.hpp"
// Native FP16 DX12 Hybrid renderer. The default imports owned crops.
// In the timed 11on12 trial WGC and rendering share a single direct queue.
struct Dx12Hybrid {
    enum class Work { Full, Blit, Draw, Proxy };
    Work work=Work::Full;
    struct Slip {
        slipstream::Predictor motion;
        slipstream::Camera field;
        slipstream::Budget budget;
        slipstream::Governor governor;
        slipstream::Governor::Decision last_decision{};
        slipstream::PlacementGuard placement;
        HANDLE midpoint_timer=nullptr;
        Slip()=default;
        Slip(const Slip&)=delete;
        Slip& operator=(const Slip&)=delete;
        ~Slip() { if(midpoint_timer) CloseHandle(midpoint_timer); }
        slipstream::DisplayWindow display;
        UINT constants[3][8]{};
        unsigned seed_left=0;
        uint64_t unpacked_proxy=0;
        bool fuse_alpha=false;
        uint8_t* guide_row(int y,int tile) {
            auto& field_at=y<96 ? motion.current() : (y<192 ? field.mid[motion.index] : field.coarse[motion.index]);
            return field_at[((y%96)/32)*5+tile].data()+(y%32)*32;
        }
        int slot=-1;
        int last_real_slot=-1, prev_real_slot=-1;
    };
    std::unique_ptr<Slip> slip;
    // Timed diagnostic only. Independent compact history never feeds a draw.
    std::unique_ptr<Slip> witness;
    bool trim_proxy=false;
    bool patches_only_readback=false;
    uint64_t skipped_proxy_bytes=0;
    bool camera=false, camera_shadow=false, recover_motion=false, prime_motion=false;
    bool legacy_slots=false;
    bool slow_prime=false, pack_graphics=false, prepare_motion=true, player_warp=false, bypass_warp=false;
    bool uma_proxy=false, compact_g2_only=false, grid_ring=false, host_grid=false, host_grid_fallback=false, discard_targets=false, area_proxy=false, foveate_area=false, flow_8x8=true;
    hexen::FinalDrawPolicy final_policy;
    hexen::FinalDrawPolicy::Stats* final_stats=nullptr;
    bool adaptive_final=false, use_final=false, draw_fit=false;
    using Resource = ComPtr<ID3D12Resource>;
    static constexpr auto kGridFmt = DXGI_FORMAT_R16G16B16A16_FLOAT;
    static constexpr UINT slots = 3;
    struct GridView {
        int g1_w, g1_h, g2_w, g2_h, split_x, split_mode, pad0, pad1;
    };
    static_assert(sizeof(GridView) == 32);
    DXGI_FORMAT fmt = kGridFmt;
    bool resident_guide=false, adaptive_input=false, linear_edit=false;
    bool shared_input=false;
    UINT grid1_w = 320, grid1_h = 192, grid2_w = 384, grid2_h = 224;
    UINT compact_w = 384, compact_h = 416, flow_w = 24, flow_h = 14;
    UINT compact_pitch = 384 * 8, grid_pitch = 384 * 8, grid_bytes = 384 * 8 * 224;
    static constexpr UINT pitch = 384 * 8, gridBytes = 384 * 8 * 224;
    struct Slot {
        Resource base, mid, compact, flow, edit, guide, upload, read, flow_readback;
        ID3D12Resource* current_input = nullptr;
        ComPtr<ID3D11Texture2D> capture;
        ComPtr<ID3D12CommandAllocator> allocator;
        ComPtr<ID3D12GraphicsCommandList> list;
        ComPtr<ID3D12GraphicsCommandList4> list4;
        ComPtr<ID3D12CommandAllocator> compute_alloc;
        ComPtr<ID3D12GraphicsCommandList> compute_list;
        BYTE *write = nullptr, *mapped = nullptr, *flow_readback_ptr = nullptr;
        uint64_t done = 0, input = 0, proxy = 0, grid_version = 0, flow_readback_seq = 0;
        bool deferred_join=false;
        bool slow_prime=false, async_proxy=false, warm_motion=false, prime_motion=false;
        bool has_flow_readback=false, flow_readback_ran=false;
        unsigned generation=0;
        int opportunity=-1;
        double submitted=0, delta=0;
        int origin_x=0, origin_y=0, pair=-1;
        int step_count=0;
        uint32_t step_slot[4]{0, 0, 0, 0};
    };
    struct GridPair {
        Resource edit, guide, upload;
        BYTE* write=nullptr;
        uint64_t version=0, retired=0;
        bool uploaded=false, host=false, direct_packed=false;
    };
    GridPair pairs[slots];
    int active_pair=-1;
    uint64_t grid_uploads=0, grid_reuses=0, host_grid_writes=0;
    ComPtr<ID3D12Device> dev;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandQueue> compute;
    ComPtr<ID3D12Fence> proxy_done;
    ComPtr<ID3D12RootSignature> compute_root, hold_root, flow_catchup_root;
    ComPtr<ID3D12PipelineState> compute_pso, mid_pso, resolve_pso, hold_pso, flow_pso, flow_catchup_pso;
    std::unique_ptr<dx12_flow_steps::Engine> flow_steps;
    bool inline_gpu_flow_step = false;
    bool flow_step_guided = true;
    uint64_t inline_step_draws = 0;
    Resource hold_mask;
    Resource fovea_cb;
    BYTE* fovea_mapped = nullptr;
    foveated::GpuWarp fovea_state{};
    UINT mid_srv_base = 0, hold_srv_base = 0, flow_uav_base = 0;
    // Compute writes scratch. Direct reads it before the next fenced reuse.
    Resource scratch;
#ifdef HEXEN_SCANOUT_LAB
    Resource surface_output;
    ComPtr<ID3D12CommandQueue> surface_lane;
    void split_surface() {
        if(!resident_guide || !resolve_pso || !compute) throw std::runtime_error("No surface compute lane");
        D3D12_COMMAND_QUEUE_DESC d{};
        d.Type=D3D12_COMMAND_LIST_TYPE_COMPUTE;
        check(dev->CreateCommandQueue(&d,IID_PPV_ARGS(&surface_lane)),"create surface queue");
    }
    uint64_t surface_dispatches=0;
    uint64_t phase_wakes=0;
#endif
    // Deferred Direct-queue wait for compute proxy retirement (avoids mid-frame Node-0 wait/signal
    // packets when compute finishes before draw; cancelled leases still retire cleanly).
    bool join_at_draw=false;
    uint64_t deferred_draws=0, deferred_waits=0, deferred_cancels=0;
    bool use_render_pass=true;
    D3D12_RENDER_PASS_TIER render_passes_tier=D3D12_RENDER_PASS_TIER_0;
    ID3D12Resource* back_rtv_res[4]{};
    HRESULT join_input(Slot& s, bool cancelled) noexcept {
        if (!s.deferred_join) return S_OK;
        const auto ready=proxy_done->GetCompletedValue();
        if (ready==UINT64_MAX) return DXGI_ERROR_DEVICE_REMOVED;
        if (ready<s.proxy) {
            const auto hr=queue->Wait(proxy_done.Get(),s.proxy);
            if (FAILED(hr)) return hr;
            ++deferred_waits;
        }
        if (cancelled) {
            ++deferred_cancels;
            const auto hr=queue->Signal(completed.Get(),s.proxy);
            if (FAILED(hr)) return hr;
        } else ++deferred_draws;
        s.deferred_join=false;
        return S_OK;
    }
    UINT64 scratch_read=0;
    hexen::ProxyRouter router;
    hexen::ProxyRouter::Stats* selection=nullptr;
    ID3D12Fence* proxy_fence(UINT i) const {
        return ring[i].async_proxy ? proxy_done.Get() : completed.Get();
    }
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12PipelineState> pso, output_pso, final_pso, camera_pso;
    ComPtr<ID3D12Fence> completed, acquired;
    ComPtr<ID3D11Fence> ready;
    ComPtr<ID3D11DeviceContext4> capture_ctx;
    ComPtr<ID3D11On12Device2> interop;
    std::unique_ptr<Dx12QueueTrace> trace;
    using Window=hexen::SubmissionWindow;
    struct Schedule {
        Window policy;
        Window::Mode mode;
        Window::Stats& stats;
        ComPtr<ID3D12QueryHeap> heap;
        Resource result;
        UINT64 *ticks=nullptr, hz=0, gpu=0, cpu=0, fence=0;
        double calibrated=0, submitted=0;
        UINT slot=0;
        HANDLE timer=nullptr;
        Schedule(Dx12Hybrid& r, Window::Mode m, Window::Stats& counters) : mode(m), stats(counters) {
            check(r.queue->GetTimestampFrequency(&hz),"scheduler clock");
            if (!hz) throw std::runtime_error("Missing scheduler clock");
            D3D12_QUERY_HEAP_DESC desc{D3D12_QUERY_HEAP_TYPE_TIMESTAMP,slots,0};
            check(r.dev->CreateQueryHeap(&desc,IID_PPV_ARGS(&heap)),"scheduler timestamps");
            BYTE* data=nullptr;
            result=r.buffer(slots*sizeof(UINT64),false,&data);
            ticks=reinterpret_cast<UINT64*>(data);
            if (mode==Window::Pace) {
                timer=CreateWaitableTimerExW(nullptr,nullptr,CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                             TIMER_MODIFY_STATE|SYNCHRONIZE);
                if (!timer) throw std::runtime_error("Missing scheduler timer");
            }
        }
        ~Schedule() { if (timer) CloseHandle(timer); }
        void stamp(Dx12Hybrid& r, ID3D12GraphicsCommandList* cmd, UINT i) {
            submitted=Dx12QueueTrace::clock_ms();
            if (!cpu || submitted-calibrated>1000) {
                check(r.queue->GetClockCalibration(&gpu,&cpu),"scheduler calibration");
                calibrated=submitted;
            }
            slot=i;
            fence=r.serial;
            cmd->EndQuery(heap.Get(),D3D12_QUERY_TYPE_TIMESTAMP,i);
            cmd->ResolveQueryData(heap.Get(),D3D12_QUERY_TYPE_TIMESTAMP,i,1,result.Get(),i*sizeof(UINT64));
        }
        void admit(Dx12Hybrid& r) {
            r.split_proxy=false;
            if (!fence) return;
            const bool busy=r.retired()<fence;
            // Consume once, including cancelled checkouts. Never sample
            // readback memory from a pending slot.
            fence=0;
            ++stats.checks;
            stats.pending+=busy;
            const double now=Dx12QueueTrace::clock_ms();
            const double lead=busy ? 0. : now-(double(cpu)*1000./Dx12QueueTrace::frequency()
                               +(double(ticks[slot])-double(gpu))*1000./hz);
            auto d=policy.decide(mode,now-submitted,lead,busy);
            stats.hot+=policy.pressure>0;
            r.split_proxy=d.split;
            stats.splits+=d.split;
            if (!d.wait_ms) return;
            LARGE_INTEGER due{};
            due.QuadPart=-LONGLONG(d.wait_ms*10000);
            if (!SetWaitableTimer(timer,&due,0,nullptr,nullptr,FALSE) ||
                WaitForSingleObject(timer,6)!=WAIT_OBJECT_0) ++stats.misses;
            const double cost=Dx12QueueTrace::clock_ms()-now;
            ++stats.delayed;
            stats.total_ms+=cost;
            stats.max_ms=std::max(stats.max_ms,cost);
        }
    };
    std::unique_ptr<Schedule> schedule;
    // r38 Step 4 + DX12 Catch-Up: Off-by-default lightweight GPU draw timers for DX12 Overlap
    // (zero overhead when off). Measures submit_to_gpu_start (queue wait), gpu_start_to_end
    // (whole draw GPU execution), per-pass step/flow/recon GPU spans, and share > 10 ms.
    struct DrawTimers {
        static constexpr UINT kQ = 8u; // 0=begin, 1=step_b, 2=step_e, 3=flow_b, 4=flow_e, 5=recon_b, 6=recon_e, 7=end
        struct Summary {
            uint64_t samples = 0;
            uint64_t draws_over_10ms = 0;
            double submit_to_gpu_start_p50_ms = 0.0;
            double submit_to_gpu_start_p95_ms = 0.0;
            double gpu_start_to_end_p50_ms = 0.0;
            double gpu_start_to_end_p95_ms = 0.0;
            double draw_over_10ms_pct = 0.0;
            double step_ms_p50 = 0.0;
            double step_ms_p95 = 0.0;
            double flow_ms_p50 = 0.0;
            double flow_ms_p95 = 0.0;
            double recon_ms_p50 = 0.0;
            double recon_ms_p95 = 0.0;
        };
        ComPtr<ID3D12QueryHeap> heap;
        Resource result;
        UINT64* ticks = nullptr;
        UINT64 hz = 0;
        UINT64 cal_gpu = 0, cal_cpu = 0;
        double cal_at_ms = 0.0;
        double qpc_to_ms = 0.0;
        struct StageSplitSample {
            int64_t present_qpc = 0;
            double cap_to_submit_ms = 0.0;
            double submit_to_gpu_start_ms = 0.0;
            double gpu_start_to_end_ms = 0.0;
            double submit_to_present_ms = 0.0;
            bool has_source_to_pickup = false;
            double source_to_pickup_ms = 0.0;
        };
        struct PendingSlot {
            bool armed = false;
            bool has_step = false;
            bool has_flow = false;
            bool has_recon = false;
            uint64_t fence = 0;
            double submit_ms = 0.0;
            double capture_ms = 0.0;
            int64_t present_qpc = 0;
            UINT64 cal_gpu = 0;
            UINT64 cal_cpu = 0;
            hexen::late_apex::DrawMetaTag meta{};
            bool has_source_to_pickup = false;
            double source_to_pickup_ms = 0.0;
        } pending[slots]{};
        double armed_capture_ms = 0.0;
        bool armed_has_source_to_pickup = false;
        double armed_source_to_pickup_ms = 0.0;
        hexen::late_apex::DrawMetaTag armed_meta{};
        std::array<double, 4> recent_s2g{{-1.0, -1.0, -1.0, -1.0}};
        hexen::late_apex::ShadowTracker* late_apex_shadow = nullptr;
        UINT last_submitted_slot = 0;
        bool has_last_submitted = false;
        static constexpr size_t kMaxSamples = 16384;
        std::vector<double> wait_ms_samples;
        std::vector<double> gpu_ms_samples;
        std::vector<double> step_ms_samples;
        std::vector<double> flow_ms_samples;
        std::vector<double> recon_ms_samples;
        std::vector<StageSplitSample> stage_splits;
        size_t wait_write_idx = 0;
        size_t gpu_write_idx = 0;
        size_t step_write_idx = 0;
        size_t flow_write_idx = 0;
        size_t recon_write_idx = 0;
        uint64_t total_samples = 0;
        uint64_t draws_over_10ms = 0;

        explicit DrawTimers(Dx12Hybrid& r) {
            check(r.queue->GetTimestampFrequency(&hz), "dx12 draw_timers clock");
            if (!hz) throw std::runtime_error("Missing DX12 GPU timestamp clock");
            qpc_to_ms = 1000.0 / Dx12QueueTrace::frequency();
            D3D12_QUERY_HEAP_DESC desc{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, slots * kQ, 0};
            check(r.dev->CreateQueryHeap(&desc, IID_PPV_ARGS(&heap)), "dx12 draw_timers heap");
            BYTE* data = nullptr;
            result = r.buffer(slots * kQ * sizeof(UINT64), false, &data);
            ticks = reinterpret_cast<UINT64*>(data);
            wait_ms_samples.reserve(2048);
            gpu_ms_samples.reserve(2048);
            step_ms_samples.reserve(2048);
            flow_ms_samples.reserve(2048);
            recon_ms_samples.reserve(2048);
            stage_splits.reserve(2048);
        }
        void set_capture_ms(double ms, bool has_s2p = false, double s2p_ms = 0.0) {
            armed_capture_ms = ms;
            armed_has_source_to_pickup = has_s2p;
            armed_source_to_pickup_ms = has_s2p ? s2p_ms : 0.0;
        }
        void set_late_apex_shadow(hexen::late_apex::ShadowTracker* tr) { late_apex_shadow = tr; }
        void set_next_draw_meta(const hexen::late_apex::DrawMetaTag& m) { armed_meta = m; }
        void set_last_present_qpc(int64_t pq) {
            if (has_last_submitted && pq > 0) pending[last_submitted_slot].present_qpc = pq;
        }
        static void push_ring(std::vector<double>& v, size_t& widx, double x) {
            if (v.size() < kMaxSamples) v.push_back(x);
            else v[widx] = x;
            widx = (widx + 1u) % kMaxSamples;
        }
        void mark_begin(ID3D12GraphicsCommandList* cmd, UINT i) {
            pending[i].has_step = false;
            pending[i].has_flow = false;
            pending[i].has_recon = false;
            cmd->EndQuery(heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, i * kQ + 0u);
        }
        void mark_step_begin(ID3D12GraphicsCommandList* cmd, UINT i) {
            cmd->EndQuery(heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, i * kQ + 1u);
        }
        void mark_step_end(ID3D12GraphicsCommandList* cmd, UINT i) {
            cmd->EndQuery(heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, i * kQ + 2u);
            pending[i].has_step = true;
        }
        void mark_flow_begin(ID3D12GraphicsCommandList* cmd, UINT i) {
            cmd->EndQuery(heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, i * kQ + 3u);
        }
        void mark_flow_end(ID3D12GraphicsCommandList* cmd, UINT i) {
            cmd->EndQuery(heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, i * kQ + 4u);
            pending[i].has_flow = true;
        }
        void mark_recon_begin(ID3D12GraphicsCommandList* cmd, UINT i) {
            cmd->EndQuery(heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, i * kQ + 5u);
        }
        void mark_recon_end(ID3D12GraphicsCommandList* cmd, UINT i) {
            cmd->EndQuery(heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, i * kQ + 6u);
            pending[i].has_recon = true;
        }
        void mark_end(ID3D12GraphicsCommandList* cmd, UINT i) {
            const UINT base = i * kQ;
            cmd->EndQuery(heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, base + 7u);
            cmd->ResolveQueryData(heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, base + 0u, 1u,
                                  result.Get(), (base + 0u) * sizeof(UINT64));
            cmd->ResolveQueryData(heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, base + 7u, 1u,
                                  result.Get(), (base + 7u) * sizeof(UINT64));
            if (pending[i].has_step) {
                cmd->ResolveQueryData(heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, base + 1u, 2u,
                                      result.Get(), (base + 1u) * sizeof(UINT64));
            }
            if (pending[i].has_flow) {
                cmd->ResolveQueryData(heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, base + 3u, 2u,
                                      result.Get(), (base + 3u) * sizeof(UINT64));
            }
            if (pending[i].has_recon) {
                cmd->ResolveQueryData(heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, base + 5u, 2u,
                                      result.Get(), (base + 5u) * sizeof(UINT64));
            }
        }
        void on_submit(Dx12Hybrid& r, UINT i, uint64_t fence_val, double submit_ms) {
            if (!cal_cpu || (submit_ms - cal_at_ms) >= 250.0) {
                UINT64 g = 0, c = 0;
                if (SUCCEEDED(r.queue->GetClockCalibration(&g, &c)) && c > 0) {
                    cal_gpu = g;
                    cal_cpu = c;
                    cal_at_ms = submit_ms;
                }
            }
            const bool hs = pending[i].has_step;
            const bool hf = pending[i].has_flow;
            const bool hr = pending[i].has_recon;
            auto latched_meta = armed_meta;
            latched_meta.last4_s2g_ms = recent_s2g;
            pending[i] = {true, hs, hf, hr, fence_val, submit_ms, armed_capture_ms, 0, cal_gpu, cal_cpu, latched_meta,
                          armed_has_source_to_pickup, armed_source_to_pickup_ms};
            armed_capture_ms = 0.0;
            armed_has_source_to_pickup = false;
            armed_source_to_pickup_ms = 0.0;
            armed_meta = {};
            last_submitted_slot = i;
            has_last_submitted = true;
        }
        void harvest(UINT i, uint64_t retired_val) {
            auto& p = pending[i];
            if (!p.armed || p.fence == 0 || p.fence > retired_val) return;
            p.armed = false;
            const UINT base = i * kQ;
            const UINT64 t0 = ticks[base + 0u];
            const UINT64 t1 = ticks[base + 7u];
            if (t1 < t0 || hz == 0) return;
            const double inv = 1000.0 / double(hz);
            const double gpu_ms = double(t1 - t0) * inv;
            if (gpu_ms < 0.0 || gpu_ms > 500.0) return;
            double wait_ms = 0.0;
            bool cal_ok = false;
            if (p.cal_cpu > 0) {
                const double gpu_start_wall =
                    double(p.cal_cpu) * qpc_to_ms +
                    double(int64_t(t0 - p.cal_gpu)) * inv;
                wait_ms = std::max(0.0, gpu_start_wall - p.submit_ms);
                if (wait_ms > 500.0) wait_ms = 0.0;
                else cal_ok = true;
                if (p.present_qpc > 0 && p.capture_ms > 0.0 && p.submit_ms >= p.capture_ms &&
                    stage_splits.size() < kMaxSamples) {
                    const double cap_to_sub = std::max(0.0, p.submit_ms - p.capture_ms);
                    const double sub_to_pres = double(p.present_qpc) * qpc_to_ms - p.submit_ms;
                    if (cap_to_sub < 500.0 && sub_to_pres >= -5.0 && sub_to_pres < 500.0) {
                        stage_splits.push_back({p.present_qpc, cap_to_sub, wait_ms, gpu_ms, sub_to_pres,
                                                p.has_source_to_pickup, p.source_to_pickup_ms});
                    }
                }
            }
            push_ring(gpu_ms_samples, gpu_write_idx, gpu_ms);
            push_ring(wait_ms_samples, wait_write_idx, wait_ms);
            if (cal_ok) {
                recent_s2g[3] = recent_s2g[2];
                recent_s2g[2] = recent_s2g[1];
                recent_s2g[1] = recent_s2g[0];
                recent_s2g[0] = wait_ms;
            }
            double flow_ms = 0.0, recon_ms = 0.0;
            if (p.has_step && ticks[base + 2u] >= ticks[base + 1u]) {
                const double sm = double(ticks[base + 2u] - ticks[base + 1u]) * inv;
                if (sm >= 0.0 && sm <= 200.0) push_ring(step_ms_samples, step_write_idx, sm);
            }
            if (p.has_flow && ticks[base + 4u] >= ticks[base + 3u]) {
                const double fm = double(ticks[base + 4u] - ticks[base + 3u]) * inv;
                if (fm >= 0.0 && fm <= 200.0) { flow_ms = fm; push_ring(flow_ms_samples, flow_write_idx, fm); }
            }
            if (p.has_recon && ticks[base + 6u] >= ticks[base + 5u]) {
                const double rm = double(ticks[base + 6u] - ticks[base + 5u]) * inv;
                if (rm >= 0.0 && rm <= 500.0) { recon_ms = rm; push_ring(recon_ms_samples, recon_write_idx, rm); }
            }
            if (late_apex_shadow && late_apex_shadow->enabled() && cal_ok && p.submit_ms > 0.0) {
                hexen::late_apex::DrawCompleteEvent ev{};
                ev.meta = p.meta;
                if (ev.meta.source_capture_ms <= 0.0) ev.meta.source_capture_ms = p.capture_ms;
                if (ev.meta.draw_seq == 0) ev.meta.draw_seq = p.fence;
                ev.cpu_submit_ms = p.submit_ms;
                ev.gpu_start_ms = p.submit_ms + wait_ms;
                ev.gpu_end_ms = ev.gpu_start_ms + gpu_ms;
                ev.flow_gpu_ms = flow_ms;
                ev.recon_gpu_ms = recon_ms;
                ev.present_qpc_ms = (p.present_qpc > 0) ? (double(p.present_qpc) * qpc_to_ms) : 0.0;
                ev.gpu_ts_valid = true;
                late_apex_shadow->record_draw_complete(ev);
            }
            ++total_samples;
            if (gpu_ms > 10.0) ++draws_over_10ms;
        }
        void harvest_all(uint64_t retired_val) {
            for (UINT i = 0; i < slots; ++i) harvest(i, retired_val);
        }
        Summary summarize() const {
            Summary out{};
            out.samples = total_samples;
            out.draws_over_10ms = draws_over_10ms;
            if (total_samples > 0) {
                out.draw_over_10ms_pct = 100.0 * double(draws_over_10ms) / double(total_samples);
            }
            auto pct = [](std::vector<double> v, double& p50, double& p95) {
                if (v.empty()) return;
                std::sort(v.begin(), v.end());
                p50 = v[v.size() / 2];
                p95 = v[std::min(v.size() - 1, size_t(std::floor(0.95 * double(v.size() - 1))))];
            };
            pct(wait_ms_samples, out.submit_to_gpu_start_p50_ms, out.submit_to_gpu_start_p95_ms);
            pct(gpu_ms_samples, out.gpu_start_to_end_p50_ms, out.gpu_start_to_end_p95_ms);
            pct(step_ms_samples, out.step_ms_p50, out.step_ms_p95);
            pct(flow_ms_samples, out.flow_ms_p50, out.flow_ms_p95);
            pct(recon_ms_samples, out.recon_ms_p50, out.recon_ms_p95);
            return out;
        }
    };
    std::unique_ptr<DrawTimers> draw_timers;
    void enable_draw_timers() {
        if (!draw_timers) draw_timers = std::make_unique<DrawTimers>(*this);
    }
    void harvest_draw_timers() {
        if (!draw_timers) return;
        draw_timers->harvest_all(retired());
    }

    // Opt-in GPU flow field readback for --eval-motion-match (zero allocations/cost when off).
    struct FlowReadbackView {
        bool valid = false;
        const uint16_t* rgba16f = nullptr;
        int flow_w = 0;
        int flow_h = 0;
        const uint16_t* cur_rgba16f = nullptr;
        int cur_w = 0;
        int cur_h = 0;
        int cur_pitch_u16 = 0;
    };
    bool eval_flow_readback = false;
    uint64_t pending_flow_readback_seq = 0;
    UINT flow_readback_pitch = 0;
    struct CachedFlowRb {
        uint64_t seq = 0;
        bool valid = false;
        bool ran = false;
        std::vector<uint16_t> flow;
        std::vector<uint16_t> cur;
    } cached_flow_rb;

    void arm_flow_readback_next_draw(uint64_t seq) {
        if (!eval_flow_readback || seq == 0u) return;
        if (flow_readback_pitch == 0u) {
            flow_readback_pitch = (flow_w * 8u + 255u) & ~255u;
            const UINT bytes = flow_readback_pitch * flow_h;
            for (UINT i = 0; i < slots; ++i) {
                ring[i].flow_readback = buffer(bytes, false, &ring[i].flow_readback_ptr);
            }
        }
        pending_flow_readback_seq = seq;
    }
    void snapshot_flow_readback(UINT i, uint64_t retired_val) {
        auto& s = ring[i];
        if (!s.has_flow_readback || s.done > retired_val) return;
        cached_flow_rb.seq = s.flow_readback_seq;
        cached_flow_rb.ran = s.flow_readback_ran;
        cached_flow_rb.valid = true;
        if (s.flow_readback_ran && s.flow_readback_ptr) {
            cached_flow_rb.flow.resize(size_t(flow_w) * size_t(flow_h) * 4u);
            for (UINT y = 0; y < flow_h; ++y) {
                std::memcpy(cached_flow_rb.flow.data() + size_t(y) * size_t(flow_w) * 4u,
                            s.flow_readback_ptr + size_t(y) * size_t(flow_readback_pitch),
                            size_t(flow_w) * 8u);
            }
        } else {
            cached_flow_rb.flow.clear();
        }
        if (s.mapped) {
            cached_flow_rb.cur.resize(size_t(grid2_w) * size_t(grid2_h) * 4u);
            const BYTE* base = s.mapped + size_t(grid1_h) * size_t(compact_pitch);
            for (UINT y = 0; y < grid2_h; ++y) {
                std::memcpy(cached_flow_rb.cur.data() + size_t(y) * size_t(grid2_w) * 4u,
                            base + size_t(y) * size_t(compact_pitch),
                            size_t(grid2_w) * 8u);
            }
        } else {
            cached_flow_rb.cur.clear();
        }
        s.has_flow_readback = false;
        s.flow_readback_seq = 0;
        s.flow_readback_ran = false;
    }
    FlowReadbackView poll_flow_readback(uint64_t expected_seq) {
        FlowReadbackView out{};
        if (!eval_flow_readback || expected_seq == 0u) return out;
        const uint64_t done = retired();
        for (UINT i = 0; i < slots; ++i) {
            if (ring[i].has_flow_readback && ring[i].flow_readback_seq == expected_seq && ring[i].done <= done) {
                snapshot_flow_readback(i, done);
                break;
            }
        }
        if (cached_flow_rb.valid && cached_flow_rb.seq == expected_seq) {
            out.valid = true;
            if (cached_flow_rb.ran && !cached_flow_rb.flow.empty()) {
                out.rgba16f = cached_flow_rb.flow.data();
                out.flow_w = int(flow_w);
                out.flow_h = int(flow_h);
            }
            if (!cached_flow_rb.cur.empty()) {
                out.cur_rgba16f = cached_flow_rb.cur.data();
                out.cur_w = int(grid2_w);
                out.cur_h = int(grid2_h);
                out.cur_pitch_u16 = int(grid2_w * 4u);
            }
            cached_flow_rb.valid = false;
        }
        return out;
    }
    static void create_queue(ID3D12Device* device, ComPtr<ID3D12CommandQueue>& target,bool high,
                             D3D12_COMMAND_LIST_TYPE type=D3D12_COMMAND_LIST_TYPE_DIRECT) {
        D3D12_COMMAND_QUEUE_DESC desc{};
        desc.Type=type;
        if (high) {
            D3D12_FEATURE_DATA_COMMAND_QUEUE_PRIORITY query{desc.Type,D3D12_COMMAND_QUEUE_PRIORITY_HIGH,FALSE};
            check(device->CheckFeatureSupport(D3D12_FEATURE_COMMAND_QUEUE_PRIORITY,&query,sizeof query),"priority probe");
            if (!query.PriorityForTypeIsSupported)
                throw std::runtime_error("DX12 high priority unsupported");
            desc.Priority=D3D12_COMMAND_QUEUE_PRIORITY_HIGH;
        }
        check(device->CreateCommandQueue(&desc,IID_PPV_ARGS(&target)), "create DX12 queue");
        if (target->GetDesc().Priority!=desc.Priority)
            throw std::runtime_error("DX12 priority mismatch");
    }
    static void create_capture(ComPtr<ID3D11Device>& device, ComPtr<ID3D11DeviceContext>& context,
                               ComPtr<ID3D12CommandQueue>& direct,bool high=false) {
        ComPtr<ID3D12Device> d;
        check(D3D12CreateDevice(nullptr,D3D_FEATURE_LEVEL_11_0,IID_PPV_ARGS(&d)), "capture device");
        create_queue(d.Get(),direct,high);
        IUnknown* queues[]={direct.Get()};
        check(D3D11On12CreateDevice(d.Get(),D3D11_CREATE_DEVICE_BGRA_SUPPORT,nullptr,0,queues,1,0,
                                    &device,&context,nullptr), "capture interop");
        ComPtr<ID3D11Multithread> mt;
        check(context.As(&mt), "capture multithread");
        mt->SetMultithreadProtected(TRUE);
        if (!mt->GetMultithreadProtected())
            throw std::runtime_error("DX12 capture context not multithread protected");
    }
    // Single producer. An independent CPU timeline releases the edit buffer,
    // never the retirement fence used by WGC and allocator reuse.
    ComPtr<ID3D12Fence> edits_ready;
    struct EditGate {
        ID3D12Fence* fence=nullptr;
        Slot* slot=nullptr;
        uint64_t ticket=0, source=0;
        UINT bytes=0;
        double published=0;
        EditGate()=default;
        EditGate(const EditGate&)=delete;
        EditGate& operator=(const EditGate&)=delete;
        HRESULT release(bool cancel) noexcept {
            if (!fence) return S_FALSE;
            // Never let a cancelled draw read a prior frame's edit. This
            // back buffer is left unpresented and overwritten on retry.
            if (cancel) std::memset(slot->write,0,bytes);
            MemoryBarrier();
            HRESULT hr=fence->Signal(ticket);
            if (SUCCEEDED(hr)) fence=nullptr;
            return hr;
        }
        ~EditGate() { release(true); }
    };
    // One local lease per checked-out WGC frame. The renderer and the frame
    // both outlive it. A cancelled split must still return the proxy fence.
    struct Lease {
        Dx12Hybrid* owner=nullptr;
        Slot* slot=nullptr;
        Resource image;
        ComPtr<ID3D11Texture2D> src;
        Lease()=default;
        Lease(const Lease&)=delete;
        Lease& operator=(const Lease&)=delete;
        Lease(Lease&& o) noexcept
            : owner(o.owner), slot(o.slot), image(std::move(o.image)), src(std::move(o.src)) {
            o.owner = nullptr;
            o.slot = nullptr;
        }
        Lease& operator=(Lease&& o) noexcept {
            if (this != &o) {
                release();
                owner = o.owner;
                slot = o.slot;
                image = std::move(o.image);
                src = std::move(o.src);
                o.owner = nullptr;
                o.slot = nullptr;
            }
            return *this;
        }
        HRESULT release() noexcept {
            if (!owner) return S_OK;
            const auto joined=owner->join_input(*slot,true);
            ID3D12Fence* fences[2]{};
            UINT64 values[2]{};
            UINT n = 0;
            if (slot->done) {
                fences[n] = FAILED(joined) ? owner->proxy_done.Get() : owner->completed.Get();
                values[n] = slot->done;
                ++n;
            }
            if (slot->proxy && slot->async_proxy && owner->proxy_done &&
                (!slot->done || FAILED(joined) || slot->done < slot->proxy)) {
                const UINT64 pv = owner->proxy_done->GetCompletedValue();
                if (pv < slot->proxy) {
                    ID3D12Fence* pf = owner->proxy_done.Get();
                    if (n == 1 && fences[0] == pf) {
                        values[0] = std::max(values[0], UINT64(slot->proxy));
                    } else {
                        fences[n] = pf;
                        values[n] = slot->proxy;
                        ++n;
                    }
                }
            }
            HRESULT hr = owner->interop->ReturnUnderlyingResource(
                src.Get(), n, n ? values : nullptr, n ? fences : nullptr);
            image.Reset();
            src.Reset();
            owner=nullptr;
            return FAILED(joined) ? joined : hr;
        }
        ~Lease() { release(); }
    };
    ComPtr<ID3D12DescriptorHeap> srv, rtv;
    Slot ring[slots];
#ifdef HEXEN_DX12_REPLAY
    bool time_real=false;
    Resource snapshot,fill_times;
    ComPtr<ID3D12QueryHeap> fill_clock;
    BYTE *pixels = nullptr;
    UINT stride = 0;
#endif
    UINT si = 0, ri = 0, width = 0, height = 0;
#ifdef HEXEN_ASYNC_VK
    // Optional same-frame RGB audit in the lab player. Never enabled for timings.
    struct Audit {
        Resource readback;
        BYTE* data=nullptr;
        UINT pitch=0;
        ID3D12Resource* input=nullptr;
    } audit;
#endif
    int pending = -1;
    bool used_spare = false;
    bool split_proxy = false;
    uint64_t serial = 0;
    static void check(HRESULT hr, const char *name) {
        if (FAILED(hr)) {
            char code[32];
            std::snprintf(code, sizeof(code), " (0x%08lx)", hr);
            throw std::runtime_error(std::string("DX12 ") + name + code);
        }
    }
    template <class T> void share(ID3D12DeviceChild *obj, T open) {
        HANDLE handle = nullptr;
        check(dev->CreateSharedHandle(obj, nullptr, GENERIC_ALL, nullptr, &handle), "export");
        HRESULT hr = open(handle);
        CloseHandle(handle);
        check(hr, "WGC interop");
    }
    D3D12_CPU_DESCRIPTOR_HANDLE cpu(ID3D12DescriptorHeap *h, UINT index, UINT stride) {
        auto p = h->GetCPUDescriptorHandleForHeapStart();
        p.ptr += index * stride;
        return p;
    }
    D3D12_CPU_DESCRIPTOR_HANDLE target(UINT index) { return cpu(rtv.Get(), index, ri); }
    D3D12_CPU_DESCRIPTOR_HANDLE back_rtv(ID3D12Resource* back, UINT cache_idx) {
        const UINT slot = (cache_idx < 3u) ? cache_idx : 3u;
        auto h = target(slots * 3u + slot);
        if (back_rtv_res[slot] != back) {
            dev->CreateRenderTargetView(back, nullptr, h);
            back_rtv_res[slot] = back;
        }
        return h;
    }
    void invalidate_back_rtvs() {
        for (auto& p : back_rtv_res) p = nullptr;
    }
    bool begin_discard_pass(Slot& s, D3D12_CPU_DESCRIPTOR_HANDLE rt) const {
        if (use_render_pass && s.list4) {
            D3D12_RENDER_PASS_RENDER_TARGET_DESC rp{};
            rp.cpuDescriptor = rt;
            rp.BeginningAccess.Type = D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_DISCARD;
            rp.EndingAccess.Type = D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_PRESERVE;
            s.list4->BeginRenderPass(1, &rp, nullptr, D3D12_RENDER_PASS_FLAG_NONE);
            return true;
        }
        s.list->OMSetRenderTargets(1, &rt, FALSE, nullptr);
        return false;
    }
    void end_discard_pass(Slot& s, bool in_rp) const {
        if (in_rp && s.list4) s.list4->EndRenderPass();
    }
    void create_committed(const D3D12_HEAP_PROPERTIES& hp, D3D12_HEAP_FLAGS flags,
                          const D3D12_RESOURCE_DESC& desc, D3D12_RESOURCE_STATES state,
                          Resource& out, const char* label, bool no_zero = true) {
#ifdef D3D12_HEAP_FLAG_CREATE_NOT_ZEROED
        if (no_zero && !(flags & D3D12_HEAP_FLAG_SHARED)) {
            if (SUCCEEDED(dev->CreateCommittedResource(&hp, flags | D3D12_HEAP_FLAG_CREATE_NOT_ZEROED,
                                                       &desc, state, nullptr, IID_PPV_ARGS(&out)))) {
                return;
            }
        }
#endif
        check(dev->CreateCommittedResource(&hp, flags, &desc, state, nullptr, IID_PPV_ARGS(&out)), label);
    }
    void heap(ComPtr<ID3D12DescriptorHeap> &h, D3D12_DESCRIPTOR_HEAP_TYPE type, UINT count, bool visible) {
        D3D12_DESCRIPTOR_HEAP_DESC desc{
            type, count,
            visible ? D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE : D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
        check(dev->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&h)), "descriptor heap");
    }
    Resource buffer(UINT bytes, bool upload, BYTE **ptr) {
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = upload ? D3D12_HEAP_TYPE_UPLOAD : D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        d.Width = bytes;
        d.Height = d.DepthOrArraySize = d.MipLevels = d.SampleDesc.Count = 1;
        d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        Resource b;
        create_committed(hp, D3D12_HEAP_FLAG_NONE, d,
                         upload ? D3D12_RESOURCE_STATE_GENERIC_READ : D3D12_RESOURCE_STATE_COPY_DEST,
                         b, "buffer", true);
        D3D12_RANGE none{0, 0};
        check(b->Map(0, upload ? &none : nullptr, reinterpret_cast<void **>(ptr)), "map");
        return b;
    }
    Resource texture(UINT w, UINT h, bool shared = false, bool render = false, bool uav = false,
                     bool common = false, DXGI_FORMAT tfmt = kGridFmt, bool no_zero = true) {
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        d.Width = w;
        d.Height = h;
        d.Format = tfmt;
        d.DepthOrArraySize = d.MipLevels = d.SampleDesc.Count = 1;
        d.Flags = shared   ? D3D12_RESOURCE_FLAGS(D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS |
                                                  D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET)
                  : render ? D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET
                           : D3D12_RESOURCE_FLAG_NONE;
        if (uav) d.Flags|=D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        Resource t;
        create_committed(hp, shared ? D3D12_HEAP_FLAG_SHARED : D3D12_HEAP_FLAG_NONE, d,
                         shared || uav || common ? D3D12_RESOURCE_STATE_COMMON
                                                 : D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                         t, "texture", no_zero && !shared);
        return t;
    }
    void pipeline(ID3DBlob *vs, ID3DBlob *ps, ID3DBlob *final_ps, ID3DBlob *camera_ps) {
        D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 5, 0, 0, 0};
        D3D12_DESCRIPTOR_RANGE hold_range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 5, 0, 0};
        D3D12_ROOT_PARAMETER param[7]{};
        for (UINT i = 0; i < 3; i++) {
            param[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
            param[i].Constants = {i, 0, 8};
            param[i].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        }
        param[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        param[3].DescriptorTable = {1, &range};
        param[3].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        param[4].ParameterType=D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        param[4].Constants={3,0,16};
        param[4].ShaderVisibility=D3D12_SHADER_VISIBILITY_PIXEL;
        param[5].ParameterType=D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        param[5].DescriptorTable={1,&hold_range};
        param[5].ShaderVisibility=D3D12_SHADER_VISIBILITY_PIXEL;
        const UINT fov_idx = camera ? 6u : 4u;
        param[fov_idx].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
        param[fov_idx].Descriptor = {4, 0};
        param[fov_idx].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        constexpr auto kGfxRootFlags = D3D12_ROOT_SIGNATURE_FLAGS(
            D3D12_ROOT_SIGNATURE_FLAG_DENY_VERTEX_SHADER_ROOT_ACCESS |
            D3D12_ROOT_SIGNATURE_FLAG_DENY_HULL_SHADER_ROOT_ACCESS |
            D3D12_ROOT_SIGNATURE_FLAG_DENY_DOMAIN_SHADER_ROOT_ACCESS |
            D3D12_ROOT_SIGNATURE_FLAG_DENY_GEOMETRY_SHADER_ROOT_ACCESS);
        D3D12_ROOT_SIGNATURE_DESC rs{fov_idx + 1u, param, 0, nullptr, kGfxRootFlags};
        ComPtr<ID3DBlob> data, error;
        check(D3D12SerializeRootSignature(&rs, D3D_ROOT_SIGNATURE_VERSION_1, &data, &error), "serialize");
        check(
            dev->CreateRootSignature(0, data->GetBufferPointer(), data->GetBufferSize(), IID_PPV_ARGS(&root)),
            "signature");
        D3D12_GRAPHICS_PIPELINE_STATE_DESC p{};
        p.pRootSignature = root.Get();
        p.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
        p.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
        p.SampleMask = UINT_MAX;
        p.SampleDesc.Count = 1;
        p.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        p.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        p.RasterizerState.DepthClipEnable = TRUE;
        auto &b = p.BlendState.RenderTarget[0];
        b.SrcBlend = b.SrcBlendAlpha = D3D12_BLEND_ONE;
        b.DestBlend = b.DestBlendAlpha = D3D12_BLEND_ZERO;
        b.BlendOp = b.BlendOpAlpha = D3D12_BLEND_OP_ADD;
        b.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        p.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        p.NumRenderTargets = 1;
        p.RTVFormats[0] = kGridFmt;
        check(dev->CreateGraphicsPipelineState(&p, IID_PPV_ARGS(&pso)), "PSO");
        if (fmt == kGridFmt) output_pso = pso;
        else {
            p.RTVFormats[0] = fmt;
            check(dev->CreateGraphicsPipelineState(&p, IID_PPV_ARGS(&output_pso)), "output PSO");
        }
        if (camera_ps) {
            p.PS={camera_ps->GetBufferPointer(),camera_ps->GetBufferSize()};
            check(dev->CreateGraphicsPipelineState(&p,IID_PPV_ARGS(&camera_pso)),"camera PSO");
        }
        if (final_ps) {
            p.PS={final_ps->GetBufferPointer(),final_ps->GetBufferSize()};
            check(dev->CreateGraphicsPipelineState(&p,IID_PPV_ARGS(&final_pso)),"final draw PSO");
        }
    }
    void compute_pipeline(ID3DBlob *cs,ID3DBlob *resolve,bool async_queue,ID3DBlob *area_mid,bool high_proxy,ID3DBlob *flow_cs=nullptr,ID3DBlob *flow_catchup_cs=nullptr) {
        if (async_queue) {
            if (!interop) throw std::runtime_error("Compute proxy requires direct WGC");
            create_queue(dev.Get(),compute,high_proxy,D3D12_COMMAND_LIST_TYPE_COMPUTE);
            check(dev->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&proxy_done)), "compute fence");
        }
        D3D12_DESCRIPTOR_RANGE ranges[4]{
            {D3D12_DESCRIPTOR_RANGE_TYPE_SRV,(resolve || flow_cs)?5u:1u,0,0,0},
            {D3D12_DESCRIPTOR_RANGE_TYPE_UAV,resolve?5u:(uma_proxy?2u:1u),0,0,0},
            {D3D12_DESCRIPTOR_RANGE_TYPE_SRV,1u,5u,0,0},
            {D3D12_DESCRIPTOR_RANGE_TYPE_UAV,1u,2u,0,0}};
        D3D12_ROOT_PARAMETER params[8]{};
        for (UINT n=0;n<3;++n) {
            params[n].ParameterType=D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
            params[n].Constants={n,0,8};
        }
        for (UINT n=0;n<2;++n) {
            params[n+3].ParameterType=D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            params[n+3].DescriptorTable={1,&ranges[n]};
        }
        if (area_mid) {
            params[5].ParameterType=D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            params[5].DescriptorTable={1,&ranges[2]};
            params[6].ParameterType=D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            params[6].DescriptorTable={1,&ranges[3]};
        }
        const UINT fov_idx = area_mid ? 7u : 5u;
        params[fov_idx].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
        params[fov_idx].Descriptor = {4, 0};
        D3D12_STATIC_SAMPLER_DESC samp{};
        samp.Filter=D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT;
        samp.AddressU=samp.AddressV=samp.AddressW=D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        samp.ShaderRegister=0;
        samp.ShaderVisibility=D3D12_SHADER_VISIBILITY_ALL;
        constexpr auto kCsRootFlags = D3D12_ROOT_SIGNATURE_FLAGS(
            D3D12_ROOT_SIGNATURE_FLAG_DENY_VERTEX_SHADER_ROOT_ACCESS |
            D3D12_ROOT_SIGNATURE_FLAG_DENY_HULL_SHADER_ROOT_ACCESS |
            D3D12_ROOT_SIGNATURE_FLAG_DENY_DOMAIN_SHADER_ROOT_ACCESS |
            D3D12_ROOT_SIGNATURE_FLAG_DENY_GEOMETRY_SHADER_ROOT_ACCESS |
            D3D12_ROOT_SIGNATURE_FLAG_DENY_PIXEL_SHADER_ROOT_ACCESS);
        D3D12_ROOT_SIGNATURE_DESC rs{fov_idx+1u,params,1u,&samp, kCsRootFlags};
        ComPtr<ID3DBlob> blob,err;
        check(D3D12SerializeRootSignature(&rs,D3D_ROOT_SIGNATURE_VERSION_1,&blob,&err),"compute root");
        check(dev->CreateRootSignature(0,blob->GetBufferPointer(),blob->GetBufferSize(),
                                       IID_PPV_ARGS(&compute_root)), "compute signature");
        D3D12_COMPUTE_PIPELINE_STATE_DESC p{};
        p.pRootSignature=compute_root.Get();
        p.CS={cs->GetBufferPointer(),cs->GetBufferSize()};
        check(dev->CreateComputePipelineState(&p,IID_PPV_ARGS(&compute_pso)), "compute proxy PSO");
        if (area_mid) {
            p.CS={area_mid->GetBufferPointer(),area_mid->GetBufferSize()};
            check(dev->CreateComputePipelineState(&p,IID_PPV_ARGS(&mid_pso)), "area mid PSO");
        }
        if (resolve) {
            if (selection) throw std::runtime_error("Resolve needs fixed compute");
            p.CS={resolve->GetBufferPointer(),resolve->GetBufferSize()};
            check(dev->CreateComputePipelineState(&p,IID_PPV_ARGS(&resolve_pso)), "compute resolve PSO");
        }
        if (flow_cs && !resolve) {
            p.CS={flow_cs->GetBufferPointer(),flow_cs->GetBufferSize()};
            check(dev->CreateComputePipelineState(&p,IID_PPV_ARGS(&flow_pso)), "compute flow PSO");
            flow_pso->SetName(L"HexEn::ComputeFlowPSO");
        }
        if (flow_catchup_cs && !resolve) {
            D3D12_DESCRIPTOR_RANGE cr[2]{
                {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 5u, 0, 0, 0},
                {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1u, 0, 0, 0},
            };
            D3D12_ROOT_PARAMETER cp[9]{};
            for (UINT n = 0; n < 3; ++n) {
                cp[n].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
                cp[n].Constants = {n, 0, 8};
            }
            cp[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            cp[3].DescriptorTable = {1, &cr[0]};
            cp[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            cp[4].DescriptorTable = {1, &cr[1]};
            for (UINT k = 0; k < 4; ++k) {
                cp[5u + k].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
                cp[5u + k].Descriptor = {6u + k, 0};
            }
            D3D12_ROOT_SIGNATURE_DESC crs{9u, cp, 0, nullptr, kCsRootFlags};
            ComPtr<ID3DBlob> cb, ce;
            check(D3D12SerializeRootSignature(&crs, D3D_ROOT_SIGNATURE_VERSION_1, &cb, &ce), "flow catchup root");
            check(dev->CreateRootSignature(0, cb->GetBufferPointer(), cb->GetBufferSize(),
                                           IID_PPV_ARGS(&flow_catchup_root)), "flow catchup signature");
            D3D12_COMPUTE_PIPELINE_STATE_DESC fp{};
            fp.pRootSignature = flow_catchup_root.Get();
            fp.CS = {flow_catchup_cs->GetBufferPointer(), flow_catchup_cs->GetBufferSize()};
            check(dev->CreateComputePipelineState(&fp, IID_PPV_ARGS(&flow_catchup_pso)), "compute flow catchup PSO");
            flow_catchup_pso->SetName(L"HexEn::ComputeFlowCatchupPSO");
        }
    }
    void hold_pipeline(ID3DBlob* hold_cs) {
        D3D12_DESCRIPTOR_RANGE ranges[3]{
            {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1u, 0u, 0, 0},
            {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1u, 1u, 0, 0},
            {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1u, 0u, 0, 0}};
        D3D12_ROOT_PARAMETER params[7]{};
        for (UINT n = 0; n < 4; ++n) {
            params[n].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
            params[n].Constants = {n, 0, n == 3 ? 16u : 8u};
        }
        for (UINT n = 0; n < 3; ++n) {
            params[n + 4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            params[n + 4].DescriptorTable = {1, &ranges[n]};
        }
        D3D12_STATIC_SAMPLER_DESC samp{};
        samp.Filter = D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT;
        samp.AddressU = samp.AddressV = samp.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        samp.ShaderRegister = 0;
        samp.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        constexpr auto kHoldRootFlags = D3D12_ROOT_SIGNATURE_FLAGS(
            D3D12_ROOT_SIGNATURE_FLAG_DENY_VERTEX_SHADER_ROOT_ACCESS |
            D3D12_ROOT_SIGNATURE_FLAG_DENY_HULL_SHADER_ROOT_ACCESS |
            D3D12_ROOT_SIGNATURE_FLAG_DENY_DOMAIN_SHADER_ROOT_ACCESS |
            D3D12_ROOT_SIGNATURE_FLAG_DENY_GEOMETRY_SHADER_ROOT_ACCESS |
            D3D12_ROOT_SIGNATURE_FLAG_DENY_PIXEL_SHADER_ROOT_ACCESS);
        D3D12_ROOT_SIGNATURE_DESC rs{7u, params, 1u, &samp, kHoldRootFlags};
        ComPtr<ID3DBlob> blob, err;
        check(D3D12SerializeRootSignature(&rs, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err), "hold root");
        check(dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(),
                                       IID_PPV_ARGS(&hold_root)), "hold signature");
        D3D12_COMPUTE_PIPELINE_STATE_DESC p{};
        p.pRootSignature = hold_root.Get();
        p.CS = {hold_cs->GetBufferPointer(), hold_cs->GetBufferSize()};
        check(dev->CreateComputePipelineState(&p, IID_PPV_ARGS(&hold_pso)), "hold PSO");
    }
    Dx12Hybrid(IDXGIAdapter *adapter, ID3D11Device *capture, ID3D11DeviceContext *ctx, UINT w, UINT h,
               ID3DBlob *vs, ID3DBlob *ps, ID3D12CommandQueue *direct=nullptr,bool high=false,
               bool isolate=false, ID3DBlob* cs=nullptr, hexen::ProxyRouter::Stats* stats=nullptr,
               ID3DBlob* resolve=nullptr, UINT g1_w=320, UINT g1_h=192, UINT g2_w=384, UINT g2_h=224,
               DXGI_FORMAT output_fmt=kGridFmt, ID3DBlob* final_ps=nullptr,
               bool enable_uma_proxy=false, bool enable_grid_ring=false, bool enable_host_grid=false,
               bool enable_discard=false, ID3DBlob* area_mid_cs=nullptr, ID3DBlob* area_out_cs=nullptr, ID3DBlob *camera_ps=nullptr, ID3DBlob *hold_cs=nullptr, bool matched_guide=false, bool adaptive=false, bool linear=false, bool high_proxy=false, ID3DBlob* flow_cs=nullptr, ID3DBlob* flow_catchup_cs=nullptr, bool enable_flow_8x8=true)
        : uma_proxy(enable_uma_proxy), grid_ring(enable_grid_ring || enable_host_grid), host_grid(enable_host_grid),
          discard_targets(enable_discard), area_proxy(area_mid_cs != nullptr), flow_8x8(enable_flow_8x8),
          fmt(output_fmt), grid1_w(g1_w), grid1_h(g1_h), grid2_w(g2_w), grid2_h(g2_h),
          compact_w(std::max(g1_w, g2_w)), compact_h(g1_h + g2_h),
          flow_w(enable_flow_8x8 ? (g2_w + 7u) / 8u : (g2_w + 15u) / 16u),
          flow_h(enable_flow_8x8 ? (g2_h + 7u) / 8u : (g2_h + 15u) / 16u),
          compact_pitch(enable_uma_proxy ? compact_w * 8u : ((compact_w * 8u + 255u) & ~255u)),
          grid_pitch((g2_w * 8u + 255u) & ~255u),
          grid_bytes(grid_pitch * g2_h),
          selection(stats), width(w), height(h) {
        resident_guide=matched_guide;
        linear_edit=linear;
        if(linear_edit && !resident_guide) throw std::runtime_error("Linear edit requires matched Sync");
        adaptive_input=adaptive;
        shared_input=uma_proxy && !adaptive;
        if(adaptive && (!resident_guide || !uma_proxy))
            throw std::runtime_error("Adaptive input requires the shared matched renderer");
        if (resident_guide && (grid_ring ||
#ifdef HEXEN_SCANOUT_LAB
                               (resolve && uma_proxy) ||
#else
                               resolve ||
#endif
                               !cs || !direct || stats ||
                               final_ps || camera_ps || grid_pitch!=grid2_w*8u))
            throw std::runtime_error("Incompatible matched guide layout");
        if (stats && !cs) throw std::runtime_error("Missing adaptive compute shader");
        if (!grid2_w || !grid2_h) throw std::runtime_error("Invalid DX12 grid");
        if (uma_proxy && !cs && !area_out_cs) throw std::runtime_error("DX12 UMA proxy requires compute proxy");
        if (uma_proxy && (compact_w * 8u) % 256u) throw std::runtime_error("DX12 UMA proxy requires 256-byte aligned width");
        ID3DBlob* proxy_cs = area_out_cs ? area_out_cs : cs;
        if (area_proxy && !proxy_cs) throw std::runtime_error("DX12 area proxy requires csProxy shader");
        ComPtr<ID3D11Device5> bridge;
        check(ctx->QueryInterface(IID_PPV_ARGS(&capture_ctx)), "D3D11 context");
        if (direct) {
            check(direct->GetDevice(IID_PPV_ARGS(&dev)), "capture queue device");
            // Unwrap inserts the source dependencies onto the actual consuming
            // queue. The lease returns its retirement fence to 11on12.
            if (isolate) create_queue(dev.Get(),queue,high);
            else queue=direct;
            check(capture->QueryInterface(IID_PPV_ARGS(&interop)), "11on12 checkout");
        } else {
            check(capture->QueryInterface(IID_PPV_ARGS(&bridge)), "D3D11 device");
            check(D3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev)), "device");
            create_queue(dev.Get(),queue,high);
            check(dev->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&acquired)), "capture fence");
            share(acquired.Get(), [&](HANDLE h) { return bridge->OpenSharedFence(h, IID_PPV_ARGS(&ready)); });
        }
        if (uma_proxy || host_grid) {
            D3D12_FEATURE_DATA_ARCHITECTURE arch{};
            check(dev->CheckFeatureSupport(D3D12_FEATURE_ARCHITECTURE, &arch, sizeof(arch)), "UMA query");
            if (!arch.UMA) {
                if (uma_proxy) throw std::runtime_error("DX12 UMA proxy requires unified memory");
                host_grid = false;
                host_grid_fallback = true;
            }
            if (uma_proxy) compact_g2_only = !adaptive && (selection == nullptr);
        }
        check(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&completed)), "completion");
        {
            D3D12_FEATURE_DATA_D3D12_OPTIONS5 opt5{};
            if (SUCCEEDED(dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &opt5, sizeof(opt5)))) {
                render_passes_tier = opt5.RenderPassesTier;
            }
        }
        queue->SetName(L"HexEn::DirectQueue");
        completed->SetName(L"HexEn::CompletedFence");
        camera=camera_ps!=nullptr;
        if(camera && (compact_h<288 || compact_w<160 || !area_mid_cs || width<320 || height<256))
            throw std::runtime_error("Unsupported camera field");
        pipeline(vs, ps, final_ps, camera_ps);
        if (resolve && !cs) throw std::runtime_error("Missing compute proxy");
        if (high_proxy && !cs) throw std::runtime_error("Proxy priority requires a compute queue");
        if (proxy_cs) compute_pipeline(proxy_cs, resolve, cs != nullptr, area_mid_cs, high_proxy, flow_cs, flow_catchup_cs);
        if (camera && hold_cs) hold_pipeline(hold_cs);
        si = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        const UINT base_slots = slots * (resolve ? 18u : proxy_cs ? 17u : 15u) + UINT(resolve ? 5u : 0u);
        mid_srv_base = base_slots;
        hold_srv_base = base_slots + UINT(area_proxy ? slots * 2u : 0u);
        flow_uav_base = hold_srv_base + UINT(camera ? slots + 2u : 0u);
        heap(srv, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
             flow_uav_base + UINT(flow_pso ? slots : 0u), true);
        if (camera) {
            hold_mask = texture(grid2_w, grid2_h, false, false, true, true, DXGI_FORMAT_R8_UNORM, false);
            D3D12_UNORDERED_ACCESS_VIEW_DESC huav{};
            huav.Format = DXGI_FORMAT_R8_UNORM;
            huav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
            dev->CreateUnorderedAccessView(hold_mask.Get(), nullptr, &huav, cpu(srv.Get(), hold_srv_base + slots, si));
            D3D12_SHADER_RESOURCE_VIEW_DESC hsrv{};
            hsrv.Format = DXGI_FORMAT_R8_UNORM;
            hsrv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            hsrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            hsrv.Texture2D.MipLevels = 1;
            dev->CreateShaderResourceView(hold_mask.Get(), &hsrv, cpu(srv.Get(), hold_srv_base + slots + 1, si));
        }
        if (resolve && !resident_guide) {
            scratch=texture(w,h,false,false,true,false,fmt);
            dev->CreateUnorderedAccessView(scratch.Get(),nullptr,nullptr,cpu(srv.Get(),18*slots,si));
        }
        heap(rtv, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, slots * 3 + 4, false);
        srv->SetName(L"HexEn::SrvUavHeap");
        rtv->SetName(L"HexEn::RtvHeap");
        ri = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
        if (grid_ring) {
            const D3D12_RESOURCE_STATES st0 = resolve
                ? D3D12_RESOURCE_STATE_COMMON
                : D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
            if (host_grid) {
                D3D12_HEAP_PROPERTIES chp{};
                chp.Type = D3D12_HEAP_TYPE_CUSTOM;
                chp.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_WRITE_BACK;
                chp.MemoryPoolPreference = D3D12_MEMORY_POOL_L0;
                D3D12_RESOURCE_DESC cd{};
                cd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
                cd.Width = grid2_w; cd.Height = grid2_h;
                cd.DepthOrArraySize = cd.MipLevels = cd.SampleDesc.Count = 1;
                cd.Format = kGridFmt;
                cd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
                D3D12_RANGE none{0, 0};
                for (UINT p = 0; p < slots; ++p) {
                    D3D12_HEAP_FLAGS hflags = D3D12_HEAP_FLAG_NONE;
#ifdef D3D12_HEAP_FLAG_CREATE_NOT_ZEROED
                    hflags = D3D12_HEAP_FLAG_CREATE_NOT_ZEROED;
#endif
                    auto make_host_tex = [&](Resource& dst) -> bool {
                        if (SUCCEEDED(dev->CreateCommittedResource(&chp, hflags, &cd, st0, nullptr, IID_PPV_ARGS(&dst))))
                            return true;
                        return hflags != D3D12_HEAP_FLAG_NONE &&
                               SUCCEEDED(dev->CreateCommittedResource(&chp, D3D12_HEAP_FLAG_NONE, &cd, st0, nullptr, IID_PPV_ARGS(&dst)));
                    };
                    if (!make_host_tex(pairs[p].edit) ||
                        !make_host_tex(pairs[p].guide) ||
                        FAILED(pairs[p].edit->Map(0, &none, nullptr)) ||
                        FAILED(pairs[p].guide->Map(0, &none, nullptr))) {
                        host_grid = false;
                        host_grid_fallback = true;
                        break;
                    }
                    pairs[p].host = true;
                }
                if (host_grid_fallback) {
                    for (UINT p = 0; p < slots; ++p) {
                        pairs[p].edit.Reset();
                        pairs[p].guide.Reset();
                        pairs[p].host = false;
                    }
                }
            }
            if (!host_grid) {
                for (UINT p = 0; p < slots; ++p) {
                    pairs[p].edit = texture(grid2_w, grid2_h, false, false, false, resolve != nullptr);
                    pairs[p].guide = texture(grid2_w, grid2_h, false, false, false, resolve != nullptr);
                    pairs[p].upload = buffer(2 * grid_bytes, true, &pairs[p].write);
                    pairs[p].host = false;
                }
            }
        }
        fovea_cb = buffer(256, true, &fovea_mapped);
        if (fovea_mapped) std::memset(fovea_mapped, 0, 256);
        for (UINT i = 0; i < slots; ++i) {
            auto &s = ring[i];
            if (!interop) {
                s.base = texture(w, h, true, false, false, false, fmt);
                share(s.base.Get(),
                      [&](HANDLE v) { return bridge->OpenSharedResource1(v, IID_PPV_ARGS(&s.capture)); });
            }
            const bool have_proxy_cs = (cs != nullptr) || area_proxy;
            s.compact = texture(compact_g2_only ? grid2_w : compact_w, compact_g2_only ? grid2_h : compact_h,
                                false, (!cs || selection) && !area_proxy, have_proxy_cs);
            const bool flow_is_uav = (resolve != nullptr) || (flow_pso != nullptr);
            s.flow = texture(flow_w, flow_h, false, !flow_is_uav, flow_is_uav, false, kGridFmt, false);
            if (area_proxy) {
                const UINT mw = (width + 3u) / 4u, mh = (height + 3u) / 4u;
                s.mid = texture(mw, mh, false, false, true, true, kGridFmt);
            }
            if (!grid_ring) {
                if (!linear_edit) s.edit = texture(grid2_w, grid2_h,false,false,false,resolve!=nullptr);
                if (!resident_guide) s.guide = texture(grid2_w, grid2_h,false,false,false,resolve!=nullptr);
                s.upload = buffer(resident_guide ? grid_bytes : 2 * grid_bytes, true, &s.write);
            }
            if (uma_proxy) {
                D3D12_HEAP_PROPERTIES rhp{};
                rhp.Type = D3D12_HEAP_TYPE_CUSTOM;
                rhp.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_WRITE_BACK;
                rhp.MemoryPoolPreference = D3D12_MEMORY_POOL_L0;
                D3D12_RESOURCE_DESC rbd{};
                rbd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
                rbd.Width = UINT64(compact_pitch) * compact_h;
                rbd.Height = rbd.DepthOrArraySize = rbd.MipLevels = rbd.SampleDesc.Count = 1;
                rbd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                rbd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
                check(dev->CreateCommittedResource(&rhp, D3D12_HEAP_FLAG_NONE, &rbd,
                                                   adaptive ? D3D12_RESOURCE_STATE_COMMON : D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                                   nullptr, IID_PPV_ARGS(&s.read)), "uma proxy readback");
                check(s.read->Map(0, nullptr, reinterpret_cast<void**>(&s.mapped)), "uma proxy map");
            } else {
                s.read = buffer(compact_pitch * compact_h, false, &s.mapped);
            }
            if (have_proxy_cs) {
                dev->CreateUnorderedAccessView(s.compact.Get(),nullptr,nullptr,cpu(srv.Get(),15*slots+2*i,si));
                if (uma_proxy) {
                    D3D12_UNORDERED_ACCESS_VIEW_DESC udesc{};
                    udesc.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
                    udesc.Buffer.NumElements = compact_w * compact_h;
                    udesc.Buffer.StructureByteStride = 8;
                    dev->CreateUnorderedAccessView(s.read.Get(),nullptr,&udesc,cpu(srv.Get(),15*slots+2*i+1,si));
                }
            }
            if (area_proxy) {
                D3D12_SHADER_RESOURCE_VIEW_DESC mdesc{};
                mdesc.Format = kGridFmt;
                mdesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                mdesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                mdesc.Texture2D.MipLevels = 1;
                dev->CreateShaderResourceView(s.mid.Get(), &mdesc, cpu(srv.Get(), mid_srv_base + 2 * i, si));
                dev->CreateUnorderedAccessView(s.mid.Get(), nullptr, nullptr, cpu(srv.Get(), mid_srv_base + 2 * i + 1, si));
            }
            if (camera) {
                D3D12_SHADER_RESOURCE_VIEW_DESC cdesc{};
                cdesc.Format = kGridFmt;
                cdesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                cdesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                cdesc.Texture2D.MipLevels = 1;
                dev->CreateShaderResourceView(s.compact.Get(), &cdesc, cpu(srv.Get(), hold_srv_base + i, si));
            }
            if (cs) {
                constexpr auto type=D3D12_COMMAND_LIST_TYPE_COMPUTE;
                check(dev->CreateCommandAllocator(type,IID_PPV_ARGS(&s.compute_alloc)),"proxy allocator");
                check(dev->CreateCommandList(0,type,s.compute_alloc.Get(), area_proxy ? mid_pso.Get() : compute_pso.Get(),
                                             IID_PPV_ARGS(&s.compute_list)),"proxy list");
                check(s.compute_list->Close(),"close proxy");
            }
            if ((!cs || selection) && !area_proxy) dev->CreateRenderTargetView(s.compact.Get(), nullptr, target(3 * i));
            if (resolve)
                dev->CreateUnorderedAccessView(s.flow.Get(),nullptr,nullptr,cpu(srv.Get(),17*slots+i,si));
            else if (flow_pso)
                dev->CreateUnorderedAccessView(s.flow.Get(),nullptr,nullptr,cpu(srv.Get(),flow_uav_base+i,si));
            else dev->CreateRenderTargetView(s.flow.Get(), nullptr, target(3 * i + 1));
            D3D12_SHADER_RESOURCE_VIEW_DESC desc{};
            desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            desc.Texture2D.MipLevels = 1;
            ID3D12Resource* init_edit = grid_ring ? pairs[0].edit.Get() : s.edit.Get();
            ID3D12Resource* init_guide = grid_ring ? pairs[0].guide.Get() : s.guide.Get();
            for (UINT pass = 0; pass < 3; ++pass) {
                ID3D12Resource *inputs[] = {s.base.Get(), pass ? init_edit : nullptr,
                                            pass ? init_guide : nullptr, pass ? s.compact.Get() : nullptr,
                                            pass == 2 ? s.flow.Get() : nullptr};
                for (UINT k = 0; k < 5; ++k) {
                    // A matched upload slot is immutable until its direct fence retires.
                    // Typed FP16 reads preserve the texture tap values without a copy.
                    if (linear_edit && k==1 && pass) {
                        D3D12_SHADER_RESOURCE_VIEW_DESC view{};
                        view.Format=kGridFmt;
                        view.ViewDimension=D3D12_SRV_DIMENSION_BUFFER;
                        view.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                        view.Buffer.NumElements=grid2_w*grid2_h;
                        dev->CreateShaderResourceView(s.upload.Get(), &view,
                                                      cpu(srv.Get(), 15 * i + 5 * pass + k, si));
                        continue;
                    }
                    desc.Format = (k == 0) ? fmt : kGridFmt;
                    dev->CreateShaderResourceView(inputs[k], &desc,
                                                  cpu(srv.Get(), 15 * i + 5 * pass + k, si));
                }
            }
            check(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&s.allocator)),
                  "allocator");
            check(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, s.allocator.Get(), pso.Get(),
                                         IID_PPV_ARGS(&s.list)),
                  "list");
            s.list.As(&s.list4);
            check(s.list->Close(), "initial close");
        }
    }
    Dx12Hybrid(const Dx12Hybrid &) = delete;
    ID3D12CommandQueue* final_queue() const {
#ifdef HEXEN_SCANOUT_LAB
        if(surface_lane) return surface_lane.Get();
        if(resident_guide && resolve_pso) return compute.Get();
#endif
        return queue.Get();
    }
    ~Dx12Hybrid() {
        if (!serial)
            return;
        // Queue a terminal fence after the last Present before retiring buffers.
        if (FAILED(final_queue()->Signal(completed.Get(), ++serial)))
            return;
        HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (event) {
            if (SUCCEEDED(completed->SetEventOnCompletion(serial, event)) &&
                WaitForSingleObject(event, 2000)==WAIT_OBJECT_0 && trace &&
                completed->GetCompletedValue()!=UINT64_MAX) {
                for (UINT i=0;i<slots;i++) trace->collect(i,capture_ctx.Get());
            }
            CloseHandle(event);
        }
    }
    void enable_inline_flow_steps() {
        if (resident_guide || resolve_pso || !flow_catchup_pso || grid2_w < 64u || grid2_h < 64u) return;
        if (!flow_steps) {
            flow_steps = std::make_unique<dx12_flow_steps::Engine>();
            flow_steps->init(dev.Get(), grid2_w, grid2_h);
            ID3D12Resource* ctexs[slots]{};
            for (UINT i = 0; i < slots; ++i) ctexs[i] = ring[i].compact.Get();
            flow_steps->register_compact_srvs(ctexs, slots, kGridFmt);
        }
        inline_gpu_flow_step = true;
    }
    void set_inline_gpu_flow_step(bool enable) {
        if (inline_gpu_flow_step == enable) return;
        if (enable) {
            enable_inline_flow_steps();
            if (flow_steps) flow_steps->reset_history();
        } else {
            inline_gpu_flow_step = false;
            if (flow_steps) flow_steps->reset_history();
        }
    }
    void invalidate_grids() {
        for (auto &s : ring) { s.grid_version = 0; s.pair = -1; }
        for (auto &p : pairs) { p.version = 0; p.uploaded = false; p.direct_packed = false; }
        active_pair = -1;
        if (slip) { slip->last_real_slot = -1; slip->prev_real_slot = -1; }
        if (flow_steps) flow_steps->reset_history();
    }
    // One outstanding registration per renderer. A stale signal is only
    // a hint. The capture thread checks the actual value again before use.
    struct DrawWake {
        HANDLE event=nullptr;
        uint64_t armed=0;
        ~DrawWake() { if(event) CloseHandle(event); }
    } draw_wake;
    HANDLE notify_draw(uint64_t target) {
        auto& w=draw_wake;
        if (!target || (w.armed && retired()<w.armed)) return nullptr;
        if (!w.event) w.event=CreateEventW(nullptr,FALSE,FALSE,nullptr);
        if (!w.event || !ResetEvent(w.event) ||
            FAILED(completed->SetEventOnCompletion(target,w.event))) return nullptr;
        w.armed=target;
        return w.event;
    }
    BYTE* pack_target(uint64_t version, bool spare_only=false) {
        if (!grid_ring) return nullptr;
        const auto done = retired();
        bool busy[slots]{};
        for (UINT k = 0; k < slots; ++k) {
            if (ring[k].pair >= 0 && ring[k].done > done)
                busy[ring[k].pair] = true;
        }
        for (int pass = 0; pass < (spare_only ? 1 : 2); ++pass) {
            for (UINT p = 0; p < slots; ++p) {
                if ((pass == 0 && int(p) == active_pair) || busy[p] || pairs[p].retired > done) continue;
                active_pair = int(p);
                pairs[p].version = version;
                pairs[p].uploaded = false;
                pairs[p].direct_packed = !host_grid;
                return host_grid ? nullptr : pairs[p].write;
            }
        }
        return nullptr;
    }
    void bind_pair_srvs(UINT i, int p) {
        D3D12_SHADER_RESOURCE_VIEW_DESC desc{};
        desc.Format = kGridFmt;
        desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        desc.Texture2D.MipLevels = 1;
        for (UINT pass = 1; pass < 3; ++pass) {
            dev->CreateShaderResourceView(pairs[p].edit.Get(), &desc, cpu(srv.Get(), 15 * i + 5 * pass + 1, si));
            dev->CreateShaderResourceView(pairs[p].guide.Get(), &desc, cpu(srv.Get(), 15 * i + 5 * pass + 2, si));
        }
        ring[i].pair = p;
    }
    int prepare_pair(ID3D12GraphicsCommandList* cmd, UINT i, D3D12_RESOURCE_STATES read_state,
                     const void* edits, const void* guides, uint64_t grid_version) {
        int p = -1;
        if (active_pair >= 0 && (!grid_version || pairs[active_pair].version == grid_version)) {
            p = active_pair;
        } else if (grid_version) {
            for (int k = 0; k < int(slots); ++k) {
                if (pairs[k].version == grid_version) { p = k; break; }
            }
        }
        if (p < 0) {
            pack_target(grid_version);
            p = active_pair;
            if (p < 0) throw std::runtime_error("No free DX12 grid pair");
            pairs[p].direct_packed = false;
        }
        active_pair = p;
        auto& pair = pairs[p];
        if (ring[i].pair != p) bind_pair_srvs(i, p);
        if (!pair.uploaded) {
            if (pair.host) {
                const UINT row_bytes = grid2_w * 8u;
                const UINT slice_bytes = row_bytes * grid2_h;
                if (edits) check(pair.edit->WriteToSubresource(0, nullptr, edits, row_bytes, slice_bytes), "host edit write");
                if (guides) check(pair.guide->WriteToSubresource(0, nullptr, guides, row_bytes, slice_bytes), "host guide write");
                ++host_grid_writes;
            } else {
                if (!pair.direct_packed) {
                    if (edits) write_upload_grid(pair.write, edits);
                    if (guides) write_upload_grid(pair.write + grid_bytes, guides);
                }
                D3D12_RESOURCE_BARRIER pre[2]{
                    tr_bar(pair.edit.Get(), read_state, D3D12_RESOURCE_STATE_COPY_DEST),
                    tr_bar(pair.guide.Get(), read_state, D3D12_RESOURCE_STATE_COPY_DEST),
                };
                cmd->ResourceBarrier(2, pre);
                auto a_edit = location(pair.upload.Get(), grid2_w, grid2_h, grid_pitch, 0);
                auto b_edit = location(pair.edit.Get());
                auto a_guide = location(pair.upload.Get(), grid2_w, grid2_h, grid_pitch, grid_bytes);
                auto b_guide = location(pair.guide.Get());
                cmd->CopyTextureRegion(&b_edit, 0, 0, 0, &a_edit, nullptr);
                cmd->CopyTextureRegion(&b_guide, 0, 0, 0, &a_guide, nullptr);
                D3D12_RESOURCE_BARRIER post[2]{
                    tr_bar(pair.edit.Get(), D3D12_RESOURCE_STATE_COPY_DEST, read_state),
                    tr_bar(pair.guide.Get(), D3D12_RESOURCE_STATE_COPY_DEST, read_state),
                };
                cmd->ResourceBarrier(2, post);
                ++grid_uploads;
            }
            pair.uploaded = true;
            pair.direct_packed = false;
        } else {
            ++grid_reuses;
        }
        return p;
    }
    ComPtr<ID3D12CommandAllocator> rb_alloc;
    ComPtr<ID3D12GraphicsCommandList> rb_list;
    Resource prod_readback;
    BYTE* prod_readback_ptr = nullptr;
    UINT prod_readback_pitch = 0, prod_readback_bytes = 0;

    Resource create_offscreen_rt() {
        return texture(width, height, false, true, false, true, fmt);
    }

    void readback_texture(ID3D12Resource* tex, void* dst, UINT dst_row_bytes) {
        if (!tex || !dst || !dst_row_bytes) throw std::runtime_error("Invalid DX12 readback target");
        const UINT bpp = (fmt == kGridFmt) ? 8u : 4u;
        const UINT pitch = (width * bpp + 255u) & ~255u;
        const UINT bytes = pitch * height;
        if (!prod_readback || prod_readback_bytes < bytes) {
            prod_readback = buffer(bytes, false, &prod_readback_ptr);
            prod_readback_pitch = pitch;
            prod_readback_bytes = bytes;
        }
        if (!rb_alloc) {
            check(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&rb_alloc)), "readback alloc");
            check(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, rb_alloc.Get(), nullptr, IID_PPV_ARGS(&rb_list)), "readback list");
            check(rb_list->Close(), "readback close init");
        }
        if (retired() < serial) {
            HANDLE ev = notify_draw(serial);
            if (!ev || WaitForSingleObject(ev, 2000) != WAIT_OBJECT_0 || retired() < serial)
                throw std::runtime_error("DX12 readback fence timeout");
        }
        check(rb_alloc->Reset(), "readback alloc reset");
        check(rb_list->Reset(rb_alloc.Get(), nullptr), "readback list reset");
        D3D12_RESOURCE_BARRIER to_copy{};
        to_copy.Transition = {tex, 0, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE};
        rb_list->ResourceBarrier(1, &to_copy);
        auto src_loc = location(tex), dst_loc = location(prod_readback.Get(), width, height, prod_readback_pitch, 0, fmt);
        rb_list->CopyTextureRegion(&dst_loc, 0, 0, 0, &src_loc, nullptr);
        D3D12_RESOURCE_BARRIER to_common{};
        to_common.Transition = {tex, 0, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON};
        rb_list->ResourceBarrier(1, &to_common);
        check(rb_list->Close(), "readback list close");
        ID3D12CommandList* lists[] = {rb_list.Get()};
        queue->ExecuteCommandLists(1, lists);
        check(queue->Signal(completed.Get(), ++serial), "readback signal");
        HANDLE ev = notify_draw(serial);
        if (!ev || WaitForSingleObject(ev, 2000) != WAIT_OBJECT_0 || retired() < serial)
            throw std::runtime_error("DX12 readback wait timeout");
        const UINT copy_bytes = std::min(dst_row_bytes, width * bpp);
        auto* out_b = static_cast<BYTE*>(dst);
        for (UINT y = 0; y < height; ++y) {
            std::memcpy(out_b + size_t(y) * dst_row_bytes,
                        prod_readback_ptr + size_t(y) * prod_readback_pitch, copy_bytes);
        }
    }

    uint64_t retired() {
        auto n = completed->GetCompletedValue();
        if (n == UINT64_MAX) {
            const HRESULT reason = dev ? dev->GetDeviceRemovedReason() : DXGI_ERROR_DEVICE_REMOVED;
            char msg[96];
            std::snprintf(msg, sizeof(msg), "DX12 device removed (reason=0x%08lx)", static_cast<unsigned long>(reason));
            throw std::runtime_error(msg);
        }
        return n;
    }
    static D3D12_RESOURCE_BARRIER tr_bar(ID3D12Resource* t, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition = {t, 0, from, to};
        return b;
    }
    static void barrier(Slot &s, ID3D12Resource *t, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
        auto b = tr_bar(t, from, to);
        s.list->ResourceBarrier(1, &b);
    }
    static D3D12_TEXTURE_COPY_LOCATION location(ID3D12Resource *r, UINT w = 0, UINT rows = 0,
                                                UINT row_pitch = 0, UINT offset = 0, DXGI_FORMAT lfmt = kGridFmt) {
        D3D12_TEXTURE_COPY_LOCATION l{};
        l.pResource = r;
        if (rows) {
            l.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            l.PlacedFootprint = {offset, {lfmt, w, rows, 1, row_pitch}};
        }
        return l;
    }
    GridView grid_view(int split_x = 0, int split_mode = 0) const {
        int packed=compact_g2_only ? 1 : 0;
        if (draw_fit) {
            // Same integer rounding as reconstruct(). Bit zero selects the
            // proxy plane. Keep the second word free for Framewarp motion.
            const UINT x=std::min(grid2_w,(UINT(width)*grid2_h+height/2)/height);
            const UINT y=std::min(grid2_h,(UINT(height)*grid2_w+width/2)/width);
            if (x>32767 || y>32767) throw std::runtime_error("DX12 grid fit out of range");
            packed|=int((x<<1)|(y<<16));
        }
        return {int(grid1_w), int(grid1_h), int(grid2_w), int(grid2_h), split_x, split_mode, packed, 0};
    }
    void write_upload_grid(BYTE* dst, const void* src) const {
        const UINT src_pitch = grid2_w * 8u;
        if (grid_pitch == src_pitch) {
            std::memcpy(dst, src, size_t(src_pitch) * grid2_h);
            return;
        }
        const auto* sp = static_cast<const BYTE*>(src);
        for (UINT y = 0; y < grid2_h; ++y)
            std::memcpy(dst + size_t(y) * grid_pitch, sp + size_t(y) * src_pitch, src_pitch);
    }
    // The caller already found a retired slot. Prefer a spare only when
    // split proxy + draw + fill wrapped the fence back onto live history.
    static UINT prefer_spare(UINT first, UINT keep, UINT consumed, const Slot* candidates,
                             uint64_t done, uint64_t acquired_value, UINT in_use_mask = 0,
                             uint64_t proxy_done_val = UINT64_MAX) {
        if (keep & (1u<<first)) {
            for (UINT k=1; k<slots; ++k) {
                UINT other=(first+k)%slots;
                const bool proxy_ok = !candidates[other].proxy ||
                    candidates[other].proxy <= (candidates[other].async_proxy ? proxy_done_val : done);
                if (!(in_use_mask & (1u<<other)) && (consumed & ~keep & (1u<<other)) &&
                    candidates[other].done<=done && candidates[other].input<=acquired_value && proxy_ok)
                    return other;
            }
        }
        return first; // No extra wait, no eviction of an unread proxy.
    }
    bool begin(ID3D11Texture2D *src, UINT x, UINT y, Lease* lease=nullptr,
               UINT keep=0, UINT consumed=0, UINT in_use_mask=0) {
        pending = -1;
        auto done = retired();
        auto acquired_value = acquired ? acquired->GetCompletedValue() : 0;
        uint64_t proxy_done_val = UINT64_MAX;
        if (proxy_done) {
            proxy_done_val = proxy_done->GetCompletedValue();
            if (proxy_done_val == UINT64_MAX)
                throw std::runtime_error("DX12 proxy device removed");
        }
        for (UINT n = 0; n < slots; ++n) {
            UINT i = (serial + n) % slots;
            const bool proxy_busy = ring[i].proxy && !motion_ready(ring[i]);
            if ((in_use_mask & (1u << i)) != 0 || ring[i].done > done || ring[i].input > acquired_value || proxy_busy)
                continue;
            const UINT selected=prefer_spare(i,keep,consumed,ring,done,acquired_value,in_use_mask,proxy_done_val);
            used_spare=selected!=i;
            i=selected;
            auto &s = ring[i];
            if (s.has_flow_readback) snapshot_flow_readback(i, done);
            if (draw_timers) draw_timers->harvest(i, done);
            if (trace) trace->begin(*this,i);
            if (interop) {
                D3D11_TEXTURE2D_DESC td{};
                src->GetDesc(&td);
                if (!lease || lease->owner || width>td.Width || height>td.Height ||
                    x>td.Width-width || y>td.Height-height ||
                    td.Format!=fmt || td.ArraySize!=1 || td.SampleDesc.Count!=1 ||
                    !(td.BindFlags & D3D11_BIND_SHADER_RESOURCE) ||
                    (td.MiscFlags & (D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX | D3D11_RESOURCE_MISC_GDI_COMPATIBLE)))
                    throw std::runtime_error("DX12 direct input needs a valid Window WGC region");
                // Bind the decision to this retired slot before checkout.
                // The device, chain and other in-flight frames stay untouched.
                s.async_proxy=bool(compute);
                if (selection) {
                    const double now=Dx12QueueTrace::clock_ms();
                    if (adaptive_final)
                        use_final=final_policy.observe(now,router.timeouts,*final_stats);
                    s.delta=router.previous ? now-router.previous : 0;
                    s.async_proxy=router.begin(now,*selection);
                    s.generation=router.epoch;
                    s.submitted=now;
                }
                // Split compute retains its independent early fence. On
                // graphics, pack proxy and draw into one ordered submission.
                if (pack_graphics) split_proxy=s.async_proxy;
                const HRESULT uhr = interop->UnwrapUnderlyingResource(
                    src, s.async_proxy ? compute.Get() : queue.Get(), IID_PPV_ARGS(&lease->image));
                if (FAILED(uhr)) {
                    char msg[192];
                    std::snprintf(msg, sizeof(msg),
                                  "DX12 borrow WGC (0x%08lx) [slot=%u async=%d fmt=%u bind=0x%x misc=0x%x]",
                                  uhr, i, s.async_proxy ? 1 : 0, UINT(td.Format), td.BindFlags, td.MiscFlags);
                    throw std::runtime_error(msg);
                }
                lease->src=src;
                lease->owner=this;
                lease->slot=&s;
                capture_ctx->Flush();
                if (lease->image->GetDesc().Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE)
                    throw std::runtime_error("DX12 WGC input cannot be sampled");
                // All three passes use t0. Only rewrite retired descriptors.
                // Read-only SRV promotion from COMMON decays on Execute.
                D3D12_SHADER_RESOURCE_VIEW_DESC view{};
                view.Format=fmt;
                view.ViewDimension=D3D12_SRV_DIMENSION_TEXTURE2D;
                view.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                view.Texture2D.MipLevels=1;
                for (UINT pass=work==Work::Blit ? 3u : 0u;pass<3;pass++)
                    dev->CreateShaderResourceView(lease->image.Get(),&view,cpu(srv.Get(),15*i+5*pass,si));
                s.current_input = lease->image.Get();
                s.origin_x=int(x);
                s.origin_y=int(y);
                ++serial;
                pending=int(i);
                return true;
            }
            D3D11_BOX box{x, y, 0, x + width, y + height, 1};
            capture_ctx->CopySubresourceRegion(s.capture.Get(), 0, 0, 0, 0, src, 0, &box);
            if (trace) trace->copied(i,capture_ctx.Get());
            check(capture_ctx->Signal(ready.Get(), ++serial), "capture signal");
            capture_ctx->Flush();
            // Retire even if an intervening change cancels reconstruction.
            check(queue->Wait(acquired.Get(), serial), "wait for crop");
            s.current_input = s.base.Get();
            s.input = serial;
            pending = int(i);
            return true;
        }
        return false;
    }
    void copy_compact_to_read(ID3D12GraphicsCommandList* cmd, Slot& s) {
        if (adaptive_input) {
            // The mapped UAV is still bound even when the shader
            // takes the texture-only branch. Explicitly hand it
            // to the copy in this same command list.
            D3D12_RESOURCE_BARRIER to_copy{};
            to_copy.Transition = {s.read.Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                  D3D12_RESOURCE_STATE_COPY_DEST};
            cmd->ResourceBarrier(1, &to_copy);
        }
        auto from = location(s.compact.Get()), to = location(s.read.Get(), compact_w, compact_h, compact_pitch);
        if (patches_only_readback && camera && compact_w >= 160 && compact_h >= 288) {
            // Standalone Framewarp reads only the 160x288 multi-scale alpha patches (-71% readback bandwidth).
            const D3D12_BOX patch_box{0, 0, 0, 160u, 288u, 1};
            cmd->CopyTextureRegion(&to, 0, 0, 0, &from, &patch_box);
        } else if ((trim_proxy || resident_guide) && grid1_w > 0 && grid1_w < grid2_w && (!camera || grid1_w >= 160)) {
            // CPU unpack reads only valid pixels; skip right-edge padding beside grid 1.
            const D3D12_BOX first{0, 0, 0, grid1_w, grid1_h, 1};
            const D3D12_BOX second{0, grid1_h, 0, grid2_w, compact_h, 1};
            cmd->CopyTextureRegion(&to, 0, 0, 0, &from, &first);
            cmd->CopyTextureRegion(&to, 0, grid1_h, 0, &from, &second);
            if (trim_proxy && grid1_w == 320 && grid1_h == 192 && grid2_w == 384 && grid2_h == 224)
                skipped_proxy_bytes += uint64_t(compact_w - grid1_w) * grid1_h * 8;
        } else {
            cmd->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
        }
    }
    void set_foveation(const foveated::GpuWarp& w) {
        if (w == fovea_state) return;
        fovea_state = w;
        if (fovea_mapped) std::memcpy(fovea_mapped, &fovea_state, sizeof(fovea_state));
    }
    template <class Settings, class Pose>
    void dispatch_area_proxy(ID3D12GraphicsCommandList* cmd, UINT i, Settings params, Pose pose,
                             D3D12_RESOURCE_STATES final_compact_state) {
        auto& s = ring[i];
        cmd->SetComputeRootSignature(compute_root.Get());
        ID3D12DescriptorHeap* heaps[] = {srv.Get()};
        cmd->SetDescriptorHeaps(1, heaps);
        pose.cx = s.origin_x;
        pose.cy = s.origin_y;
        cmd->SetComputeRoot32BitConstants(0, 8, &params, 0);
        cmd->SetComputeRoot32BitConstants(1, 8, &pose, 0);
        auto gv = grid_view();
        if (foveate_area) gv.pad0 |= 2;
        if (adaptive_input) gv.pad1 = shared_input ? 1 : 0;
        s.slow_prime=prepare_motion && slow_prime;
        s.prime_motion=prepare_motion && (prime_motion || s.slow_prime);
        s.warm_motion=prepare_motion && recover_motion && slip && (s.prime_motion || slip->budget.recovering());
        if(slip && !witness && (!prepare_motion || (slip->budget.quiet>1 && !pack_graphics && !s.warm_motion))) gv.pad1=-1;
        cmd->SetComputeRoot32BitConstants(2, 8, &gv, 0);
        auto base_gpu = srv->GetGPUDescriptorHandleForHeapStart();
        auto t0 = base_gpu; t0.ptr += si * (15 * i);
        auto u0 = base_gpu; u0.ptr += si * (15 * slots + 2 * i);
        auto t5 = base_gpu; t5.ptr += si * (mid_srv_base + 2 * i);
        auto u2 = base_gpu; u2.ptr += si * (mid_srv_base + 2 * i + 1);
        cmd->SetComputeRootDescriptorTable(3, t0);
        cmd->SetComputeRootDescriptorTable(4, u0);
        cmd->SetComputeRootDescriptorTable(5, t5);
        cmd->SetComputeRootDescriptorTable(6, u2);
        cmd->SetComputeRootConstantBufferView(7u, fovea_cb->GetGPUVirtualAddress());
        auto tr = [&](ID3D12Resource* r, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
            D3D12_RESOURCE_BARRIER b{};
            b.Transition = {r, 0, before, after};
            cmd->ResourceBarrier(1, &b);
        };
        const UINT mw = (width + 3u) / 4u, mh = (height + 3u) / 4u;
        tr(s.mid.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        if (discard_targets) cmd->DiscardResource(s.mid.Get(), nullptr);
        cmd->SetPipelineState(mid_pso.Get());
        cmd->Dispatch((mw + 7u) / 8u, (mh + 7u) / 8u, 1);

        D3D12_RESOURCE_BARRIER mid_to_cmp[2]{
            tr_bar(s.mid.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
            tr_bar(s.compact.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
        };
        cmd->ResourceBarrier(2, mid_to_cmp);
        if (discard_targets) cmd->DiscardResource(s.compact.Get(), nullptr);
        cmd->SetPipelineState(compute_pso.Get());
        cmd->Dispatch((compact_w + 7u) / 8u, (compact_h + 7u) / 8u, 1);

        if (shared_input) {
            D3D12_RESOURCE_BARRIER fin[2]{
                tr_bar(s.mid.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON),
                tr_bar(s.compact.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, final_compact_state),
            };
            cmd->ResourceBarrier(2, fin);
        } else {
            D3D12_RESOURCE_BARRIER pre_copy[2]{
                tr_bar(s.mid.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON),
                tr_bar(s.compact.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE),
            };
            cmd->ResourceBarrier(2, pre_copy);
            copy_compact_to_read(cmd, s);
            tr(s.compact.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, final_compact_state);
        }
    }
    template <class Settings, class Pose>
    void compact_compute(UINT i, Settings params, Pose pose) {
        auto &s=ring[i];
        auto* cmd=s.compute_list.Get();
        check(s.compute_alloc->Reset(),"reset proxy allocator");
        check(cmd->Reset(s.compute_alloc.Get(), area_proxy ? mid_pso.Get() : compute_pso.Get()),"reset proxy");
        if (trace) trace->compute_mark(cmd,i,0);
        const bool run_step_on_compute = (work == Work::Full && inline_gpu_flow_step && flow_steps && flow_steps->ready());
        auto transition=[&](D3D12_RESOURCE_STATES before,D3D12_RESOURCE_STATES after) {
            D3D12_RESOURCE_BARRIER b{};
            b.Transition={s.compact.Get(),0,before,after};
            cmd->ResourceBarrier(1,&b);
        };
        if (area_proxy) {
            dispatch_area_proxy(cmd, i, params, pose,
                                run_step_on_compute ? D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE
                                                    : D3D12_RESOURCE_STATE_COMMON);
        } else {
            cmd->SetComputeRootSignature(compute_root.Get());
            ID3D12DescriptorHeap* heaps[]={srv.Get()};
            cmd->SetDescriptorHeaps(1,heaps);
            pose.cx=s.origin_x;
            pose.cy=s.origin_y;
            cmd->SetComputeRoot32BitConstants(0,8,&params,0);
            cmd->SetComputeRoot32BitConstants(1,8,&pose,0);
            auto gv=grid_view();
            if (foveate_area) gv.pad0 |= 2;
            // The adaptive buffer promotes from COMMON for the dispatch
            // and decays after ExecuteCommandLists. The CPU always waits
            // for the same proxy fence.
            if(adaptive_input) gv.pad1=shared_input ? 1 : 0;
            cmd->SetComputeRoot32BitConstants(2,8,&gv,0);
            auto table=srv->GetGPUDescriptorHandleForHeapStart();
            table.ptr+=si*15*i;
            cmd->SetComputeRootDescriptorTable(3,table);
            table=srv->GetGPUDescriptorHandleForHeapStart();
            table.ptr+=si*(15*slots+2*i);
            cmd->SetComputeRootDescriptorTable(4,table);
            cmd->SetComputeRootConstantBufferView(area_proxy ? 7u : 5u, fovea_cb->GetGPUVirtualAddress());
            transition(D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            if (discard_targets) cmd->DiscardResource(s.compact.Get(),nullptr);
            cmd->Dispatch((compact_w+7)/8,(compact_h+7)/8,1);
            if (shared_input) {
                transition(D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                           run_step_on_compute ? D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE
                                               : D3D12_RESOURCE_STATE_COMMON);
            } else {
                transition(D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_COPY_SOURCE);
                copy_compact_to_read(cmd, s);
                transition(D3D12_RESOURCE_STATE_COPY_SOURCE,
                           run_step_on_compute ? D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE
                                               : D3D12_RESOURCE_STATE_COMMON);
            }
        }
        if (run_step_on_compute) {
            // Run the 3-level SAD short-step directly on Node-1 async compute right after
            // compact_compute produces s.compact (hot in L2, 0 Node-0 graphics work, 0 extra
            // submits or fences; Direct already waits on proxy_done before render()).
            const auto rec = flow_steps->record(cmd, i, compact_g2_only ? 0u : grid1_h, /*cross_queue_out=*/true);
            if (rec.produced_step) ++inline_step_draws;
            s.step_count = flow_steps->recent_step_count();
            for (int k = 0; k < 4; ++k) s.step_slot[k] = flow_steps->recent_step_slot(k);
            transition(D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
        } else {
            s.step_count = 0;
        }
        if (trace) trace->compute_mark(cmd,i,1);
        check(cmd->Close(),"close proxy list");
        ID3D12CommandList* lists[]={cmd};
        if (trace) trace->submitting(i,false,true);
        compute->ExecuteCommandLists(1,lists);
        check(compute->Signal(proxy_done.Get(),serial),"retire compute");
        s.proxy=serial;
        // The presenter samples both textures only after compute. Retire even
        // a cancelled frame on the ordinary fence used by the WGC lease.
        if (join_at_draw && interop && !resolve_pso) {
            s.done=serial;
            s.deferred_join=true;
            return;
        }
        auto* consumer=final_queue();
        if(consumer!=compute.Get())
            check(consumer->Wait(proxy_done.Get(),serial),"join proxy");
        check(consumer->Signal(completed.Get(),serial),"retire joined proxy");
        s.done=serial;
    }
#ifdef HEXEN_ASYNC_VK
    void audit_surface(ID3D12GraphicsCommandList* cmd, const Slot& s, ID3D12Resource* back) {
        auto& a=audit;
        a.pitch=(width*8+255u)&~255u;
        const UINT size=a.pitch*height;
        if(fmt!=kGridFmt || size%512 || size>UINT_MAX/2)
            throw std::runtime_error("Unsupported Sync audit footprint");
        if(!a.readback) a.readback=buffer(2*size,false,&a.data);
        const UINT x=UINT(s.origin_x), y=UINT(s.origin_y);
        const D3D12_BOX crop{x,y,0,x+width,y+height,1};
        auto src=location(a.input),dst=location(a.readback.Get(),width,height,a.pitch);
        // Read-only promotion to SRV and COPY_SOURCE decays at Execute.
        cmd->CopyTextureRegion(&dst,0,0,0,&src,&crop);
        src=location(back);
        dst.PlacedFootprint.Offset=size;
        cmd->CopyTextureRegion(&dst,0,0,0,&src,nullptr);
        a.input=nullptr;
    }
#endif
    // Lab only. DXGI rejects swapchain UAVs on this adapter. Resolve
    // into one FP16 UAV. Only the owning direct queue touches the back buffer.
    template <class Settings, class Pose>
    void resolve_compute(UINT i,Settings params,Pose pose,bool accepted,bool refine,
                         const void* edits,const void* guides,ID3D12Resource* back,
                         uint64_t grid_version,int split_x,int split_mode) {
        auto& s=ring[i];
        if (!s.async_proxy || s.proxy!=serial || !split_proxy || schedule)
            throw std::runtime_error("Resolve needs current compute proxy");
        ++serial;
        auto* cmd=s.compute_list.Get();
        // Append to the proxy allocator. Reset only after the slot retires.
        check(cmd->Reset(s.compute_alloc.Get(),resolve_pso.Get()),"reset resolve");
        cmd->SetComputeRootSignature(compute_root.Get());
        ID3D12DescriptorHeap* heaps[]={srv.Get()};
        cmd->SetDescriptorHeaps(1,heaps);
        constexpr auto common=D3D12_RESOURCE_STATE_COMMON;
        constexpr auto dest=D3D12_RESOURCE_STATE_COPY_DEST;
        constexpr auto src=D3D12_RESOURCE_STATE_COPY_SOURCE;
        constexpr auto uav=D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        auto transition=[&](ID3D12Resource* t,D3D12_RESOURCE_STATES a,D3D12_RESOURCE_STATES b) {
            D3D12_RESOURCE_BARRIER bar{};
            bar.Transition={t,0,a,b};
            cmd->ResourceBarrier(1,&bar);
        };
        if (trace) trace->compute_mark(cmd,i,2);
        int used_pair=-1;
        if (accepted && grid_ring) {
            used_pair=prepare_pair(cmd,i,common,edits,guides,grid_version);
        } else if (accepted && (!grid_version || s.grid_version!=grid_version)) {
            auto upload=[&](ID3D12Resource* t,const void* data,UINT offset) {
                if(data!=s.write+offset) write_upload_grid(s.write+offset,data);
                transition(t,common,dest);
                auto a=location(s.upload.Get(),grid2_w,grid2_h,grid_pitch,offset),b=location(t);
                cmd->CopyTextureRegion(&b,0,0,0,&a,nullptr);
                transition(t,dest,common);
            };
            if (!linear_edit) {
                upload(s.edit.Get(),edits,0);
                ++grid_uploads;
            } else if(edits!=s.write) throw std::runtime_error("Invalid surface edit");
            if (!resident_guide) upload(s.guide.Get(),guides,grid_bytes);
            s.grid_version=grid_version;
        } else if (accepted) {
            ++grid_reuses;
        }
        pose.cx=s.origin_x;
        pose.cy=s.origin_y;
        auto gv=grid_view(split_x,split_mode);
        auto dispatch=[&](UINT action,UINT w,UINT h,UINT table,UINT output) {
            params.out_width=w;
            params.out_height=h;
            params.action=action;
            cmd->SetComputeRoot32BitConstants(0,8,&params,0);
            cmd->SetComputeRoot32BitConstants(1,8,&pose,0);
            cmd->SetComputeRoot32BitConstants(2,8,&gv,0);
            auto a=srv->GetGPUDescriptorHandleForHeapStart(),b=a;
            a.ptr+=si*(15*i+5*table);
            b.ptr+=si*output;
            cmd->SetComputeRootDescriptorTable(3,a);
            cmd->SetComputeRootDescriptorTable(4,b);
            cmd->SetComputeRootConstantBufferView(area_proxy ? 7u : 5u, fovea_cb->GetGPUVirtualAddress());
            cmd->Dispatch((w+7)/8,(h+7)/8,1);
        };
        if (refine) {
            if (flow_8x8) pose.regional |= 256;
            transition(s.flow.Get(),common,uav);
            dispatch(2,flow_w,flow_h,1,17*slots+i);
            transition(s.flow.Get(),uav,common);
            pose.regional|=4;
        }
#ifdef HEXEN_SCANOUT_LAB
        // The presentation manager owns three imported surfaces. Write into the
        // available one directly. The retirement fence also protects WGC reuse.
        if (resident_guide) {
            if (refine || !surface_output || back!=surface_output.Get() || trace)
                throw std::runtime_error("Invalid matched compute target");
            // One surface job at a time. The manager handoff joins the
            // prior writer before replacing this five-entry UAV table.
            const UINT out=18*slots;
            dev->CreateUnorderedAccessView(back,nullptr,nullptr,cpu(srv.Get(),out,si));
            transition(back,common,uav);
            dispatch(accepted?7:0,width,height,2,out);
#ifdef HEXEN_ASYNC_VK
            if(audit.input) {
                transition(back,uav,src);
                audit_surface(cmd,s,back);
                transition(back,src,common);
            } else
#endif
            transition(back,uav,common);
            check(cmd->Close(),"close surface compute");
            ID3D12CommandList* work[]={cmd};
            final_queue()->ExecuteCommandLists(1,work);
            check(final_queue()->Signal(completed.Get(),serial),"retire surface compute");
            s.done=serial;
            ++surface_dispatches;
            return;
        }
#endif
        transition(scratch.Get(),common,uav);
        dispatch(accepted?7:0,width,height,2,18*slots);
        transition(scratch.Get(),uav,src);
        if (trace) trace->compute_mark(cmd,i,3);
        check(cmd->Close(),"close resolve");
        ID3D12CommandList* lists[]={cmd};
        if (scratch_read) check(compute->Wait(completed.Get(),scratch_read),"reuse scratch");
        if (trace) trace->submitting(i,true,false);
        compute->ExecuteCommandLists(1,lists);
        check(compute->Signal(proxy_done.Get(),serial),"finish resolve");
        check(queue->Wait(proxy_done.Get(),serial),"join resolve");
        check(s.allocator->Reset(),"reset copy allocator");
        cmd=s.list.Get();
        check(cmd->Reset(s.allocator.Get(),nullptr),"reset copy");
        if (trace) trace->mark(cmd,i,2);
        transition(back,common,dest);
        cmd->CopyResource(back,scratch.Get());
        transition(scratch.Get(),src,common);
#ifdef HEXEN_DX12_REPLAY
        if (!snapshot) {
            const UINT out_bpp = (fmt == kGridFmt) ? 8u : 4u;
            stride=(width*out_bpp+255u)&~255u;
            snapshot=buffer(stride*height,false,&pixels);
        }
        transition(back,dest,src);
        auto a=location(back),b=location(snapshot.Get(),width,height,stride,0,fmt);
        cmd->CopyTextureRegion(&b,0,0,0,&a,nullptr);
        transition(back,src,common);
#else
        transition(back,dest,common);
#endif
        if (trace) {
            trace->mark(cmd,i,3);
            trace->resolve(cmd,i);
        }
        check(cmd->Close(),"close copy");
        if (trace) trace->submitting_copy(i);
        lists[0]=cmd;
        queue->ExecuteCommandLists(1,lists);
        scratch_read=serial;
        check(queue->Signal(completed.Get(),serial),"retire resolve");
        s.done=serial;
        if (used_pair>=0) pairs[used_pair].retired=std::max(pairs[used_pair].retired,serial);
    }
    bool motion_ready(const Slot& s) {
        // The async and direct timelines share serial numbers, not completion.
        // A completion event can refer to another frame entirely.
        if(!s.proxy) return false;
        const auto value=s.async_proxy ? proxy_done->GetCompletedValue() : retired();
        if(value==UINT64_MAX) throw std::runtime_error("DX12 motion device removed");
        return value>=s.proxy;
    }
    slipstream::Prediction read_motion(Slot& s,double stamp,slipstream::MotionAudit* audit=nullptr) {
        if(!motion_ready(s)) throw std::runtime_error("DX12 motion read before proxy retirement");
        auto& m=slip->motion;
        // The RGB pickup can materialize the exact same alpha bytes. Consume
        // the tag once, only after verifying this slot's own proxy fence.
        const bool have=camera && slip->unpacked_proxy==s.proxy;
        slip->unpacked_proxy=0;
        if(!have) for(int y=0;y<(camera?288:96);++y) {
            auto src=reinterpret_cast<const __fp16*>(s.mapped+size_t(y)*compact_pitch);
            for(int tile=0;tile<5;++tile) {
                auto dst=slip->guide_row(y,tile);
                auto patch=src+tile*32*4;
#ifdef __ARM_FEATURE_FP16_VECTOR_ARITHMETIC
                // Alpha is already rounded to a byte in the proxy pass.
                for(int x=0;x<32;x+=8)
                    vst1_u8(dst+x,vqmovn_u16(vcvtq_u16_f16(vld4q_f16(patch+x*4).val[3])));
#else
                for(int x=0;x<32;++x) dst[x]=uint8_t(patch[4*x+3]);
#endif
            }
        }
        return camera ? slip->field.advance(m,stamp,audit,camera_shadow) : m.advance(stamp);
    }
    bool can_hold() const {
        return camera && slip && hold_pso && hold_mask &&
            slip->prev_real_slot>=0 && slip->prev_real_slot!=int(slip->slot) &&
            ring[slip->prev_real_slot].proxy>0;
    }
    void fill(IDXGISwapChain1* chain,Slot& s,uint32_t motion,bool enable_hold=true) {
        const UINT i=UINT(slip->slot);
        if (!motion || i>=slots || &s!=ring+i || s.done!=serial || retired()<s.done)
            throw std::runtime_error("Invalid Slipstream lease");
        ComPtr<IDXGISwapChain3> swap;
        Resource back;
        check(chain->QueryInterface(IID_PPV_ARGS(&swap)),"fill chain");
        const UINT bb_idx = swap->GetCurrentBackBufferIndex();
        check(swap->GetBuffer(bb_idx,IID_PPV_ARGS(&back)),"fill buffer");
        auto rt=back_rtv(back.Get(), bb_idx);
        check(s.allocator->Reset(),"fill allocator");
        auto cmd=s.list.Get();
        check(cmd->Reset(s.allocator.Get(),camera?camera_pso.Get():output_pso.Get()),"fill list");
        ID3D12DescriptorHeap *heaps[]={srv.Get()};
        cmd->SetDescriptorHeaps(1,heaps);
        // All 15 regions agree exactly. One uniform branch replaces tile
        // lookups, four neighbor blends and four depth tests per pixel.
        if(camera && slip->field.uniform(motion)) motion|=0x10000u;
        else if(camera && motion<=0xffffu && slip->field.separate(motion)) motion|=0x20000u;
        const bool use_hold=enable_hold && can_hold();
        if(use_hold) motion|=0x80000u;
        slip->constants[2][7]=motion;
        auto& prev_s=ring[use_hold ? UINT(slip->prev_real_slot) : 0u];
        constexpr auto kBothRead=D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE|D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
#ifdef HEXEN_DX12_REPLAY
        if(fill_clock) cmd->EndQuery(fill_clock.Get(),D3D12_QUERY_TYPE_TIMESTAMP,0);
#endif
        if(use_hold) {
            D3D12_RESOURCE_BARRIER pre_hold[3]{
                tr_bar(hold_mask.Get(),D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
                tr_bar(s.compact.Get(),D3D12_RESOURCE_STATE_COMMON,kBothRead),
                tr_bar(prev_s.compact.Get(),D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
            };
            cmd->ResourceBarrier(3, pre_hold);
            cmd->SetComputeRootSignature(hold_root.Get());
            cmd->SetPipelineState(hold_pso.Get());
            for(UINT k=0;k<3;++k) cmd->SetComputeRoot32BitConstants(k,8,slip->constants[k],0);
            cmd->SetComputeRoot32BitConstants(3,16,slip->field.shifts.data(),0);
            auto hbase=srv->GetGPUDescriptorHandleForHeapStart();
            auto cur_h=hbase; cur_h.ptr+=si*(hold_srv_base+i);
            auto prv_h=hbase; prv_h.ptr+=si*(hold_srv_base+UINT(slip->prev_real_slot));
            auto out_h=hbase; out_h.ptr+=si*(hold_srv_base+slots);
            cmd->SetComputeRootDescriptorTable(4,cur_h);
            cmd->SetComputeRootDescriptorTable(5,prv_h);
            cmd->SetComputeRootDescriptorTable(6,out_h);
            cmd->Dispatch((grid2_w+7u)/8u,(grid2_h+7u)/8u,1);
            D3D12_RESOURCE_BARRIER pre_draw[2]{
                tr_bar(hold_mask.Get(),D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE),
                tr_bar(back.Get(),D3D12_RESOURCE_STATE_PRESENT,D3D12_RESOURCE_STATE_RENDER_TARGET),
            };
            cmd->ResourceBarrier(2, pre_draw);
            cmd->SetPipelineState(camera_pso.Get());
        } else {
            barrier(s,back.Get(),D3D12_RESOURCE_STATE_PRESENT,D3D12_RESOURCE_STATE_RENDER_TARGET);
        }
        cmd->SetGraphicsRootSignature(root.Get());
        cmd->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        D3D12_VIEWPORT vp{0,0,float(width),float(height),0,1};
        D3D12_RECT rect{0,0,LONG(width),LONG(height)};
        cmd->RSSetViewports(1,&vp);
        cmd->RSSetScissorRects(1,&rect);
        auto table=srv->GetGPUDescriptorHandleForHeapStart();
        table.ptr+=si*(15*i+10);
        for(UINT k=0;k<3;++k) cmd->SetGraphicsRoot32BitConstants(k,8,slip->constants[k],0);
        if(camera) {
            cmd->SetGraphicsRoot32BitConstants(4,16,slip->field.shifts.data(),0);
            auto hsrv=srv->GetGPUDescriptorHandleForHeapStart();
            hsrv.ptr+=si*(hold_srv_base+slots+1);
            cmd->SetGraphicsRootDescriptorTable(5,hsrv);
        }
        cmd->SetGraphicsRootDescriptorTable(3,table);
        cmd->SetGraphicsRootConstantBufferView(camera ? 6u : 4u, fovea_cb->GetGPUVirtualAddress());
        const bool in_rp = begin_discard_pass(s, rt);
        cmd->DrawInstanced(3,1,0,0);
        end_discard_pass(s, in_rp);
#ifdef HEXEN_DX12_REPLAY
        if(fill_clock) {
            cmd->EndQuery(fill_clock.Get(),D3D12_QUERY_TYPE_TIMESTAMP,1);
            cmd->ResolveQueryData(fill_clock.Get(),D3D12_QUERY_TYPE_TIMESTAMP,0,2,fill_times.Get(),0);
        }
        barrier(s,back.Get(),D3D12_RESOURCE_STATE_RENDER_TARGET,D3D12_RESOURCE_STATE_COPY_SOURCE);
        auto from=location(back.Get()),to=location(snapshot.Get(),width,height,stride,0,fmt);
        cmd->CopyTextureRegion(&to,0,0,0,&from,nullptr);
        if(use_hold) {
            D3D12_RESOURCE_BARRIER post[4]{
                tr_bar(back.Get(),D3D12_RESOURCE_STATE_COPY_SOURCE,D3D12_RESOURCE_STATE_PRESENT),
                tr_bar(hold_mask.Get(),D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_COMMON),
                tr_bar(s.compact.Get(),kBothRead,D3D12_RESOURCE_STATE_COMMON),
                tr_bar(prev_s.compact.Get(),D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_COMMON),
            };
            cmd->ResourceBarrier(4, post);
        } else {
            barrier(s,back.Get(),D3D12_RESOURCE_STATE_COPY_SOURCE,D3D12_RESOURCE_STATE_PRESENT);
        }
#else
        if(use_hold) {
            D3D12_RESOURCE_BARRIER post[4]{
                tr_bar(back.Get(),D3D12_RESOURCE_STATE_RENDER_TARGET,D3D12_RESOURCE_STATE_PRESENT),
                tr_bar(hold_mask.Get(),D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_COMMON),
                tr_bar(s.compact.Get(),kBothRead,D3D12_RESOURCE_STATE_COMMON),
                tr_bar(prev_s.compact.Get(),D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_COMMON),
            };
            cmd->ResourceBarrier(4, post);
        } else {
            barrier(s,back.Get(),D3D12_RESOURCE_STATE_RENDER_TARGET,D3D12_RESOURCE_STATE_PRESENT);
        }
#endif
        check(cmd->Close(),"close fill");
        ID3D12CommandList* lists[]={cmd};
        queue->ExecuteCommandLists(1,lists);
        check(queue->Signal(completed.Get(),++serial),"retire fill");
        s.done=serial;
        // The hold pass reads both compact textures. The next independent
        // compute submission must not overwrite either before this fence.
        if (use_hold) prev_s.done=serial;
        if (s.pair>=0) pairs[s.pair].retired=serial;
        slip->slot=-1;
    }
    template <class Settings, class Pose>
    void render(IDXGISwapChain1 *chain, Settings params, Pose pose, bool accepted, bool refine,
                const void *edits, const void *guides, bool proxy_only = false,
                ID3D12Resource* borrowed=nullptr, uint64_t grid_version=0,
                int split_x=0, int split_mode=0, EditGate* gate=nullptr,
                int explicit_slot = -1, uint64_t expected_proxy_serial = 0,
                ID3D12Resource* offscreen_rt = nullptr, int catchup_steps = 0) {
        const int slot_i = (explicit_slot >= 0) ? explicit_slot : pending;
        if (slot_i < 0 || slot_i >= int(slots))
            throw std::runtime_error("DX12 missing source");
        const bool blit=work==Work::Blit;
        if (work!=Work::Full && (!interop || split_proxy || proxy_only || accepted || refine ||
                                (blit && !borrowed)))
            throw std::runtime_error("Invalid direct passthrough");
        UINT i = UINT(slot_i);
        auto &s = ring[i];
        if (s.async_proxy && proxy_only) {
            compact_compute(i,params,pose);
            return;
        }
        if (compute && ((!split_proxy && (!pack_graphics || s.async_proxy)) || work!=Work::Full))
            throw std::runtime_error("Compute proxy needs a split frame");
        ComPtr<IDXGISwapChain3> swap;
        Resource back;
        D3D12_CPU_DESCRIPTOR_HANDLE back_rt_handle{};
        if (!proxy_only) {
            UINT back_cache_slot = 3u;
            if (offscreen_rt) {
                back = offscreen_rt;
            } else
#ifdef HEXEN_SCANOUT_LAB
            if(surface_output) back=surface_output;
            else
#endif
            {
                check(chain->QueryInterface(IID_PPV_ARGS(&swap)), "flip chain");
                back_cache_slot = swap->GetCurrentBackBufferIndex();
                check(swap->GetBuffer(back_cache_slot, IID_PPV_ARGS(&back)), "back buffer");
            }
            if (resolve_pso) {
                resolve_compute(i,params,pose,accepted,refine,edits,guides,back.Get(),grid_version,split_x,split_mode);
                if (explicit_slot < 0 || pending == explicit_slot) pending = -1;
                return;
            }
            if (!blit) back_rt_handle = back_rtv(back.Get(), back_cache_slot);
        }
        // A split frame appends a second command list to this allocator.
        // Reset the allocator only on first use of a fully retired slot.
        if (!split_proxy || proxy_only || s.async_proxy)
            check(s.allocator->Reset(), "reset allocator");
        auto *cmd = s.list.Get();
        check(cmd->Reset(s.allocator.Get(), blit ? nullptr : pso.Get()), "reset list");
        if (draw_timers && !proxy_only) draw_timers->mark_begin(cmd, i);
        if (!blit) {
            cmd->SetGraphicsRootSignature(root.Get());
            ID3D12DescriptorHeap *heaps[] = {srv.Get()};
            cmd->SetDescriptorHeaps(1, heaps);
            cmd->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        }
        auto gv = grid_view(split_x, split_mode);
        auto draw = [&](UINT pass, int w, int h, int action, Pose a) {
            // Original crops are already rebased. Direct t0 is the full
            // capture surface, including the non-client window border.
            a.cx=s.origin_x;
            a.cy=s.origin_y;
            params.out_width = w;
            params.out_height = h;
            params.action = action;
            if (slip && pass==2) {
                static_assert(sizeof(params)==32 && sizeof(a)==32);
                std::memcpy(slip->constants[0],&params,32);
                std::memcpy(slip->constants[1],&a,32);
                std::memcpy(slip->constants[2],&gv,32);
                if (work==Work::Full) {
                    slip->prev_real_slot = (slip->last_real_slot>=0 && slip->last_real_slot!=int(i))
                        ? slip->last_real_slot : -1;
                    slip->last_real_slot = int(i);
                }
                slip->slot=int(i);
            }
            D3D12_VIEWPORT vp{0, 0, float(w), float(h), 0, 1};
            D3D12_RECT rect{0, 0, w, h};
            cmd->RSSetViewports(1, &vp);
            cmd->RSSetScissorRects(1, &rect);
            auto rt_h = (pass == 2u) ? back_rt_handle : target(3 * i + pass);
            auto table = srv->GetGPUDescriptorHandleForHeapStart();
            table.ptr += si * (15 * i + 5 * pass);
            cmd->SetGraphicsRoot32BitConstants(0, 8, &params, 0);
            cmd->SetGraphicsRoot32BitConstants(1, 8, &a, 0);
            cmd->SetGraphicsRoot32BitConstants(2, 8, &gv, 0);
            if(camera) {
                constexpr UINT zero[16]{};
                cmd->SetGraphicsRoot32BitConstants(4,16,zero,0);
                auto hsrv=srv->GetGPUDescriptorHandleForHeapStart();
                hsrv.ptr+=si*(hold_srv_base+slots+1);
                cmd->SetGraphicsRootDescriptorTable(5,hsrv);
            }
            cmd->SetGraphicsRootDescriptorTable(3, table);
            cmd->SetGraphicsRootConstantBufferView(camera ? 6u : 4u, fovea_cb->GetGPUVirtualAddress());
            const bool in_rp = begin_discard_pass(s, rt_h);
            cmd->DrawInstanced(3, 1, 0, 0);
            end_discard_pass(s, in_rp);
        };
        constexpr auto read = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        constexpr auto rt = D3D12_RESOURCE_STATE_RENDER_TARGET;
        constexpr auto copy = D3D12_RESOURCE_STATE_COPY_SOURCE;
        constexpr auto present = D3D12_RESOURCE_STATE_PRESENT;
        int used_pair=-1;
        bool direct_area_read = false;
        auto execute = [&] {
            if (direct_area_read) {
                const auto cmp_read = (inline_gpu_flow_step || flow_pso)
                    ? D3D12_RESOURCE_STATES(D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | read)
                    : read;
                D3D12_RESOURCE_BARRIER db[2]{
                    tr_bar(s.compact.Get(), cmp_read, D3D12_RESOURCE_STATE_COMMON),
                    tr_bar(s.current_input ? s.current_input : s.compact.Get(), read, D3D12_RESOURCE_STATE_COMMON),
                };
                cmd->ResourceBarrier(s.current_input ? 2u : 1u, db);
            }
            check(cmd->Close(), "close");
            ID3D12CommandList *lists[] = {cmd};
            if (gate) {
                if (gate->slot!=&s || !gate->fence || !gate->ticket || gate->ticket+1!=serial ||
                    !resident_guide || !accepted || proxy_only || edits!=s.write)
                    throw std::runtime_error("Invalid matched draw reservation");
                check(queue->Wait(gate->fence,gate->ticket),"wait for matched edit");
            }
            // No other submission may use this lease between the split
            // passes. The draw's own fence retires both lists.
            if(s.deferred_join) check(join_input(s,false),"join input at draw");
            if (trace) trace->submitting(i,split_proxy && !proxy_only,proxy_only);
            const double draw_submit_ms = (draw_timers && !proxy_only) ? Dx12QueueTrace::clock_ms() : 0.0;
            queue->ExecuteCommandLists(1, lists);
            check(queue->Signal(completed.Get(), serial), "retire");
            if (draw_timers && !proxy_only) draw_timers->on_submit(*this, i, serial, draw_submit_ms);
            s.done = serial;
            if (used_pair>=0) pairs[used_pair].retired=std::max(pairs[used_pair].retired,serial);
            s.current_input = nullptr;
        };
        if (blit || work==Work::Draw) {
            if (trace) { trace->mark(cmd,i,0); trace->mark(cmd,i,1); }
            s.proxy=0;
        } else if (!split_proxy || proxy_only) {
            if (trace) trace->mark(cmd,i,0);
            if (area_proxy) {
                const auto cmp_dst = proxy_only
                    ? D3D12_RESOURCE_STATE_COMMON
                    : ((inline_gpu_flow_step || flow_pso)
                        ? D3D12_RESOURCE_STATES(D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | read)
                        : read);
                dispatch_area_proxy(cmd, i, params, pose, cmp_dst);
                if (!proxy_only) {
                    direct_area_read = true;
                    if (s.current_input)
                        barrier(s, s.current_input, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, read);
                    cmd->SetGraphicsRootSignature(root.Get());
                    cmd->SetPipelineState(pso.Get());
                    cmd->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                }
            } else {
                // The simultaneous-access input promotes to SRV and decays at Execute.
                // The dual-use texture returns to COMMON on either queue. The
                // following list's implicit read promotion decays at Execute.
                const auto initial=selection ? D3D12_RESOURCE_STATE_COMMON : read;
                barrier(s, s.compact.Get(), initial, rt);
                if (discard_targets) cmd->DiscardResource(s.compact.Get(), nullptr);
                draw(0, compact_w, compact_h, 1, Pose{});
                barrier(s, s.compact.Get(), rt, copy);
                if (uma_proxy) barrier(s, s.read.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST);
                auto src = location(s.compact.Get()), dst = location(s.read.Get(), compact_w, compact_h, compact_pitch);
                cmd->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
                if (uma_proxy) barrier(s, s.read.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                barrier(s, s.compact.Get(), copy, initial);
            }
            if (trace) trace->mark(cmd,i,1);
            s.proxy = serial;
            if (proxy_only) {
                // Retire the proxy even when the presentation never happens.
                execute();
                return;
            }
        } else {
            const uint64_t want_proxy = expected_proxy_serial ? expected_proxy_serial : serial;
            if (s.proxy != want_proxy)
                throw std::runtime_error("DX12 stale proxy");
            ++serial;
        }
        if (trace) trace->mark(cmd,i,2);
        if (accepted && grid_ring) {
            used_pair=prepare_pair(cmd,i,read,edits,guides,grid_version);
        } else if (accepted && (!grid_version || s.grid_version != grid_version)) {
            const bool up_edit = !linear_edit;
            const bool up_guide = !resident_guide;
            if (linear_edit && edits!=s.write) throw std::runtime_error("Unexpected matched edit address");
            if (up_edit && edits != s.write) write_upload_grid(s.write, edits);
            if (up_guide && guides != s.write + grid_bytes) write_upload_grid(s.write + grid_bytes, guides);
            D3D12_RESOURCE_BARRIER pre[2]{};
            D3D12_RESOURCE_BARRIER post[2]{};
            UINT nb = 0;
            if (up_edit) {
                pre[nb] = tr_bar(s.edit.Get(), read, D3D12_RESOURCE_STATE_COPY_DEST);
                post[nb] = tr_bar(s.edit.Get(), D3D12_RESOURCE_STATE_COPY_DEST, read);
                ++nb;
            }
            if (up_guide) {
                pre[nb] = tr_bar(s.guide.Get(), read, D3D12_RESOURCE_STATE_COPY_DEST);
                post[nb] = tr_bar(s.guide.Get(), D3D12_RESOURCE_STATE_COPY_DEST, read);
                ++nb;
            }
            if (nb > 0) {
                cmd->ResourceBarrier(nb, pre);
                if (up_edit) {
                    auto a = location(s.upload.Get(), grid2_w, grid2_h, grid_pitch, 0), b = location(s.edit.Get());
                    cmd->CopyTextureRegion(&b, 0, 0, 0, &a, nullptr);
                }
                if (up_guide) {
                    auto a = location(s.upload.Get(), grid2_w, grid2_h, grid_pitch, grid_bytes), b = location(s.guide.Get());
                    cmd->CopyTextureRegion(&b, 0, 0, 0, &a, nullptr);
                }
                cmd->ResourceBarrier(nb, post);
            }
            s.grid_version = grid_version;
            if (up_edit) ++grid_uploads;
        } else if (accepted) {
            ++grid_reuses;
        }
        const auto outputState=blit ? D3D12_RESOURCE_STATE_COPY_DEST : rt;
        // When an async compute queue exists, short-step already ran on Node-1 inside
        // compact_compute() (zero Node-0 graphics overhead!). Only fall back to inline
        // Direct execution when no compute queue exists.
        if (!blit && work == Work::Full && inline_gpu_flow_step && flow_steps && flow_steps->ready()) {
            if (!compute) {
                if (draw_timers) draw_timers->mark_step_begin(cmd, i);
                const auto rec = flow_steps->record(cmd, i, compact_g2_only ? 0u : grid1_h, /*cross_queue_out=*/false);
                if (draw_timers) draw_timers->mark_step_end(cmd, i);
                if (rec.produced_step) ++inline_step_draws;
                s.step_count = flow_steps->recent_step_count();
                for (int k = 0; k < 4; ++k) s.step_slot[k] = flow_steps->recent_step_slot(k);
                ID3D12DescriptorHeap* heaps[] = {srv.Get()};
                cmd->SetDescriptorHeaps(1, heaps);
                if (!refine || !flow_pso) {
                    cmd->SetGraphicsRootSignature(root.Get());
                    cmd->SetPipelineState(output_pso.Get());
                    cmd->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                }
            } else if (!s.async_proxy) {
                // Graphics-lane frame (e.g. startup baseline window before Compute lane):
                // reset compute-owned step history without touching its internal textures on Direct.
                s.step_count = 0;
                if (flow_steps->recent_step_count() > 0) flow_steps->reset_history();
            }
        } else {
            s.step_count = 0;
        }
        bool cs_flow_ran = false;
        const bool want_flow_rb = eval_flow_readback && pending_flow_readback_seq != 0u && s.flow_readback != nullptr;
        if (refine && flow_pso) {
            // Compute flow directly on Direct queue: avoids a full TBDR render pass + ROP resolve!
            barrier(s, s.flow.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            const bool use_catchup = inline_gpu_flow_step && flow_catchup_pso && flow_steps &&
                                     flow_steps->ready() && catchup_steps > 0 && s.step_count > 0;
            auto fp = params;
            auto fa = pose;
            fa.cx = s.origin_x; fa.cy = s.origin_y;
            if (flow_8x8) fa.regional |= 256;
            fp.out_width = int(flow_w); fp.out_height = int(flow_h); fp.action = 2;
            auto gv_flow = gv;
            auto base_gpu = srv->GetGPUDescriptorHandleForHeapStart();
            auto srv_h = base_gpu; srv_h.ptr += si * (15u * i + 5u);
            auto uav_h = base_gpu; uav_h.ptr += si * (flow_uav_base + i);
            if (use_catchup) {
                // r40 Step 2: suppress step-guided mode when the chain is incomplete (>4 steps or short history).
                const bool chain_complete = (catchup_steps >= 1 && catchup_steps <= 4 && s.step_count >= catchup_steps);
                if (flow_step_guided && chain_complete) gv_flow.pad0 |= 4;
                gv_flow.pad1 = std::min(catchup_steps, std::min(4, s.step_count));
                cmd->SetComputeRootSignature(flow_catchup_root.Get());
                cmd->SetPipelineState(flow_catchup_pso.Get());
                cmd->SetComputeRoot32BitConstants(0, 8, &fp, 0);
                cmd->SetComputeRoot32BitConstants(1, 8, &fa, 0);
                cmd->SetComputeRoot32BitConstants(2, 8, &gv_flow, 0);
                cmd->SetComputeRootDescriptorTable(3, srv_h);
                cmd->SetComputeRootDescriptorTable(4, uav_h);
                for (UINT k = 0; k < 4u; ++k) {
                    cmd->SetComputeRootShaderResourceView(5u + k, flow_steps->tile_buffer(s.step_slot[k])->GetGPUVirtualAddress());
                }
            } else {
                cmd->SetComputeRootSignature(compute_root.Get());
                cmd->SetPipelineState(flow_pso.Get());
                cmd->SetComputeRoot32BitConstants(0, 8, &fp, 0);
                cmd->SetComputeRoot32BitConstants(1, 8, &fa, 0);
                cmd->SetComputeRoot32BitConstants(2, 8, &gv_flow, 0);
                cmd->SetComputeRootDescriptorTable(3, srv_h);
                cmd->SetComputeRootDescriptorTable(4, uav_h);
                cmd->SetComputeRootConstantBufferView(area_proxy ? 7u : 5u, fovea_cb->GetGPUVirtualAddress());
            }
            if (draw_timers) draw_timers->mark_flow_begin(cmd, i);
            cmd->Dispatch((flow_w + 7u) / 8u, (flow_h + 7u) / 8u, 1);
            if (draw_timers) draw_timers->mark_flow_end(cmd, i);
            if (want_flow_rb) {
                barrier(s, s.flow.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, copy);
                auto fsrc = location(s.flow.Get());
                auto fdst = location(s.flow_readback.Get(), flow_w, flow_h, flow_readback_pitch, 0, kGridFmt);
                cmd->CopyTextureRegion(&fdst, 0, 0, 0, &fsrc, nullptr);
                D3D12_RESOURCE_BARRIER fb[2]{
                    tr_bar(s.flow.Get(), copy, read),
                    tr_bar(back.Get(), present, outputState),
                };
                cmd->ResourceBarrier(2, fb);
                s.flow_readback_seq = pending_flow_readback_seq;
                s.has_flow_readback = true;
                s.flow_readback_ran = true;
                pending_flow_readback_seq = 0u;
            } else {
                D3D12_RESOURCE_BARRIER fb[2]{
                    tr_bar(s.flow.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, read),
                    tr_bar(back.Get(), present, outputState),
                };
                cmd->ResourceBarrier(2, fb);
            }
            cmd->SetGraphicsRootSignature(root.Get());
            cmd->SetPipelineState(output_pso.Get());
            cmd->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            pose.regional |= flow_8x8 ? (4 | 256) : 4;
            cs_flow_ran = true;
        } else if (refine) {
            if (flow_8x8) pose.regional |= 256;
            barrier(s, s.flow.Get(), read, rt);
            if (discard_targets && !(use_render_pass && s.list4)) cmd->DiscardResource(s.flow.Get(), nullptr);
            if (draw_timers) draw_timers->mark_flow_begin(cmd, i);
            draw(1, flow_w, flow_h, 2, pose);
            if (draw_timers) draw_timers->mark_flow_end(cmd, i);
            if (want_flow_rb) {
                barrier(s, s.flow.Get(), rt, copy);
                auto fsrc = location(s.flow.Get());
                auto fdst = location(s.flow_readback.Get(), flow_w, flow_h, flow_readback_pitch, 0, kGridFmt);
                cmd->CopyTextureRegion(&fdst, 0, 0, 0, &fsrc, nullptr);
                D3D12_RESOURCE_BARRIER fb[2]{
                    tr_bar(s.flow.Get(), copy, read),
                    tr_bar(back.Get(), present, outputState),
                };
                cmd->ResourceBarrier(2, fb);
                s.flow_readback_seq = pending_flow_readback_seq;
                s.has_flow_readback = true;
                s.flow_readback_ran = true;
                pending_flow_readback_seq = 0u;
            } else {
                D3D12_RESOURCE_BARRIER fb[2]{
                    tr_bar(s.flow.Get(), rt, read),
                    tr_bar(back.Get(), present, outputState),
                };
                cmd->ResourceBarrier(2, fb);
            }
            pose.regional |= 4;
        } else {
            if (eval_flow_readback && pending_flow_readback_seq != 0u) {
                s.flow_readback_seq = pending_flow_readback_seq;
                s.has_flow_readback = true;
                s.flow_readback_ran = false;
                pending_flow_readback_seq = 0u;
            }
            barrier(s, back.Get(), present, outputState);
        }
        if (blit) {
            // COMMON promotes to COPY_SOURCE and decays at Execute. The
            // opaque chain ignores alpha. Keep the exact WGC client crop.
            const UINT x=UINT(s.origin_x),y=UINT(s.origin_y);
            const D3D12_BOX box{x,y,0,x+width,y+height,1};
            auto dst=location(back.Get()),src=location(borrowed);
            cmd->CopyTextureRegion(&dst,0,0,0,&src,&box);
        } else {
            if (!cs_flow_ran && output_pso.Get() != pso.Get()) cmd->SetPipelineState(output_pso.Get());
            int outputAction = accepted ? 7 : 0;
#ifdef HEXEN_DX12_REPLAY
            if (pose.regional == -1)
                outputAction = 9;
            if (pose.regional == -2)
                outputAction = 10;
#endif
            if (outputAction==7 && final_pso) {
                if (!adaptive_final || use_final) {
                    cmd->SetPipelineState(final_pso.Get());
                    if (final_stats) ++final_stats->specialized;
                } else if (final_stats) ++final_stats->standard;
            }
            if (discard_targets && !(use_render_pass && s.list4)) cmd->DiscardResource(back.Get(), nullptr);
#ifdef HEXEN_DX12_REPLAY
            if(time_real) cmd->EndQuery(fill_clock.Get(),D3D12_QUERY_TYPE_TIMESTAMP,0);
#endif
            if (draw_timers) draw_timers->mark_recon_begin(cmd, i);
            draw(2, width, height, outputAction, pose);
            if (draw_timers) draw_timers->mark_recon_end(cmd, i);
#ifdef HEXEN_DX12_REPLAY
            if(time_real) {
                cmd->EndQuery(fill_clock.Get(),D3D12_QUERY_TYPE_TIMESTAMP,1);
                cmd->ResolveQueryData(fill_clock.Get(),D3D12_QUERY_TYPE_TIMESTAMP,0,2,fill_times.Get(),0);
            }
#endif
        }
#ifdef HEXEN_DX12_REPLAY
        if (!snapshot) {
            const UINT out_bpp = (fmt == kGridFmt) ? 8u : 4u;
            stride = (width * out_bpp + 255u) & ~255u;
            snapshot = buffer(stride * height, false, &pixels);
        }
        barrier(s, back.Get(), outputState, copy);
        auto a = location(back.Get()), b = location(snapshot.Get(), width, height, stride, 0, fmt);
        cmd->CopyTextureRegion(&b, 0, 0, 0, &a, nullptr);
        if (cs_flow_ran) {
            D3D12_RESOURCE_BARRIER pb[2]{
                tr_bar(back.Get(), copy, present),
                tr_bar(s.flow.Get(), read, D3D12_RESOURCE_STATE_COMMON),
            };
            cmd->ResourceBarrier(2, pb);
        } else {
            barrier(s, back.Get(), copy, present);
        }
#else
#ifdef HEXEN_ASYNC_VK
        if(audit.input) {
            barrier(s,back.Get(),outputState,copy);
            audit_surface(cmd,s,back.Get());
            if (cs_flow_ran) {
                D3D12_RESOURCE_BARRIER pb[2]{
                    tr_bar(back.Get(), copy, present),
                    tr_bar(s.flow.Get(), read, D3D12_RESOURCE_STATE_COMMON),
                };
                cmd->ResourceBarrier(2, pb);
            } else {
                barrier(s,back.Get(),copy,present);
            }
        } else
#endif
        if (cs_flow_ran) {
            D3D12_RESOURCE_BARRIER pb[2]{
                tr_bar(back.Get(), outputState, present),
                tr_bar(s.flow.Get(), read, D3D12_RESOURCE_STATE_COMMON),
            };
            cmd->ResourceBarrier(2, pb);
        } else {
            barrier(s, back.Get(), outputState, present);
        }
#endif
        if (draw_timers) draw_timers->mark_end(cmd, i);
        if (trace) {
            trace->mark(cmd,i,3);
            trace->resolve(cmd,i);
        }
        if (schedule) schedule->stamp(*this,cmd,i);
        execute();
        if (explicit_slot < 0 || pending == explicit_slot) pending = -1;
    }
};
