#pragma once

#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <wrl/client.h>
#include <algorithm>
#include <atomic>
#include <memory>
#include <thread>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <utility>
#include <vector>

namespace hexen {

// Benchmark-only motion evidence. Reuse the two existing BGR signatures
// (one sample every eight pixels). No pixels or input events are recorded.
struct PanAudit {
    struct Bin { unsigned samples=0, left=0, right=0; };
    std::vector<Bin> seconds;
    static int direction(const uint8_t* prev,const uint8_t* cur,int w,int h) {
        if (!prev || !cur || w<96 || h<32) return 0;
        int votes=0;
        for (int band=0;band<4;++band) {
            int cost[65]={};
            for (int j=0;j<4;++j) {
                const int y=h*(4+band*6+j)/32;
                for (int i=0;i<24;++i) {
                    const int x=32+(w-64)*(2*i+1)/48;
                    const int p=3*(y*w+x)+1;
                    for (int k=-32;k<=32;++k)
                        cost[32+k]+=std::abs(int(cur[p])-int(prev[p+3*k]));
                }
            }
            const int best=int(std::min_element(cost,cost+65)-cost);
            // Ignore weak texture, tiny improvements, and localized movement.
            if (cost[32]>=96*4 && cost[best]*5<cost[32]*4)
                votes+=best<32 ? -1 : 1;
        }
        return votes>=3 ? -1 : votes<=-3 ? 1 : 0;
    }
    void observe(size_t second,int sign) {
        if (second>=3600) return;
        if (seconds.size()<=second) seconds.resize(second+1);
        auto& b=seconds[second];
        ++b.samples;
        b.left+=sign<0;
        b.right+=sign>0;
    }
};

// A deadline is the common clock origin, including for withheld redraws.
// A correction for the retained capture is never the successor of interest.
// End the observation at the next intervention or session boundary. Missing
// values stay -1 so a second intervention cannot be credited to the first.
struct RedrawStudy {
    struct Trial {
        bool draw;
        double gap, pending, redraw=-1, map=-1, present=-1, correction=-1, age=-1;
    };
    std::vector<Trial> trials;
    double start=0, retained=0;
    uint32_t seed=0;
    bool next=false;
    bool released=false;
    bool release_once(double now) {
        if (!start || released || trials.back().redraw<0 || now-start>100.) return false;
        released=true;
        return true;
    }
    bool begin(double now, double last, double copy, double source, bool probe) {
        if (trials.size()>=90000) { start=0; return true; }
        bool draw=true;
        if (probe) {
            // Randomize the order within pairs to balance changing scene load.
            if (!(trials.size()&1)) {
                if (!seed) seed=uint32_t(GetTickCount64()) | 1u;
                seed^=seed<<13; seed^=seed>>17; seed^=seed<<5;
                next=(seed&1)!=0;
            }
            draw=next;
            next=!next;
        }
        start=now;
        released=false;
        retained=source;
        trials.push_back({draw,now-last,now-copy});
        return draw;
    }
    void mapped(double now,double source) {
        if (start && source>retained && trials.back().map<0) trials.back().map=now-start;
    }
    void published(double now,double image,double correction,bool accepted,bool redraw) {
        if (!start) return;
        auto& t=trials.back();
        if (redraw && image==retained && t.draw) t.redraw=now-start;
        if (image>retained && t.present<0) t.present=now-start;
        if (accepted && correction>retained) {
            t.correction=now-start;
            t.age=now-correction;
            start=0;
        }
    }
};

struct ReadbackPolicy {
    int depth=0, queue=0, delay=-1;
    bool refresh=false, budget=false, stall=false;

    // Only the two-slot Async stall path can overlap backpressure with capture.
    // An explicit zero keeps the serial admission used by benchmark controls.
    int early_wait_ms(int configured=-1) const {
        if (!stall || depth!=-1 || queue!=2) return 0;
        return configured<0 ? 2 : configured;
    }

