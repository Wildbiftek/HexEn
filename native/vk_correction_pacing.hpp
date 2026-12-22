#pragma once
#include <algorithm>
#include <cstdint>
#include <cmath>

namespace hexen {
// The display thread may borrow one FIFO slot after a missed opportunity.
// The penultimate presentation must still retire. Never increase depth while
// keeping up with a light source or during the first two presentations.
struct VkSelectionBudget {
    static constexpr uint64_t normal_ns=250000000;
    static uint64_t timeout(uint64_t id,double since_pick_ms,double last_wait_ms) {
        if(id<2 || since_pick_ms<=0 || since_pick_ms>200 ||
           (since_pick_ms<15 && last_wait_ms<15)) return normal_ns;
        // Keep enough headroom to absorb a short acquisition hiccup.
        return uint64_t(std::clamp(45.-since_pick_ms,1.,15.)*1000000.);
    }
};

// Render-thread feedback only. Score time per accepted new correction,
// charging for age and gaps. No extra GPU markers on the automatic route.
struct VkQueuePolicy {
    int current=0, incumbent=0, settling=3, count=0, fresh=0, available=1, tried=0;
    double last=0, elapsed=0, cost=0, baseline=0, scores[3]{};
    int failures=0;
    void configure(bool second,bool compute) {
        *this=VkQueuePolicy{};
        available=1|(second?2:0)|(compute?4:0);
        current=incumbent=compute?2:second?1:0;
    }
    void route(int next) {
        if(current!=next) settling=3;
        current=next;
        count=fresh=0;
        elapsed=cost=0;
    }
    void observe(double now,double age,bool accepted,bool changed) {
        const double gap=now-last;
        last=now;
        if(gap<=0 || gap>300) {
            route(incumbent);
            tried=failures=0;
            settling=3;
            return;
        }
        if(settling) { --settling; return; }
        ++count;
        elapsed+=gap;
        cost+=gap+std::max(0.,gap-65.)+(accepted ? .12*std::clamp(age,0.,160.) : gap);
        fresh+=accepted && changed;
        if(count<24 || elapsed<500) return;
        const double score=cost/std::max(1,fresh);
        if(tried==available) {
            // Re-open exploration only after a sustained change. Do not
            // bounce between families during one transient long frame.
            failures=(score>baseline*1.30 || score<baseline*.63)?failures+1:0;
            if(failures<2) { route(current); return; }
            tried=failures=0;
        }
        scores[current]=score;
        tried|=1<<current;
        for(int candidate:{2,1,0}) if((available & ~tried) & (1<<candidate)) {
            route(candidate);
            return;
        }
        int best=incumbent;
        for(int i=0;i<3;++i)
            if((available & (1<<i)) && scores[i]<scores[best]) best=i;
        if(scores[best]<scores[incumbent]*.92) incumbent=best;
        baseline=scores[incumbent];
        route(incumbent);
    }
};

// One monotonic clock. Meter either the final pass or admission before
// draining WGC, never both for the same presentation.
struct VkPresentSchedule {
    double previous=0, lastPick=0, period=0, refresh=0, edge=0, sampled=0;
    int warm=0;
    void input(double now) {
        const double gap=now-previous;
        if(previous<=0 || gap<=0 || gap>150) {
            period=lastPick=sampled=refresh=pressure=0;
            warm=0;
        } else {
            period=warm ? period*.8+std::min(gap,period*2.5)*.2 : gap;
            warm=std::min(warm+1,6);
        }
        previous=now;
    }
    void clock(double now,double interval,double until) {
        sampled=now;
        refresh=interval>=4 && interval<=21 && until>=0 && until<=interval*1.1 ? interval : 0;
        edge=now+until;
    }
    // Only meter a burst. Never accumulate a debt across frames or delay
    // a normal high-rate producer. The two policies share a single deadline.
    double budget(double now) const {
        if(warm<6 || period<12 || period>80 || lastPick<=0 || now<lastPick) return 0;
        return std::clamp(lastPick+period*.8-now,0.,8.);
    }
    double align(double now,double deadline) const {
        if(!refresh || now<sampled || now-sampled>250 || period<1.5*refresh) return 0;
        const double lead=std::min(2.5,.30*refresh);
        // Last submission opportunity inside the original budget.
        const double target=edge+std::floor((deadline+lead-edge)/refresh)*refresh-lead;
        const double sleep=target-now;
        return sleep>=.35 && sleep<=8 && target<=deadline ? sleep : 0;
    }
    // Estimate a quiet interval from recent missed presentation credits.
    // Only handle bunched callbacks. Do not shift an on-cadence frame or
    // borrow from the next refresh. The previous draw fence can end it early.
    double pressure=0;
    double forecast(double start,double now) const {
        if(!refresh || pressure<.20 || now<start || now-sampled>250 || now<sampled) return 0;
        const double room=std::min({budget(start),refresh*.75,period*.18});
        const double delay=std::min(room,pressure*refresh)-(now-start);
        return delay>=.35 ? delay : 0;
    }
    void credit(double ms) {
        pressure=refresh && warm>=6 ? .8*pressure+.2*std::clamp(ms/refresh,0.,1.) : 0.;
    }
    double pulse(double start,double now) const {
        // Use at most one third of a refresh, including time already spent
        // waiting for admission. A late callback has no budget to borrow.
        return align(now,start+std::min(budget(start),refresh/3));
    }
};

struct VkAdmission {
    double submitted=0, selected=0;
    double period=0, latency=0, jitter=0;
    int samples=0, misses=0, cooldown=0;
    void selection(double at) {
        const double gap=at-selected;
        if(selected>0 && gap>0 && gap<150) period=period ? .8*period+.2*gap : gap;
        else { period=latency=jitter=0; samples=misses=cooldown=0; }
        selected=at;
    }
    void delivery(double source,double ready) {
        const double ms=ready-source;
        if(ms<=0 || ms>150) { samples=0; return; }
        if(!samples) { latency=ms; jitter=0; }
        else {
            jitter=.8*jitter+.2*std::max(ms-latency,latency-ms);
            latency=.8*latency+.2*ms;
        }
        if(samples<8) ++samples;
    }
    // Only coalesce if a newer capture is already in flight. Allow no
    // extra display wait. Never stack a second pair-policy hold on this one.
    double predict(double now,double source,double work) {
        if(cooldown>0) { --cooldown; return 0; }
        if(samples<6 || period<20 || latency<8 || work<=0 || selected<=0 ||
           source<=0 || submitted<=source || submitted>now || now<selected ||
           now-source<work || now-source>150) return 0;
        const double until=selected+period-now;
        // A burst can deliver two proxies just before a selection. Neither
        // inference can make that pick. Protect the next attainable one.
        const bool missed=until<work*.70 && until> -period*.5;
        if(missed && now-source>=std::max(30.,work*1.6) && now-submitted>=latency*.45) {
            const double room=until+period-work-2;
            return std::max(0.,std::min({room,work*.30,5.}));
        }
        const double slack=until-work-2;
        const double eta=submitted+latency-now;
        const double maximum=std::min({6.,work*.33,slack});
        if(maximum<.5 || eta>maximum+std::min(10.,jitter) || eta< -12.) return 0;
        return std::clamp(eta+1.,.5,maximum);
    }
    void outcome(bool replaced) {
        if(replaced) { misses=cooldown=0; return; }
        misses=std::min(misses+1,5);
        cooldown=1<<misses;
    }
    // Both stamps live under the inference mailbox lock. Give the newer
    // input one bounded chance to replace an old one. A selection wakes the
    // worker immediately. Only the inference thread waits.
    double hold_ms(double now,double source,double work,bool unread,bool trim=false) const {
        if(selected<=0 || source<=0 || work<=0 || now<source || now<selected ||
           now-selected>=150 || now-source>=150) return 0;
        // During burst recovery the next capture can already be submitted.
        // Only in that case can waiting plausibly save an entire inference.
        if(trim) {
            if(submitted<=source || now-source<std::max(25.,work*1.4)) return 0;
            return std::clamp(work*.25,1.,5.);
        }
        const bool busy=now-selected>=std::max(18.,work);
        if(unread && busy) return std::clamp(work*.65,2.,12.);
        if(now-source<std::max(25.,work*1.4)) return 0;
        if(submitted>source || busy || now-selected<4.) return std::clamp(work*.25,1.,5.);
        return 0;
    }
};
}
