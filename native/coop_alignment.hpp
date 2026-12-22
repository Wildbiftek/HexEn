#pragma once
#include <algorithm>
#include <atomic>
#include <cstdint>

namespace hexen::coop {
struct Boundary {
    uint64_t frames=0,signals=0,generation=0;
};

// Use the add-on's completed CPU submissions. A signal is not evidence
// that the GPU has completed its work. No shared clock or new ABI needed.
struct Alignment {
    Boundary last{};
    double sampled=0, step=0, interval=0, duration=0, start=0;
    int preset=-1;
    unsigned history=0, misses=0, skip=0;
    void begin(double now,int id) {
        if(preset!=id) { duration=0; history=0; stage2_duration=0; stage2_history=0; preset=id; }
        stage2_start=0;
        pass2_at.store(0.0,std::memory_order_relaxed);
        start=now;
    }
    void reset() {
        last={};
        sampled=step=interval=duration=start=localSample=stage2_start=stage2_duration=0;
        preset=-1;
        history=misses=skip=stage2_history=0;
        pass2_at.store(0.0,std::memory_order_relaxed);
    }
    void pass2_started(double now) {
        pass2_at.store(now,std::memory_order_release);
    }
    void published(double now,bool full) {
        const double ms=now-start;
        const double p2=pass2_at.load(std::memory_order_acquire);
        if(full && start>0 && ms>=1 && ms<=100) {
            duration=history?.8*duration+.2*ms:ms;
            if(history<8) ++history;
            if(p2>start && now>=p2) {
                const double s2=now-p2;
                if(s2>=.5 && s2<=90) {
                    stage2_duration=stage2_history?.8*stage2_duration+.2*s2:s2;
                    if(stage2_history<8) ++stage2_history;
                }
            }
        }
        start=0;
        stage2_start=0;
        pass2_at.store(0.0,std::memory_order_relaxed);
    }
    double localSample=0;
    double local(double now,double max_cap=3.8) {
        const double delta=now-localSample;
        localSample=now;
        if(delta<5 || delta>95) return 0;
        return due(now,std::min(max_cap,delta*.20));
    }
    double budget(Boundary current,double now,double max_cap=3.8) {
        const auto old=last;
        const double delta=now-sampled;
        last=current; sampled=now;
        if(!old.generation || current.generation!=old.generation || current.frames<old.frames ||
           current.signals<=old.signals || delta<3 || delta>110) {
            step=interval=0;
            return 0;
        }
        const auto groups=current.signals-old.signals;
        const auto frames=current.frames-old.frames;
        if(groups<2 || groups>128 || frames>6) return 0;
        const double spacing=delta/groups;
        if(spacing<.15 || spacing>9) return 0;
        step=step?.7*step+.3*spacing:spacing;
        if(frames) interval=interval?.8*interval+.2*delta/frames:delta/frames;
        if(interval<6 || interval>95) return 0;
        return due(now,std::min({max_cap,step*1.7,interval*.22}));
    }
    double stage2_start=0, stage2_duration=0;
    unsigned stage2_history=0;
    std::atomic<double> pass2_at{0.0};
    double due(double now,double limit) {
        if(skip) { --skip; return 0; }
        if(!start || history<4 || now<start) return 0;
        const double p2=pass2_at.load(std::memory_order_acquire);
        const bool mid=p2>start && stage2_history>=4 && now>=p2;
        const double left=mid ? (stage2_duration-(now-p2)) : (duration-(now-start));
        if(left < -1.25 || left>limit || limit<.45) return 0;
        return std::min(limit,std::max(.45,left+.75));
    }
    void observe(bool caught) {
        if(caught) misses=0;
        else if(++misses>=3) { misses=0; skip=30; }
    }
};
}