    ReadbackPolicy effective(bool enable) const {
        if (!enable) return {depth,queue,std::max(0,delay),refresh,budget,false};
        return {depth ? depth : -1, queue ? queue : 2, delay>=0 ? delay : 36, true, true, true};
    }
};

struct QueueSample {
    double start_ms=0;
    DWORD thread_id=0;
    bool surface=false;
    double submit=0, queued=0, touched=0, completed=0, mapped=0;
    double callback_age=-1, source_offset=0;
    double before_acquire=-1, acquire_lead=-1;
    double prior_present=-1, prior_to_capture=-1;
    double prior_upload=-1;
    double prior_cpu=-1, cpu_to_upload=-1;
};

struct ReadbackStats {
    struct Marker {
        double begin_ms, end_ms, mapped_ms;
        UINT64 first, last, hz;
        DWORD thread, luid_low;
        LONG luid_high;
    };
    std::vector<Marker> markers;
    struct Completion {
        double mapped_s, arrival_to_map, submit, signal, map, soc, npu, qnn, power_age;
        int thermal, ac;
    };
    std::vector<Completion> completions;
    uint64_t power_deferrals=0;
    uint64_t handoffs=0, handoffs_held=0;
    uint64_t redraws_deferred=0;
    std::vector<QueueSample> trace;
    unsigned trace_failures=0;
    uint64_t submitted=0, consumed=0, superseded=0, invalidated=0, busy=0, fallback=0;
    unsigned peak=0;
    uint64_t backoffs=0, limited=0;
    uint64_t spare_releases=0;
    uint64_t full_copies=0, timing_missed=0, refreshes=0;
    uint64_t refresh_backoffs=0;
    uint64_t deferred_admissions=0;
    uint64_t window_refreshes=0;
    uint64_t cooldown_wakes=0;
    struct Redraw {
        double end_s, copy_age, work, admission, cooldown;
        bool signalled;
        double to_map=-1, next_admission=-1;
    };
    std::vector<Redraw> redraw_trace;
    uint64_t shifted_timers=0;
    uint64_t gate_waits=0, gate_expired=0, gate_failures=0, gate_issued=0;
    uint64_t gate_backoffs=0, gate_skipped=0;
    uint64_t gate_clipped=0, gate_bypassed=0, gate_bursts=0, gate_spikes=0;
    uint64_t risk_entries=0, risk_frames=0, late_redraws=0;
    uint64_t load_samples=0, load_moderate=0, load_heavy=0, load_entries=0, load_exits=0;
    uint64_t heavy_extensions=0, heavy_completions=0;
    struct LoadSample { double elapsed, request, wait; int state; };
    std::vector<LoadSample> load_trace;
    uint64_t proxy_reuses=0, proxy_checks=0, proxy_mismatches=0;
    uint64_t adaptive_stall_evals=0, adaptive_stall_extensions=0, adaptive_vblank_snaps=0;
    std::vector<double> gpu_ms, refresh_compose_ms, refresh_upload_ms, adaptive_stall_delays;
};

// Diagnostic only, with exactly one staging slot. Submit every marker and
// the real copy before waiting, and release WGC before observing any event.
// Host wake times bound completion from above, not GPU execution time.
class ReadbackTrace {
    using Texture=Microsoft::WRL::ComPtr<ID3D11Texture2D>;
    Texture local, first, second;
    DXGI_FORMAT format=DXGI_FORMAT_UNKNOWN;
    HANDLE markers[2]{};
    HANDLE before=nullptr;
    HANDLE prior=nullptr;
    HANDLE before_upload=nullptr;
    HANDLE before_cpu=nullptr;
    double cpu_start=-1, cpu_interval=-1;
    bool upload_pending=false;
    double prior_start=-1;
    double before_start=-1;
    double start=0;
    QueueSample sample{};
    bool ensure(ID3D11Device* device, DXGI_FORMAT fmt) {
        if (format==fmt) return true;
        D3D11_TEXTURE2D_DESC d{};
        d.Width=d.Height=d.MipLevels=d.ArraySize=d.SampleDesc.Count=1;
        d.Format=fmt;
        const uint64_t zero=0;
        D3D11_SUBRESOURCE_DATA initial{&zero,8,0};
        if (FAILED(device->CreateTexture2D(&d,&initial,local.ReleaseAndGetAddressOf()))) return false;
        d.Usage=D3D11_USAGE_STAGING;
        d.CPUAccessFlags=D3D11_CPU_ACCESS_READ;
        if (FAILED(device->CreateTexture2D(&d,nullptr,first.ReleaseAndGetAddressOf())) ||
            FAILED(device->CreateTexture2D(&d,nullptr,second.ReleaseAndGetAddressOf()))) return false;
        format=fmt;
        return true;
    }
public:
    using Clock=double(*)();
    Clock clock=nullptr;
    ReadbackTrace()=default;
    ReadbackTrace(const ReadbackTrace&)=delete;
    ReadbackTrace& operator=(const ReadbackTrace&)=delete;
    ~ReadbackTrace() {
        for (auto h:markers) if (h) CloseHandle(h);
        if (before) CloseHandle(before);
        if (prior) CloseHandle(prior);
        if (before_upload) CloseHandle(before_upload);
        if (before_cpu) CloseHandle(before_cpu);
    }
    bool mark_cpu(ID3D11DeviceContext* ctx,IDXGIDevice2* queue) {
        cpu_start=cpu_interval=-1;
        if (!local) return true;
        if (!before_cpu) before_cpu=CreateEventW(nullptr,TRUE,TRUE,nullptr);
        if (!before_cpu) return false;
        if (WaitForSingleObject(before_cpu,0)!=WAIT_OBJECT_0) return true;
        if (!ResetEvent(before_cpu)) return false;
        cpu_start=clock();
        ctx->CopySubresourceRegion(first.Get(),0,0,0,0,local.Get(),0,nullptr);
        return SUCCEEDED(queue->EnqueueSetEvent(before_cpu));
    }
    bool mark_upload(ID3D11DeviceContext* ctx,IDXGIDevice2* queue) {
        upload_pending=false;
        if (!local) return true;
        if (!before_upload) before_upload=CreateEventW(nullptr,TRUE,TRUE,nullptr);
        if (!before_upload) return false;
        if (WaitForSingleObject(before_upload,0)!=WAIT_OBJECT_0) return true;
        if (!ResetEvent(before_upload)) return false;
        if (cpu_start>=0) cpu_interval=clock()-cpu_start;
        ctx->CopySubresourceRegion(first.Get(),0,0,0,0,local.Get(),0,nullptr);
        upload_pending=true;
        return SUCCEEDED(queue->EnqueueSetEvent(before_upload));
    }
    // A local copy behind Present marks the end of previously submitted
    // work. Sample the outstanding part when the next capture arrives.
    bool after_present(ID3D11DeviceContext* ctx,IDXGIDevice2* queue) {
        if (!local) return true;
        if (!prior) prior=CreateEventW(nullptr,TRUE,TRUE,nullptr);
        if (!prior) return false;
        if (WaitForSingleObject(prior,0)!=WAIT_OBJECT_0) {
            prior_start=-1;
            return true;
        }
        if (!ResetEvent(prior)) return false;
        prior_start=clock();
        ctx->CopySubresourceRegion(first.Get(),0,0,0,0,local.Get(),0,nullptr);
        return SUCCEEDED(queue->EnqueueSetEvent(prior));
    }
    bool pre_acquire(ID3D11DeviceContext* ctx, IDXGIDevice2* queue) {
        before_start=-1;
        if (!local) return true; // first capture establishes the format
        if (!before) before=CreateEventW(nullptr,TRUE,TRUE,nullptr);
        if (!before) return false;
        // A spurious callback can leave a previous probe outstanding.
        if (WaitForSingleObject(before,0)!=WAIT_OBJECT_0) return true;
        if (!ResetEvent(before)) return false;
        before_start=clock();
        ctx->CopySubresourceRegion(first.Get(),0,0,0,0,local.Get(),0,nullptr);
        return SUCCEEDED(queue->EnqueueSetEvent(before));
    }
    bool begin(ID3D11Device* device, ID3D11DeviceContext* ctx, IDXGIDevice2* queue,
               ID3D11Texture2D* src, DXGI_FORMAT fmt, const D3D11_BOX& box, uint64_t seq) {
        if (!ensure(device,fmt)) return false;
        for (auto& h:markers) {
            if (!h) h=CreateEventW(nullptr,TRUE,FALSE,nullptr);
            if (!h || !ResetEvent(h)) return false;
        }
        sample={};
        sample.surface=(seq%4==1 || seq%4==2); // local, surface, surface, local
        const UINT x=sample.surface ? box.left : 0, y=sample.surface ? box.top : 0;
        const D3D11_BOX pixel{x,y,0,x+1,y+1,1};
        start=clock();
        sample.start_ms=start;
        sample.thread_id=GetCurrentThreadId();
        // Poll newest first. With oldest-first polling a completion between
        // checks can incorrectly count a wait for an already-retired prefix.
        if (prior_start>=0) {
            sample.prior_to_capture=start-prior_start;
            if (WaitForSingleObject(prior,0)==WAIT_OBJECT_0) sample.prior_present=0;
        }
        if (upload_pending && WaitForSingleObject(before_upload,0)==WAIT_OBJECT_0) sample.prior_upload=0;
        if (cpu_interval>=0) {
            sample.cpu_to_upload=cpu_interval;
            if (WaitForSingleObject(before_cpu,0)==WAIT_OBJECT_0) sample.prior_cpu=0;
        }
        ctx->CopySubresourceRegion(first.Get(),0,0,0,0,local.Get(),0,nullptr);
        if (FAILED(queue->EnqueueSetEvent(markers[0]))) return false;
        ctx->CopySubresourceRegion(second.Get(),0,0,0,0,sample.surface ? src : local.Get(),0,&pixel);
        return SUCCEEDED(queue->EnqueueSetEvent(markers[1]));
    }
    bool observe(HANDLE completion) {
        sample.submit=clock()-start;
        if (cpu_interval>=0 && sample.prior_cpu<0) {
            if (WaitForSingleObject(before_cpu,DWORD(std::clamp(150.-sample.submit,0.,150.)))!=WAIT_OBJECT_0)
                return false;
            sample.prior_cpu=clock()-start;
        }
        cpu_interval=cpu_start=-1;
        if (upload_pending && sample.prior_upload<0) {
            if (WaitForSingleObject(before_upload,DWORD(std::clamp(150.-(clock()-start),0.,150.)))!=WAIT_OBJECT_0)
                return false;
            sample.prior_upload=clock()-start;
        }
        upload_pending=false;
        if (prior_start>=0 && sample.prior_present<0) {
            if (WaitForSingleObject(prior,DWORD(std::clamp(150.-(clock()-start),0.,150.)))!=WAIT_OBJECT_0)
                return false;
            sample.prior_present=clock()-start;
        }
        prior_start=-1;
        if (before_start>=0) sample.acquire_lead=start-before_start;
        HANDLE events[]={before,markers[0],markers[1],completion};
        double* times[]={&sample.before_acquire,&sample.queued,&sample.touched,&sample.completed};
        for (int i=before_start>=0 ? 0 : 1;i<4;++i) {
            const auto left=std::clamp(150.-(clock()-start),0.,150.);
            if (WaitForSingleObject(events[i],DWORD(left))!=WAIT_OBJECT_0) return false;
            *times[i]=clock()-start;
        }
        before_start=-1;
        return true;
    }
    void finish(ReadbackStats& stats, double arrival, double source, double callback) {
        sample.mapped=clock()-start;
        sample.callback_age=callback>0 && callback<=arrival ? arrival-callback : -1.;
        sample.source_offset=source>0 ? arrival-source : 0.;
        if (stats.trace.size()<20000) stats.trace.push_back(sample);
    }
};

// Only gates optional redraws while another copy is pending. Never delay a
// capture, a completed readback or the final still-image drain for this budget.
struct RefreshBudget {
    // Only replace an imminent repeat. Reserve eight milliseconds for
    // composition and upload inside a 50 ms presentation interval.
    static double join_budget(double elapsed,double predicted) {
        const double room=std::min(21.,42.-elapsed);
        return elapsed>=0 && predicted>0 && predicted<=room ? room : 0.;
    }
    // In a hot session let a marginally late copy win before doing another
    // full-frame composition. A fresh sample and an actual power floor are
    // required. The extra wait ends immediately on copy completion.
    static bool power_limited(double now, double sample, double watts, int ac, bool hot) {
        return hot && sample>0 && sample<=now && now-sample<3000 &&
               (ac==0 || ac==1) && watts>=(ac ? 43. : 24.);
    }
    double resume_ms=0;
    double tracked_request=0, tracked_present=0;
    unsigned tail=0;
    // Move optional redraws toward the midpoint after a long residual wait.
    int delay_for(int delay,bool balance) const {
        return balance && tail ? std::max(delay,50) : delay;
    }
    // Scale the stall-redraw threshold with the observed game frame period so
    // 24-35 FPS titles do not fire premature 36 ms redraws right before normal
    // frames arrive, while keeping 60-120 FPS at base_delay and preserving
    // ample headroom below an 80 ms gap.
    static int adaptive_delay_ms(int base_delay, double source_period_ms) {
        if (base_delay<=0 || !(source_period_ms>0.)) return base_delay;
        const int scaled=int(std::ceil(1.28*source_period_ms));
        return std::clamp(std::max(base_delay,scaled),base_delay,56);
    }
    // Snap a positive stall-redraw wait within the same DWM VBlank window:
    // if waking up to 4 ms later still finishes composition+upload before the
    // exact same VBlank, give an in-flight GPU copy that extra slack to win
    // cleanly without delaying which VBlank presents the redraw.
    static double snap_remaining_to_vblank(double raw_left_ms, double elapsed_since_present_ms,
                                           double compose_ms, double vblank_period_ms,
                                           double next_vblank_rem_ms) {
        if (!(raw_left_ms>0.) || !(vblank_period_ms>=4. && vblank_period_ms<=20.) ||
            !(next_vblank_rem_ms>=0. && next_vblank_rem_ms<=25.)) {
            return raw_left_ms;
        }
        const double finish_ms=raw_left_ms+std::clamp(compose_ms,2.,12.)+1.5;
        double next_vb=next_vblank_rem_ms;
        if (next_vb<finish_ms) {
            const double steps=std::ceil((finish_ms-next_vb)/vblank_period_ms);
            next_vb+=steps*vblank_period_ms;
        }
        const double slack=next_vb-finish_ms;
        if (slack<1.5) return raw_left_ms;
        const double headroom=std::max(0.,58.-(elapsed_since_present_ms+raw_left_ms));
        const double extra=std::min({slack-0.5,4.,headroom});
        return raw_left_ms+std::max(0.,extra);
    }
    void mapped(double request,double now,ReadbackStats& stats) {
        if (tail) --tail;
        if (tracked_request>0 && request==tracked_request) {
            const double left=now-tracked_present;
            if (!stats.redraw_trace.empty() && stats.redraw_trace.size()==stats.refreshes)
                stats.redraw_trace.back().to_map=left;
            if (left>=60.) tail=3;
        }
        // A newer completed copy may supersede the tracked one.
        if (request>=tracked_request) tracked_request=0;
    }
    unsigned risk=0;
    // Only arm late redraws after an actual long interval. Count fresh
    // presentations, so repeating a retained image cannot clear the history.
    void observe_gap(double gap, bool fresh, ReadbackStats& stats) {
        if (gap>=68.) {
            if (!risk) ++stats.risk_entries;
            risk=12;
        } else if (fresh && risk) --risk;
        if (risk && fresh) ++stats.risk_frames;
    }
    double hybrid_at(double last, double pending, int delay) const {
        if (!risk || !(last>0 && pending>0)) return 0;
        // Let ordinary completions through first. Keep 20 ms of headroom
        // before an 80 ms gap, without shortening the existing cooldown.
        const double at=std::max({last+52.,resume_ms,std::max(last,pending)+delay});
        return at<=last+60. ? at : 0.;
    }
    bool check_admission=false;
    bool eligible(double now) const { return now>=resume_ms; }
    // The cooldown can expire while waiting for a stalled copy. Only arm
    // a redraw if the existing deadline would already respect the cooldown.
    bool opens_by(double last, double pending, int delay) const {
        return pending>0 && std::max(last,pending)+delay>=resume_ms;
    }
    // A delayed redraw is useful only while a matching copy is blocked.
    // Respect both deadlines, leaving room before an 80 ms presentation gap.
    double rescue_at(double last, double pending, int delay) const {
        if (!(pending>0 && last>0)) return 0;
        const double at=std::max(resume_ms,std::max(last,pending)+delay);
        return at<=last+52. ? at : 0.;
    }
    // A cooldown at wait entry may end while the copy is still pending.
    // Keep both deadlines intact and reserve time for composition and upload.
    double catchup_at(double last, double pending, int delay) const {
        if (!(pending>0 && last>0)) return 0;
        const double at=std::max({last+44.,resume_ms,std::max(last,pending)+delay});
        return at<=last+58. ? at : 0.;
    }
    // A second 40 ms wait can overshoot a cooldown by nearly a frame.
    // Shorten that wait only once a copy has actually missed its deadline.
    DWORD cooldown_wait(double now,double last,double pending,int delay,DWORD normal) const {
        if (!(last>0 && pending>0) || now<std::max(last,pending)+delay ||
            resume_ms<=now || resume_ms-now>=normal) return normal;
        return std::max<DWORD>(1,DWORD(std::ceil(resume_ms-now)));
    }
    bool defer(unsigned pending, bool sync) const {
        return check_admission && pending && !sync;
    }
    static double remaining(double now, double last_present, double pending_since, int delay) {
        return std::max(0.,std::max(last_present,pending_since)+delay-now);
    }
    void published(double now, double elapsed_ms, bool waitable, double blocked_ms=0.) {
        // Keep eight times the rendering cost and at least one queue wait.
        const double blocked=std::clamp(blocked_ms,0.,std::max(0.,elapsed_ms));
        resume_ms=now+std::clamp(std::max((elapsed_ms-blocked)*8.,blocked),48.,240.);
        check_admission=waitable;
    }
    bool admitted(double now, double blocked_ms) {
        if (!check_admission) return false;
        check_admission=false;
        if (blocked_ms<8.) return false;
        resume_ms=std::max(resume_ms,now+std::clamp(blocked_ms*4.,80.,240.));
        return true;
    }
};

// Keep the second slot for short copies. Sustained relief is required
// before re-opening it, so alternating slow/fast frames cannot oscillate.
struct ReadbackPressure {
    unsigned remaining=0;
    unsigned recent=0;
    bool limited() const { return remaining!=0; }
    void observe(double readback_ms, double present_ms) {
        // One long copy is common around startup. Two in four frames,
        // or a single blocked Present, are evidence of queue pressure.
        recent=((recent<<1) | unsigned(readback_ms>=33)) & 15u;
        if (present_ms>=8 || (recent & (recent-1u))) {
            remaining=12;
            recent=0;
        } else if (remaining) {
            if (readback_ms<20 && present_ms<4) --remaining;
            else remaining=12;
        }
    }
};

// The two-slot pressure guard stays active even at a steady 27 fps on X2.
// Only try upload pacing in the middle band. Charge the whole capture
// request (including pre-acquisition waits) to avoid hiding queue time.
struct CaptureLoad {
    static constexpr unsigned window=24;
    enum State { Normal, Moderate, Heavy };
    State state=Normal;
    uint8_t recent[window]={};
    unsigned cursor=0, size=0, busy=0, slow=0, recovery=0;
    int redraw_delay(int delay, bool extend) const {
        return extend && state==Heavy ? std::max(delay,48) : delay;
    }

