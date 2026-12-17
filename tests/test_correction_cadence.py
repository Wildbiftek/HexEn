"""Exercise the actual worker policy without a device or model."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

from scripts.benchmark_sustained_session import verify_replay_mode


class CorrectionCadenceTests(unittest.TestCase):
    def test_arms_fail_closed(self):
        report = dict(config=dict(sync_mode=False, local_motion=True, temporal_reprojection=True),
                      overall=dict(suppressed_edits=5), async_handoff=dict(local_motion_frames=1))
        with self.assertRaisesRegex(RuntimeError, "cadence"):
            verify_replay_mode("pair_auto",report)
        for arm,policy in (("pair_predictive","predictive"),("pair_cadence","cadence"),("pair_auto","auto"),("pair_control","off"),("pair_fresh","fresh")):
            report["config"]["pair_policy"] = policy
            verify_replay_mode(arm,report)
            with self.assertRaisesRegex(RuntimeError, "cadence"):
                verify_replay_mode("pair_control" if arm!="pair_control" else "pair_auto",report)

    def test_worker_policy(self):
        # This standalone header probe needs a host compiler. On Windows x64,
        # prefer MinGW's matched compiler and STL over a separate LLVM/MSVC pair.
        compiler = shutil.which("g++" if os.name == "nt" else "c++")
        if not compiler and os.name == "nt":
            from scripts.run_universal_overlay import COMPILER
            compiler = COMPILER if COMPILER.is_file() else None
        if not compiler:
            self.skipTest("C++17 compiler unavailable")
        with tempfile.TemporaryDirectory() as tmp:
            source = Path(tmp)/"test.cpp"
            exe = Path(tmp)/"test.exe"
            source.write_text("""
