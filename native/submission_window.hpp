#pragma once
#include <algorithm>
#include <cstdint>
#include <vector>

namespace hexen {
// Timed trial only. Select between two pixel-equivalent final draw PSOs.
// Observe admitted input cadence, never the panel's nominal refresh rate.
struct FinalDrawPolicy {
    struct Stats { uint64_t standard=0, specialized=0, entries=0, exits=0; };
    double start=0, last=0;
    unsigned intervals=0, fast_windows=0;
    uint64_t timeouts=0;
    bool enabled=false;

    bool observe(double now, uint64_t faults, Stats& stats) {
        const bool before=enabled;
        if (!last || now<=last || now-last>40 || faults!=timeouts) {
            start=now;
            intervals=fast_windows=0;
            enabled=false;
        } else {
            ++intervals;
        }
        if (now-start>=250) {
            const double hz=1000.*intervals/(now-start);
            if (enabled) {
                if (hz<75) enabled=false;
            } else {
                fast_windows=hz>=90 ? fast_windows+1 : 0;
                enabled=fast_windows>=2;
            }
            if (enabled!=before) fast_windows=0;
            start=now;
            intervals=0;
        }
        last=now;
        timeouts=faults;
        stats.entries+=enabled && !before;
        stats.exits+=!enabled && before;
        return enabled;
    }
};

// Forecast before checking the DXGI handle. The prediction only decides
// whether a completed neural input can use the wait, never grants a slot.
struct SlotForecast {
    double debt=0, last=0;
    bool predict(double now) const {
        return now>=last && now-last<=250 && debt>=8;
    }
    void observe(double start,double end) {
        if (start<last || start-last>250) debt=0;
        debt=.75*debt+.25*std::clamp(end-start,0.,48.);
        last=end;
    }
};
// One policy per live renderer. A sample ends when the capture thread first
// observes a usable proxy. This includes wake delay, not just GPU work.
struct ProxyRouter {
    struct Stats {
        uint64_t graphics=0, compute=0, trials=0, kept=0, rejected=0;
        uint64_t quiet=0, slow=0, resets=0, unavailable=0;
        uint64_t observations[2]{};
        double wait_ms[2]{};
        uint64_t lost_cadence=0, no_gain=0, timeout_exits=0;
        uint64_t extensions=0, held=0, forecasts=0, pressure=0, hits=0, late_slots=0, withheld=0;
        unsigned max_hold=0;
        double initial_wait[2]{}, initial_period[2]{};
    };
    enum class State { Graphics, Trial, Compute };
    State state=State::Graphics;
    unsigned epoch=1, cooldown=0, count=0, late=0, bad=0, calm=0;
    double sum=0, gaps=0, baseline=0, period=0, previous=0, last=0;
    uint64_t timeouts=0;
    unsigned strikes=0;
    bool timeout_hold=false;
    bool steady_compute=false;
    double last_timeout=0;
    bool uses_compute() const { return state!=State::Graphics; }
    void clear() { count=late=0; sum=gaps=0; }
    void graphics(unsigned hold) {
        state=State::Graphics;
        ++epoch;
        cooldown=hold;
        timeout_hold=false;
        bad=calm=0;
        clear();
    }
    void admission(uint64_t total,Stats& stats,double now=0) {
        if (total>timeouts && now>0) {
            if (uses_compute()) ++stats.timeout_exits;
            // Count clusters even when we have already retreated to graphics.
            if (now<last_timeout || now-last_timeout>3000) strikes=0;
            strikes=unsigned(std::min<uint64_t>(3,strikes+total-timeouts));
            last_timeout=now;
            unsigned hold=36u<<(strikes-1);
            graphics(hold);
            timeout_hold=true;
            stats.extensions+=strikes>1;
            stats.max_hold=std::max(stats.max_hold,hold);
        } else if (timeouts!=total && uses_compute()) {
            ++stats.timeout_exits;
            graphics(36);
        }
        timeouts=total;
    }
    bool begin(double now, Stats& stats) {
        if (previous && (now<=previous || now-previous>250)) {
            const bool keep=timeout_hold && now>=last_timeout && now-last_timeout<=5000;
            graphics(keep ? cooldown : 0);
            timeout_hold=keep;
            ++stats.resets;
        }
        // Don't turn 144 samples into an indefinite ban on a slow source.
        if (strikes && (now<last_timeout || now-last_timeout>5000)) {
            if (timeout_hold) cooldown=0;
            timeout_hold=false;
            strikes=0;
        }
        previous=now;
        if (uses_compute()) ++stats.compute;
        else ++stats.graphics;
        return uses_compute();
    }
    void observe(unsigned generation, double submitted, double delta, double elapsed, Stats& stats) {
        // Several proxies can retire together, or a newer compute result
        // can beat a graphics result. Never train a new window on the old one.
        if (epoch!=generation || submitted<=last || !(delta>0 && delta<=250) ||
            !(elapsed>=0 && elapsed<=250)) return;
        last=submitted;
        const int lane=uses_compute()?1:0;
        stats.wait_ms[lane]+=elapsed;
        ++stats.observations[lane];
        if (cooldown) {
            if (timeout_hold) ++stats.held;
            if (!--cooldown) timeout_hold=false;
            return;
        }
        sum+=std::min(80.,elapsed);
        gaps+=std::min(100.,delta);
        late+=elapsed>=10;
        if (++count<12) return;
        const double wait=sum/count, frame=gaps/count;
        const bool pressure=late>=4 && wait>=8;
        clear();
        if (state==State::Graphics) {
            if (!pressure) return;
            period=frame;
            baseline=wait;
            state=State::Trial;
            ++epoch;
            ++stats.trials;
            return;
        }
        const bool gains=wait+3<=baseline && wait<=.8*baseline;
        const bool strong_gain=steady_compute && wait<=.4*baseline && (baseline-wait)>=8.;
        const bool slower=frame>period*(strong_gain ? 1.35 : 1.15)+(strong_gain ? 2. : 1.);
        if (state==State::Trial) {
            if (stats.kept+stats.rejected==0) {
                stats.initial_wait[0]=baseline;
                stats.initial_wait[1]=wait;
                stats.initial_period[0]=period;
                stats.initial_period[1]=frame;
            }
            if (!gains || slower) {
                ++stats.rejected;
                stats.lost_cadence+=slower;
                stats.no_gain+=!gains;
                graphics((steady_compute && gains) ? 12u : 36u);
            } else {
                ++stats.kept;
                state=State::Compute;
            }
            return;
        }
        // Give split graphics back a quiet 60 Hz scene. Require two windows
        // before abandoning an established gain or retrying after a load shift.
        // When steady_compute is active, established Compute does not evict
        // simply because natural scene complexity shifted frame time above the
        // initial 12-frame startup period; lost wait gain or admission timeouts
        // still retreat immediately.
        calm=frame<=19 && wait<5 ? calm+1 : 0;
        bad=(!gains || (!steady_compute && slower)) ? bad+1 : 0;
        if (calm>=2 || bad>=2) {
            if (calm>=2) ++stats.quiet; else ++stats.slow;
            graphics(12);
        }
    }
};

// The capture thread owns this scratch pair for one LiveHybrid generation.
// Copy during a wait, then swap under the worker lock only if the latest
// retired proxy is still the same one. The alignment inputs stay untouched.
struct ProxyStage {
    std::vector<float> first,second;
    double stamp=0;
    void prepare(double id, const std::vector<float>& a, const std::vector<float>& b) {
        first=a;
        second=b;
        stamp=id;
    }
    bool take(double id, std::vector<float>& a, std::vector<float>& b) {
        const bool current=stamp>0 && stamp==id;
        stamp=0;
        if (current) {
            first.swap(a);
            second.swap(b);
        }
        return current;
    }
};

// Two independent experiments. The end timestamp belongs to the preceding
// submission and is only available after the retirement fence has passed.
struct SubmissionWindow {
    enum Mode { Off, Pace, Rush };
    struct Decision { double wait_ms=0; bool split=false; };
    struct Stats {
        uint64_t checks=0, pending=0, hot=0, delayed=0, splits=0, misses=0;
        double total_ms=0, max_ms=0;
    };
    int pressure=0;
    Decision decide(Mode mode, double elapsed, double lead, bool pending) {
        if (mode==Off || elapsed<=0 || elapsed>=100) {
            pressure=0;
            return {};
        }
        // A busy fence is a reason to keep the current place in line.
        // The newest list usually runs immediately after its predecessor.
        if (pending) {
            if (elapsed>=20) pressure=6;
            return {};
        }
        if (lead<0 || lead>elapsed+.25) return {};
        if (elapsed-lead>=24) pressure=6;
        else if (pressure) --pressure;
        if (!pressure) return {};
        if (mode==Rush) return {0,lead<2.5};
        // Probe the next phase only after missing the early window.
        // Don't extend a long gap, or hold a borrowed frame.
        if (lead<2.5 || lead>=9 || elapsed>=49) return {};
        return {std::min({6.,10.-lead,50.-elapsed}),false};
    }
};
}