    void observe(double ms, double present, ReadbackStats& stats, bool hold=false) {
        const auto old=recent[cursor];
        busy-=old>=1;
        slow-=old>=2;
        const uint8_t sample=(ms>=68 || present>=8) ? 2 : ms>=20 ? 1 : 0;
        recent[cursor]=sample;
        cursor=(cursor+1)%window;
        if (size<window) ++size;
        busy+=sample>=1;
        slow+=sample>=2;
        const State before=state;
        // A severe outlier closes the gate immediately. Reopen only after
        // a full history without another long wait or blocked presentation.
        if (hold && ms>=96) recovery=120;
        else if (recovery) --recovery;
        if (ms>=96 || present>=8 || slow>=2 || recovery ||
            (state==Heavy && (slow || size<window))) state=Heavy;
        else if (size==window && (busy>=12 || (state==Moderate && busy>=8))) state=Moderate;
        else state=Normal;
        ++stats.load_samples;
        stats.load_moderate+=state==Moderate;
        stats.load_heavy+=state==Heavy;
        stats.load_entries+=state==Moderate && before!=Moderate;
        stats.load_exits+=state!=Moderate && before==Moderate;
    }
};

struct ReadbackStamp {
    double arrival=0, source=0, wait=0, acquire=0, copy=0;
    int x=0, y=0, w=0, h=0, crop_x=0, crop_y=0;
    double pre_wait=0;
    double observed=-1;
    double submit_start=0;
    UINT64 first=0, last=0, hz=0;
};

// Optional independent CPU witness to the existing manual-reset GPU event.
// No second GPU submission, no wait by the consumer. A missed observation
// stays unknown. The serial prevents a late wake tagging a recycled slot.
class CompletionProbe {
    HANDLE stop=nullptr, arm=nullptr;
    std::thread worker;
    std::atomic<double> mark{0};
public:
    ~CompletionProbe() {
        if (worker.joinable()) { SetEvent(stop); worker.join(); }
        if (stop) CloseHandle(stop);
        if (arm) CloseHandle(arm);
    }
    bool start(HANDLE ready, double (*clock)()) {
        stop=CreateEventW(nullptr,TRUE,FALSE,nullptr);
        arm=CreateEventW(nullptr,FALSE,FALSE,nullptr);
        if (!stop || !arm) return false;
        worker=std::thread([this,ready,clock] {
            HANDLE idle[]={stop,arm}, active[]={stop,ready};
            while (WaitForMultipleObjects(2,idle,FALSE,INFINITE)==WAIT_OBJECT_0+1) {
                double ticket=mark.load();
                if (ticket>=0) continue;
                if (WaitForMultipleObjects(2,active,FALSE,INFINITE)!=WAIT_OBJECT_0+1) break;
                mark.compare_exchange_strong(ticket,clock());
            }
        });
        return true;
    }
    void watch(uint64_t id) { mark.store(-double(id)); SetEvent(arm); }
    double observed() const { return mark.load(); }
};

// Once a third of a block of actual waits time out, leave the original
// queue alone for 120 fresh presentations. Redraws do not count as progress.
struct GateBudget {
    unsigned waits=0, misses=0, hold=0;
    unsigned consecutive=0;
    // Reserve eight ms for the capture submission and an optional redraw.
    // Once this frame's allowance is spent, always take the newest image.
    static DWORD allowance(DWORD cap, int delay, double elapsed) {
        return DWORD(std::clamp(double(delay)-8.-std::max(0.,elapsed),0.,double(cap)));
    }
    void suspend() {
        waits=misses=consecutive=0;
        hold=120;
    }
    bool observe(bool expired, bool guarded=false) {
        if (hold) return false;
        consecutive=guarded && expired ? consecutive+1 : 0;
        if (consecutive>=2) { suspend(); return true; }
        misses+=expired;
        if (++waits<24) return false;
        if (misses>=8) suspend();
        misses=waits=0;
        return hold!=0;
    }
    void presented() { if (hold) --hold; }
};

// Diagnostic only. Track the last submitted upload, never enqueue another
// marker while one is outstanding. Do not hold a WGC frame during this wait.
class UploadGate {
    HANDLE done=nullptr;
    bool armed=false, failed=false, current=false;
public:
    GateBudget budget;
    void discard_marker() { current=false; }
    void invalidate() { current=false; budget={}; }
    UploadGate()=default;
    UploadGate(const UploadGate&)=delete;
    UploadGate& operator=(const UploadGate&)=delete;
    ~UploadGate() { if (done) CloseHandle(done); }
    void mark(IDXGIDevice2* queue,ReadbackStats& stats) {
        if (failed) return;
        if (armed) {
            const DWORD status=WaitForSingleObject(done,0);
            if (status==WAIT_TIMEOUT) return;
            if (status!=WAIT_OBJECT_0) { ++stats.gate_failures; failed=true; return; }
        }
        if (!done) done=CreateEventW(nullptr,TRUE,FALSE,nullptr);
        if (!done || !ResetEvent(done) || FAILED(queue->EnqueueSetEvent(done))) {
            ++stats.gate_failures;
            failed=true;
            return;
        }
        armed=true;
        current=true;
        ++stats.gate_issued;
    }
    void spike(ReadbackStats& stats) {
        if (budget.hold || failed) return;
        budget.suspend();
        current=false;
        ++stats.gate_backoffs;
        ++stats.gate_spikes;
    }
    void wait(DWORD limit,ReadbackStats& stats,bool backoff=false,bool guarded=false) {
        if (!armed || failed || !current) return;
        DWORD status=WaitForSingleObject(done,0);
        if (status==WAIT_TIMEOUT) {
            if (!limit) { ++stats.gate_bypassed; return; }
            ++stats.gate_waits;
            status=WaitForSingleObject(done,limit);
            const bool burst=guarded && status==WAIT_TIMEOUT && budget.consecutive;
            if (backoff && (status==WAIT_TIMEOUT || status==WAIT_OBJECT_0) &&
                budget.observe(status==WAIT_TIMEOUT,guarded)) {
                if (burst) ++stats.gate_bursts;
                current=false;
                ++stats.gate_backoffs;
            }
        } else if (guarded) budget.consecutive=0;
        if (status==WAIT_OBJECT_0) armed=false;
        else if (status==WAIT_TIMEOUT) ++stats.gate_expired;
        else { failed=true; ++stats.gate_failures; }
    }
};

// Owned by the immediate-context thread. A separate last-completed texture
// remains available to the existing still-image and late-correction paths.
class GpuReadback {
    using Texture = Microsoft::WRL::ComPtr<ID3D11Texture2D>;
    struct Slot {
        Texture texture;
        Microsoft::WRL::ComPtr<ID3D11Query> frequency, start, end;
        HANDLE event=nullptr;
        uint64_t serial=0;
        ReadbackStamp stamp{};
        std::unique_ptr<CompletionProbe> probe;
        ~Slot() { probe.reset(); if (event) CloseHandle(event); }
    };
    Slot slots[2];
    Microsoft::WRL::ComPtr<IDXGIDevice2> queue;
    uint64_t next=0, retired=0;
    unsigned depth=0;
    bool automatic=false;
    bool full_copy=false, profile=false;
    ReadbackPressure pressure;
    unsigned limited_streak=0, handoff_hold=0;
    ReadbackStats& stats;
public:
    RefreshBudget refresh_budget;
    CaptureLoad load;
    bool allow_upload(bool adaptive) const {
        return !upload_gate.budget.hold && (!adaptive || load.state==CaptureLoad::Moderate);
    }
    UploadGate upload_gate;
    void mark_upload() { if (queue) upload_gate.mark(queue.Get(),stats); }
    ReadbackTrace trace;
    void stop_trace() { trace.clock=nullptr; ++stats.trace_failures; }
    void trace_acquire(ID3D11DeviceContext* ctx) {
        if (trace.clock && !pending() && !trace.pre_acquire(ctx,queue.Get())) stop_trace();
    }
    void trace_presentation(ID3D11DeviceContext* ctx) {
        if (trace.clock && !trace.after_present(ctx,queue.Get())) stop_trace();
    }
    void trace_upload(ID3D11DeviceContext* ctx) {
        if (trace.clock && !trace.mark_upload(ctx,queue.Get())) stop_trace();
    }
    void trace_cpu(ID3D11DeviceContext* ctx) {
        if (trace.clock && !trace.mark_cpu(ctx,queue.Get())) stop_trace();
    }
    void observe_trace() {
        if (trace.clock && pending() && !trace.observe(oldest_event())) stop_trace();
    }
    explicit GpuReadback(ReadbackStats& counters) : stats(counters) {}
    GpuReadback(const GpuReadback&)=delete;
    GpuReadback& operator=(const GpuReadback&)=delete;