#include "correction_cadence.hpp"
#include <cassert>
int main() {
    assert(!hexen::fast_capture(0,false,false,false));
    assert(hexen::fast_capture(1,false,false,false));
    assert(!hexen::fast_capture(1,true,false,false));
    assert(hexen::fast_capture(2,true,false,false));
    for (int mode : {3,4}) {
        assert(hexen::fast_capture(mode,false,false,false));
        assert(!hexen::fast_capture(mode,true,false,false));
    }
    assert(hexen::conserve_power(3,0));
    assert(!hexen::conserve_power(3,1));
    assert(!hexen::conserve_power(3,255));
    assert(hexen::conserve_power(4,1));
    assert(!hexen::conserve_power(1,0));
    hexen::DeliveryTiming timing{2,5,6,31,37};
    hexen::DeliveryTiming::Parts parts{};
    assert(timing.split(40,parts) && parts.age()==38 && parts.prepare==3 && parts.pending==1);
    assert(parts.producer==25 && parts.ready==6 && parts.display==3);
    assert(timing.split(56,parts) && parts.display==19 && parts.age()==54);
    assert(!timing.split(36,parts));
    timing.queued=7;
    assert(!timing.split(56,parts));
    hexen::WindowPacing pacing;
    double now=0;
    auto feed=[&](int count,double step,bool save=true){
        for(int i=0;i<count;++i) pacing.observe(now+=step,save);
        return pacing.limited;
    };
    assert(!feed(300,8,false));     // AC
    assert(!feed(200,16));          // ~60 Hz never downshifts
    assert(!feed(95,8));            // one burst
    assert(feed(210,8));            // sustained ~125 Hz
    assert(feed(260,16.67));        // 60 Hz cap is stable
    assert(!feed(52,33));           // recover on a slow scene
    assert(feed(340,8));
    assert(!feed(1,8,false));       // plugged back in
    assert(feed(210,8));
    assert(!feed(1,300));           // idle break
    assert(!feed(1,-1));            // clock discontinuity
    for (int mode : {0,1,2,3,4}) {
        assert(!hexen::fast_capture(mode,false,true,false));
        assert(!hexen::fast_capture(mode,false,false,true));
    }
    hexen::SyncWork work;
    work.add(0,500);
    assert(work.mean_ms()==0 && work.hz(500)==0 && work.mean_gop()==0);
    work.add(30,600);  // both passes
    work.add(20,400);  // pass one cached
    work.add(0,600);   // both cached
    assert(work.hz(500)==4 && work.mean_ms()==25 && work.mean_gop()==500);
    hexen::DeliveryWindow rates;
    assert(!rates.observe(1,true,true,true,1,true));    // stale publication
    assert(!rates.observe(101,true,true,false,1,true)); // first accepted use
    assert(!rates.observe(201,true,true,false,1,true)); // repeated display
    assert(!rates.observe(301,true,false,false,2,true));// not presented
    assert(!rates.observe(401,true,true,false,2,false));// cached computation
    assert(rates.observe(501,true,true,false,3,true));
    assert(rates.fps==10 && rates.fresh_hz==4 && rates.rejected_pct==20);
    assert(rates.observe(1001,true,true,false,3,true));
    assert(rates.fps==2 && rates.fresh_hz==0 && rates.rejected_pct==0);
    assert(!rates.observe(1101,false,true,false,0,true)); // Sync restarts window
    assert(rates.observe(1601,false,true,false,0,true));
    assert(rates.fresh_hz==4);
    assert(!rates.observe(2601,false,true,false,0,true));
    assert(rates.fps==0 && rates.fresh_hz==0);
    hexen::SlowCapture slow;
    assert(slow.remaining(0)==0);
    for(int i=1;i<=25;++i) {
        slow.capture(i*8.);
        assert(slow.remaining(i*8.+1)==0);
    }
    for(int i=1;i<=8;++i) slow.capture(200.+35*i);
    assert(slow.remaining(480.)==25);
    assert(slow.remaining(487.2)==18);
    assert(slow.remaining(505.)==0);
    assert(slow.remaining(479.)==0);
    for(int i=1;i<=8;++i) slow.capture(480.+16*i);
    assert(slow.remaining(609.)==0);
    slow.capture(1000.);
    assert(slow.remaining(1001.)==0);
    hexen::RejectionHistory cuts;
    assert(!cuts.observe(false));
    assert(!cuts.observe(false));
    assert(cuts.observe(false));
    assert(cuts.observe(true));
    for (int i=0;i<12;++i) cuts.observe(true);
    assert(!cuts.active);
    hexen::CorrectionCadence c;
    c.work=30;
    for (int i=1;i<=4;++i) {
        c.submitted(i,16.67*i,7);
        if (i<4) assert(c.wait_ms(i+1,16.67*(i+1),7,c.capture+30)==0);
    }
    const double stamp=16.67*5;
    assert(c.wait_ms(5,stamp,7,97)>3 && c.wait_ms(5,stamp,7,97)<=5.5);
    assert(c.wait_ms(6,stamp,7,97)==0);
    assert(c.wait_ms(5,stamp,8,97)==0);
    assert(c.wait_ms(5,stamp,7,110)==0);
    c.work=14;
    assert(c.wait_ms(5,stamp,7,97)==0);
    c.work=42;
    assert(c.wait_ms(5,stamp,7,97)==0);
    c.work=30;
    c.cooldown=2;
    assert(c.wait_ms(5,stamp,7,97)==0);
    c.submitted(6,100.0,7);
    assert(c.stable>=3);
    c.submitted(7,180,7);
    assert(!c.stable);
    c.submitted(8,196,8);
    assert(!c.stable);
    // 30 ms service on a 120 Hz input. Just under four frame intervals.
    hexen::CorrectionCadence prediction;
    for(int i=1;i<=5;++i) {
        prediction.submitted(i*4,i*4*8.33,8,true);
        prediction.work=30.1;
        prediction.completed(prediction.work,.4);
    }
    const double queued=23*8.33;
    auto delay=[&] {return prediction.predicted_wait_ms(23,queued,8,queued+5.4);};
    assert(delay()>3 && delay()<=5.5);
    assert(prediction.predicted_wait_ms(23,queued,9,queued+5.4)==0); // new preset
    assert(prediction.predicted_wait_ms(23,queued+1.5,8,queued+5.4)==0); // source jitter
    assert(prediction.predicted_wait_ms(23,queued,8,queued+9)==0); // missed boundary
    prediction.waited(4,true);
    assert(delay()==0); // credit exhausted
    prediction.completed(30.1,.4);
    assert(delay()==0); // 4.01 ms credit is still below the 4.13 ms timeout
    prediction.completed(30.1,.4);
    assert(delay()>0);
    prediction.deviation=1.5;
    assert(delay()==0);
    prediction.deviation=0;
    prediction.preparation=2.9;
    assert(delay()==0);
    prediction.preparation=.4;
    prediction.waited(.2,false);
    assert(delay()==0 && prediction.cooldown>0);
    prediction.submitted(30,300,8,true);
    assert(!prediction.stable && !prediction.samples && !prediction.credit);
    hexen::CorrectionCadence two;
    for(int i=1;i<=6;++i) {
        two.submitted(2*i,2*i*16.67,8,true);
        two.work=30;
        two.completed(30,.3);
    }
    assert(two.predicted_wait_ms(13,13*16.67,8,12*16.67+30)==0);
    // Service at 38 ms on a 72 Hz input cannot sustain 30/s when locked.
    hexen::CorrectionCadence below;
    for(int i=1;i<=6;++i) {
        below.submitted(3*i,3*i*13.89,8,true);
        below.work=38;
        below.completed(38,.3);
    }
    assert(below.predicted_wait_ms(20,20*13.89,8,18*13.89+38)==0);
    hexen::CorrectionCadence slow_graph;
    for (int i=1;i<=5;++i)
        slow_graph.submitted(i*4,i*4*8.33,8,true);
    slow_graph.work=30.1;
    const double t=23*8.33;
    assert(slow_graph.fresh_wait_ms(23,t,8,t+5.4)>3);
    assert(slow_graph.fresh_wait_ms(23,t,8,t+5.4)<=5.5);
    assert(slow_graph.fresh_wait_ms(23,t,8,t+9)==0);
    assert(slow_graph.fresh_wait_ms(23,t,9,t+5)==0);
    assert(slow_graph.fresh_wait_ms(23,t+2,8,t+6)==0);
    assert(slow_graph.fresh_wait_ms(22,t,8,t+6)==0);
    assert(slow_graph.fresh_wait_ms(23,t,8,t)==0);
    slow_graph.work=26;
    assert(slow_graph.fresh_wait_ms(23,t,8,t+5)==0);
    slow_graph.work=30;
    slow_graph.cooldown=2;
    assert(slow_graph.fresh_wait_ms(23,t,8,t+5)==0);
    slow_graph.submitted(29,29*8.33,8,true);
    assert(!slow_graph.stable);
}
""")
            subprocess.run([compiler,"-std=c++17","-static" if os.name=="nt" else "-O2",
                            "-Inative",source,"-o",exe],check=True,timeout=60)
            subprocess.run([exe],check=True,timeout=20)