    void init(ID3D11Device* device, int requested, bool copy_whole=false, bool timing=false,
              double (*observe)()=nullptr) {
        if (!requested) return;
        if (FAILED(device->QueryInterface(IID_PPV_ARGS(queue.GetAddressOf())))) {
            ++stats.fallback;
            return;
        }
        automatic=requested==-1;
        full_copy=copy_whole;
        profile=timing;
        depth=automatic ? 2u : unsigned(std::clamp(requested,0,2));
        for (unsigned i=0;i<depth;++i) {
            slots[i].event=CreateEventW(nullptr,TRUE,FALSE,nullptr);
            if (!slots[i].event) { disable(); return; }
            if (observe) {
                slots[i].probe=std::make_unique<CompletionProbe>();
                if (!slots[i].probe->start(slots[i].event,observe)) { disable(); return; }
            }
            if (profile) {
                D3D11_QUERY_DESC range{D3D11_QUERY_TIMESTAMP_DISJOINT,0}, tick{D3D11_QUERY_TIMESTAMP,0};
                auto& s=slots[i];
                if (FAILED(device->CreateQuery(&range,&s.frequency)) ||
                    FAILED(device->CreateQuery(&tick,&s.start)) ||
                    FAILED(device->CreateQuery(&tick,&s.end))) profile=false;
            }
        }
    }
    bool enabled() const { return depth!=0; }
    bool limited() const { return automatic && pressure.limited(); }
    unsigned pending() const {
        unsigned count=0;
        for (unsigned i=0;i<depth;++i) count+=slots[i].serial!=0;
        return count;
    }
    bool full() const { return depth && pending()>=(pressure.limited() ? 1u : depth); }
    // The completed slot still owns its texture until take(). Only borrow
    // the other slot when the current copy has actually retired on the GPU.
    bool can_handoff() const {
        if (!limited() || depth!=2 || pending()!=1) return false;
        for (const auto& slot:slots)
            if (slot.serial>retired) return WaitForSingleObject(slot.event,0)==WAIT_OBJECT_0;
        return false;
    }
    // Avoid placing the next copy ahead of the current upload when the
    // presentation slot is not secured or the last GPU wait ran long.
    bool allow_handoff(double now,bool admitted) const {
        const double since=pending_since();
        return admitted && !handoff_hold && since>0 && now>=since && now-since<65.;
    }
    void observe(double readback_ms, double present_ms) {
        if (!automatic || !enabled()) return;
        const bool limited=pressure.limited();
        pressure.observe(readback_ms,present_ms);
        if (readback_ms>=65. || present_ms>=8.) handoff_hold=6;
        else if (handoff_hold) --handoff_hold;
        if (!limited && pressure.limited()) ++stats.backoffs;
        if (limited) ++stats.limited;
        // At 2880x1800 a spare FP16 surface retains 39.6 MiB of pixels.
        // Keep the event and queries. submit() recreates the texture on demand.
        if (!limited || !pressure.limited()) limited_streak=0;
        else if (limited_streak<60) ++limited_streak;
        if (limited_streak==60 && !slots[1].serial && slots[1].texture && slots[0].texture) {
            slots[1].texture.Reset();
            ++stats.spare_releases;
        }
    }
    void record_copy(double ms) {
        for (auto& s:slots) if (s.serial==next) s.stamp.copy=ms;
    }
    bool overdue(double now) const {
        for (const auto& s:slots) if (s.serial && now-s.stamp.arrival>1000) return true;
        return false;
    }
    HANDLE oldest_event() const {
        const Slot* first=nullptr;
        for (unsigned i=0;i<depth;++i)
            if (slots[i].serial && (!first || slots[i].serial<first->serial)) first=&slots[i];
        return first ? first->event : nullptr;
    }
    double pending_since() const {
        double start=0;
        for (const auto& s:slots) if (s.serial>retired) {
            const double requested=s.stamp.arrival-s.stamp.pre_wait;
            if (!start || requested<start) start=requested;
        }
        return start;
    }
    bool signalled(double request) const {
        for (const auto& s:slots)
            if (s.serial>retired && s.stamp.arrival-s.stamp.pre_wait==request)
                return WaitForSingleObject(s.event,0)==WAIT_OBJECT_0;
        return false;
    }
    // Never reset an event or reuse a texture while its copy is outstanding.
    void invalidate() {
        pressure={};
        handoff_hold=0;
        load={};
        upload_gate.invalidate();
        limited_streak=0;
        refresh_budget={};
        for (const auto& s:slots) if (s.serial>retired) ++stats.invalidated;
        retired=next;
    }
    void disable() { invalidate(); depth=0; ++stats.fallback; }

    HRESULT submit(ID3D11Device* device, ID3D11DeviceContext* ctx, ID3D11Texture2D* src,
                   const D3D11_BOX& box, ReadbackStamp stamp, bool handoff=false) {
        const bool turnover=full();
        if (turnover && !(handoff && can_handoff())) return E_UNEXPECTED;
        Slot* dest=nullptr;
        for (unsigned i=0;i<depth;++i) if (!slots[i].serial) { dest=&slots[i]; break; }
        if (!dest) return E_UNEXPECTED;
        D3D11_TEXTURE2D_DESC input{}, old{};
        src->GetDesc(&input);
        if (dest->texture) dest->texture->GetDesc(&old);
        if (old.Width!=box.right-box.left || old.Height!=box.bottom-box.top || old.Format!=input.Format) {
            D3D11_TEXTURE2D_DESC desc{};
            desc.Width=box.right-box.left;
            desc.Height=box.bottom-box.top;
            desc.MipLevels=desc.ArraySize=desc.SampleDesc.Count=1;
            desc.Format=input.Format;
            desc.Usage=D3D11_USAGE_STAGING;
            desc.CPUAccessFlags=D3D11_CPU_ACCESS_READ;
            HRESULT hr=device->CreateTexture2D(&desc,nullptr,dest->texture.ReleaseAndGetAddressOf());
            if (FAILED(hr)) return hr;
        }
        if (!ResetEvent(dest->event)) return HRESULT_FROM_WIN32(GetLastError());
        if (trace.clock && (depth!=1 || !trace.begin(device,ctx,queue.Get(),src,input.Format,box,next)))
            stop_trace();
        if (profile) {
            ctx->Begin(dest->frequency.Get());
            ctx->End(dest->start.Get());
        }
        if (full_copy && input.MipLevels==1 && input.ArraySize==1 && input.SampleDesc.Count==1 &&
            !input.SampleDesc.Quality && !box.left && !box.top && !box.front && box.back==1 &&
            box.right==input.Width && box.bottom==input.Height) {
            ctx->CopyResource(dest->texture.Get(),src);
            ++stats.full_copies;
        } else {
            ctx->CopySubresourceRegion(dest->texture.Get(),0,0,0,0,src,0,&box);
        }
        if (profile) {
            ctx->End(dest->end.Get());
            ctx->End(dest->frequency.Get());
        }
        HRESULT hr=queue->EnqueueSetEvent(dest->event);
        if (FAILED(hr)) return hr;
        dest->stamp=stamp;
        dest->serial=++next;
        if (dest->probe) dest->probe->watch(next);
        ++stats.submitted;
        if (turnover) {
            ++stats.handoffs;
            // Reusing the spare restarts its idle clock. Without this, the
            // alternating slots repeatedly free and allocate 39.6 MiB.
            limited_streak=0;
        }
        stats.peak=std::max(stats.peak,pending());
        return S_OK;
    }

    // Map only after GPU completion. Swapping the mapped texture into last
    // keeps every existing Unmap and redraw bound to the exact same resource.
    HRESULT take(ID3D11DeviceContext* ctx, Texture& last, D3D11_MAPPED_SUBRESOURCE& mapped,
                 ReadbackStamp& stamp) {
        Slot* newest=nullptr;
        for (auto& s:slots) {
            if (!s.serial) continue;
            DWORD state=WaitForSingleObject(s.event,0);
            if (state==WAIT_FAILED) return HRESULT_FROM_WIN32(GetLastError());
            if (state!=WAIT_OBJECT_0) continue;
            if (s.serial<=retired) { s.serial=0; continue; }
            if (!newest || s.serial>newest->serial) newest=&s;
        }
        if (!newest) return S_FALSE;
        HRESULT hr=ctx->Map(newest->texture.Get(),0,D3D11_MAP_READ,D3D11_MAP_FLAG_DO_NOT_WAIT,&mapped);
        if (hr==DXGI_ERROR_WAS_STILL_DRAWING) {
            ++stats.busy;
            Sleep(1); // the completion event is already signalled
            return S_FALSE;
        }
        if (FAILED(hr)) return hr;
        // Collect only after the completion event. Never flush or poll for a
        // timestamp. Missing or disjoint samples must not count as zero cost.
        if (profile && stats.gpu_ms.size()<90000) {
            D3D11_QUERY_DATA_TIMESTAMP_DISJOINT clock{};
            UINT64 a=0,b=0;
            constexpr UINT opts=D3D11_ASYNC_GETDATA_DONOTFLUSH;
            if (ctx->GetData(newest->frequency.Get(),&clock,sizeof(clock),opts)==S_OK &&
                !clock.Disjoint && clock.Frequency &&
                ctx->GetData(newest->start.Get(),&a,sizeof(a),opts)==S_OK &&
                ctx->GetData(newest->end.Get(),&b,sizeof(b),opts)==S_OK && b>=a) {
                newest->stamp.first=a;
                newest->stamp.last=b;
                newest->stamp.hz=clock.Frequency;
                stats.gpu_ms.push_back(double(b-a)*1000.0/double(clock.Frequency));
            } else ++stats.timing_missed;
        }
        const auto previous=retired;
        retired=newest->serial;
        newest->serial=0;
        stamp=newest->stamp;
        if (newest->probe) stamp.observed=newest->probe->observed();
        last.Swap(newest->texture);
        ++stats.consumed;
        for (auto& s:slots) if (s.serial && s.serial<retired) {
            if (s.serial>previous) ++stats.superseded;
            if (WaitForSingleObject(s.event,0)==WAIT_OBJECT_0) s.serial=0;
        }
        return S_OK;
    }
};

} // namespace hexen
