import unittest
from types import SimpleNamespace
from unittest.mock import patch

from scripts import async_duel
from scripts.async_schedules import pacing_stats, WGC_TRIALS, ZERO_MODES, BATCH_MODES, PACK_MODES

from scripts.async_duel_report import (helper_stats, mirrored_results, elapsed_stages, mailbox_qualified, fence_stages, timed_budget, comparison_html, display_events, display_gaps, display_coverage, burst_counts, gpu_stages, workload, pickup_stats,
                                       draw_rate, selection_stats, selection_window)


class AsyncDuels(unittest.TestCase):
    def test_game_clock_gap_requires_distinct_live_callbacks(self):
        from scripts.async_duel_report import game_clock_gap
        self.assertIsNone(game_clock_gap([1,2],[[1010]]*12))
        self.assertIsNone(game_clock_gap([1,1.1],[[1010+i] for i in range(8)]))
        self.assertEqual(game_clock_gap([1,2],[[1010+i] for i in range(8)]),
                         dict(gap_ms=1000,callbacks=8))

    def test_camera_acceptance_accounting(self):
        slip=dict(samples=3,comparable=2,phase_matches=5,fused_guides=2,
                  base_votes=[2]+[0]*14+[1],votes=[1]+[0]*9+[1]+[0]*4+[1])
        def check(mode="dx12-framewarp-camera",**updates):
            async_duel.check_camera_votes(mode,dict(warp_phase=True,warp_fuse=True,
                                                    hybrid=dict(slip=dict(slip,**updates))))
        check()
        async_duel.check_camera_votes("dx12-framewarp",dict(warp_phase=False,warp_fuse=True,
            hybrid=dict(slip=dict(slip,phase_matches=0,votes=slip["base_votes"]))))
        for bad in (dict(comparable=1),dict(fused_guides=4),dict(phase_matches=46),
                    dict(votes=[1]+[0]*9+[2]+[0]*5),dict(mode="dx12-framewarp-phase")):
            with self.assertRaises(ValueError):
                check(**bad)

    def test_region_losses_conserve_comparable_history(self):
        s=dict(samples=3,comparable=1,phase_matches=0,fused_guides=2,stable=7,
               base_votes=[3]+[0]*15,votes=[3]+[0]*15,intervals=[1,0,1,0,1],
               region_loss=[8]+[0]*10+[7])
        def check(**updates):
            async_duel.check_camera_votes("dx12-framewarp-ring",dict(warp_ring=True,
                warp_fuse=True,warp_phase=False,hybrid=dict(slip=dict(s,**updates))))
        check()
        for bad in (dict(stable=8),dict(intervals=[1,0,0,0,2]),dict(protected_slots=1),
                    dict(region_loss=[7]+[0]*10+[7])):
            with self.assertRaises(ValueError):
                check(**bad)

    def test_shadow_clock_cannot_claim_unverified_recoveries(self):
        s=dict(samples=4,comparable=4,stable=40,base_votes=[2]+[0]*9+[2]+[0]*5,
               intervals=[0,0,0,0,4],region_loss=[20]+[0]*10+[40],
               clock_probe=[4,2,2,1,10,7,1,1,2,1])
        clock=async_duel.camera_stats(s,shadow=True)["clock"]
        self.assertEqual((clock["both"],clock["timed_only"],clock["equal_only"],clock["neither"]),(1,1,1,1))
        for i,v in ((1,3),(3,3),(4,21),(7,2),(9,0)):
            counts=s["clock_probe"].copy()
            counts[i]=v
            with self.assertRaises(ValueError):
                async_duel.camera_stats(dict(s,clock_probe=counts),shadow=True)

    def test_tracks_require_current_reverse_support(self):
        s=dict(samples=5,comparable=3,stable=27,stable_fields=1,phase_matches=0,
               fused_guides=5,intervals=[1,0,1,0,3],region_loss=[18]+[0]*10+[27],
               base_votes=[5]+[0]*15,votes=[3]+[0]*9+[2]+[0]*5,layer_fields=2,
               tracks=[4,30,3,2,22,20,2])
        def check(slip):
            for suffix in ("","-eco","-irq"):
                async_duel.check_camera_votes("dx12-framewarp-tracks"+suffix,dict(warp_tracks=True,
                    warp_fuse=True,warp_phase=False,hybrid=dict(slip=slip)))
        check(s)
        for i,v in ((0,76),(1,29),(2,4),(3,1),(4,31),(5,19),(6,3)):
            counts=s["tracks"].copy()
            counts[i]=v
            with self.assertRaises(ValueError):
                check(dict(s,tracks=counts))

    def test_perspective_only_counts_verified_new_fields(self):
        s=dict(samples=4,comparable=2,stable=22,stable_fields=2,phase_matches=0,
               fused_guides=4,intervals=[1,0,1,0,2],region_loss=[8]+[0]*10+[22],
               base_votes=[4]+[0]*15,votes=[3]+[0]*9+[1]+[0]*5,layer_fields=1,
               tracks=[0]*7,acceleration=[0]*8,lens=[2,1,8,7,3,10,1],
               observer_lens=[0]*7,lens_calls=[],lens_indices=[])
        def check(**changes):
            async_duel.check_camera_votes("dx12-framewarp-tracks-perspective",dict(
                warp_tracks=True,warp_accel=True,warp_perspective=True,warp_fuse=True,
                warp_phase=False,hybrid=dict(slip=dict(s,**changes))))
        check()
        for counts in ([2,1,8,7,2,10,1],[2,1,8,7,3,9,1],[2,1,8,7,3,10,0]):
            with self.assertRaises(ValueError):
                check(lens=counts)
        with self.assertRaises(ValueError):
            check(observer_lens=s["lens"],lens_indices=[0])
        def depth(counts):
            slip=dict(s,lens=[2,0,0,0,0,0,0],live_scaled=counts,depth_calls=[],depth_tags=[],
                      scaled=[0]*4,rigid_peak=[0]*16,scaled_peak=[0]*16)
            async_duel.check_camera_votes("dx12-framewarp-tracks-depth",dict(
                warp_tracks=True,warp_accel=True,warp_perspective=True,warp_depth=True,
                warp_fuse=True,warp_phase=False,hybrid=dict(slip=slip)))
        depth([1,10,10,1])
        for bad in ([1,10,11,1],[0,0,0,1],[1,16,10,1],[1,10,10,0]):
            with self.assertRaises(ValueError):
                depth(bad)

    def test_acceleration_conserves_fields_and_polling(self):
        s=dict(samples=6,comparable=4,stable=19,stable_fields=0,phase_matches=0,
               fused_guides=6,intervals=[1,0,1,0,4],region_loss=[41]+[0]*10+[19],
               base_votes=[6]+[0]*15,votes=[4]+[0]*9+[2]+[0]*5,layer_fields=2,
               tracks=[1,5,0,0,0,0,0],acceleration=[3,18,20,2,21,20,1,1])
        def check(slip,counts):
            async_duel.check_camera_votes("dx12-framewarp-tracks-both",dict(warp_tracks=True,
                warp_accel=True,warp_poll=True,poll_counts=counts,
                warp_fuse=True,warp_phase=False,hybrid=dict(slip=slip)))
        check(s,[6,5,1,0])
        session=dict(warp_tracks=True,warp_accel=True,warp_fuse=True,warp_phase=False,warp_retry=True)
        def retry(attempts,matches):
            async_duel.check_camera_votes("dx12-framewarp-tracks-retry",dict(session,
                hybrid=dict(slip=dict(s,prepared_fills=2,confirmation_retries=attempts,retry_matches=matches))))
        retry(2,1)
        for a,b in ((3,1),(1,2),(0,-1)):
            with self.assertRaises(ValueError):
                retry(a,b)
        for i,v in ((0,5),(1,46),(3,1),(4,31),(5,19),(6,0),(7,2)):
            a=s["acceleration"].copy()
            a[i]=v
            with self.assertRaises(ValueError):
                check(dict(s,acceleration=a),[6,5,1,0])
        for bad in ([1,1,0,1],[1,1,3,0],[0,0,0,0]):
            with self.assertRaises(ValueError):
                check(s,bad)

    def test_layer_recovery_needs_stable_evidence(self):
        s=dict(samples=3,comparable=2,phase_matches=0,fused_guides=3,
               base_votes=[1]+[0]*7+[1]+[0]*6+[1],votes=[1]+[0]*9+[1]+[0]*4+[1],
               stable_fields=2,layer_fields=1)
        def check(**updates):
            async_duel.check_camera_votes("dx12-framewarp-layers",dict(warp_layers=True,
                warp_fuse=True,warp_phase=False,hybrid=dict(slip=dict(s,**updates))))
        check()
        for bad in (dict(stable_fields=1),dict(layer_fields=2),dict(phase_matches=1)):
            with self.assertRaises(ValueError):
                check(**bad)

    def test_reverse_recovery_needs_a_verified_neighborhood(self):
        s=dict(samples=1,comparable=1,phase_matches=0,fused_guides=1,
               base_votes=[0]*8+[1]+[0]*7,votes=[0]*10+[1]+[0]*5,
               stable_fields=1,layer_fields=1,reverse_fields=1,inverse_checks=4,inverse_valid=3)
        def check(**updates):
            async_duel.check_camera_votes("dx12-framewarp-parallax",dict(warp_layers=True,
                warp_parallax=True,warp_fuse=True,warp_phase=False,hybrid=dict(slip=dict(s,**updates))))
        check()
        for bad in (dict(inverse_valid=2),dict(inverse_checks=2),dict(reverse_fields=2)):
            with self.assertRaises(ValueError):
                check(**bad)

    def test_worker_and_timer_counters(self):
        s=dict(quiet_worker=True, quiet_present=True, proxy_batches=500, inline_batches=200,
               worker_wakes=280, merged_waits=25, precision_waits=30)
        self.assertEqual(helper_stats(s)["dispatched"],300)
        for invalid in (dict(quiet_worker=False),dict(quiet_present=False),dict(worker_wakes=-1),
                        dict(inline_batches=501)):
            with self.assertRaises(ValueError):
                helper_stats(dict(s,**invalid))

    def setUp(self):
        self.calls=[(100*i,100*i+10) for i in range(40)]
        self.rows=[dict(pid="1",qpc_frequency="1000",present_start_qpc=str(t+4),
                        swap_chain_index="1",dropped="0",present_mode="8",
                        until_displayed_ms="12.5") for t,_ in self.calls]

    def test_fence_preparation_counts_wait_and_reuse_separately(self):
        from scripts.async_duel_report import fence_pack_stats
        counts=dict(queries=12,pending=6,resumed=4,retired=10,prepared=8,hits=7,ms=.32)
        out=fence_pack_stats(counts)
        self.assertEqual(out["unused"],1)
        self.assertAlmostEqual(out["mean_us"],40)
        self.assertIsNone(fence_pack_stats(dict(counts,prepared=0,hits=0,ms=0))["mean_us"])
        observed=dict(counts,room_4ms=5,recovered_4ms=2,wakes=[[10,11,12]])
        self.assertEqual(fence_pack_stats(observed)["publication_to_wake_ms"]["p50"],2)
        for invalid in (dict(recovered_4ms=6),dict(wakes=[[10,12,11]])):
            with self.assertRaises(ValueError):
                fence_pack_stats(dict(observed,**invalid))
        for invalid in (dict(hits=9),dict(resumed=7),dict(retired=11),
                        dict(prepared=11),dict(ms=float("nan"))):
            with self.assertRaises(ValueError):
                fence_pack_stats(dict(counts,**invalid))

    def test_motion_admission_does_not_credit_unscored_skips(self):
        from scripts.async_duel_report import motion_admission
        rows=[[16,12,8,1,1,2],[0,0,0,0,0,8],[1,1,1,0,1,2],[64,64,64,1,0,1],
              [2,1,0,0,-1,8],[12,4,3,1,-2,3]]
        history=dict(suitability=rows,unknown=1,starts=6,idle_history=3,history_us=7,motion_probes=2)
        observe=dict(history,suitability=rows[:4]+rows[-1:],idle_history=0,history_us=0,motion_probes=0)
        stats=motion_admission(observe,1)
        for key in ("pass","reject","miss","false_alarm","pending","unknown"):
            self.assertEqual(stats[key],1)
        self.assertEqual(stats["skipped"],0)
        active=dict(history,suitability=rows[:1]+rows[3:],starts=4)
        stats=motion_admission(active,3)
        self.assertEqual((stats["skipped"],stats["reject"],stats["miss"]),(1,0,0))
        for policy,bad in ((1,active),(2,active),(3,dict(active,starts=7)),(2,observe),
                           (3,dict(active,motion_probes=5)),(3,dict(active,history_us=-1)),
                           (3,dict(active,suitability=active["suitability"][:-1]+[[2,4,0,1,1,5]]))):
            with self.assertRaises(ValueError):
                motion_admission(bad,policy)

    def test_consensus_uses_two_intervals_and_separates_skipped_candidates(self):
        from scripts.async_duel_report import motion_admission
        sample=[80,40,10,1,1,25,4,3]
        other=[60,20,10,0,0,50,3,1]
        history=dict(suitability=[sample,other],unknown=0,starts=2,idle_history=0,history_us=0,motion_probes=0)
        agreement=motion_admission(history,4)["agreement"]
        self.assertEqual(agreement["spatial"]["pass"],[0,0,0,0,1])
        self.assertEqual(agreement["temporal"]["fail"],[0,1,0,0,0])
        skipped=other[:4]+[-1]+other[5:]
        active=dict(history,starts=1,suitability=[sample,skipped])
        stats=motion_admission(active,5)
        self.assertEqual(stats["agreement"]["temporal"]["skipped"],[0,1,0,0,0])
        self.assertEqual(stats["reject"],0)
        for invalid in ([],[1,2],[5,1],[3,-1],[3,2.5],[2,1,1]):
            with self.assertRaises(ValueError):
                motion_admission(dict(history,suitability=[sample,other[:6]+invalid]),4)
        with self.assertRaises(ValueError):
            motion_admission(active,4)
        with self.assertRaises(ValueError):
            motion_admission(dict(active,suitability=[sample,skipped[:6]+[3,2]]),5)

    def test_motion_support_timing_excludes_skips_and_ambiguous_markers(self):
        from scripts.async_duel_report import motion_admission
        valid=[80,40,10,1,1,25,4,3]
        skip=[60,20,10,0,-1,50,3,1]
        history=dict(suitability=[valid,skip,valid,valid],unknown=0,starts=3,idle_history=0,
                     history_us=0,motion_probes=0,timing=[[1,6,1,8,.1,5,2,1],[4,1,6,8,.1,5,2,1],
                                                          [5,5,1,8,.1,5,2,1]])
        self.assertEqual(motion_admission(history,5)["support_timing"],
                         dict(ready=0,expired=3,interrupted=0,queued_late=1,finished_late=1))
        history["timing"].pop()
        self.assertIsNone(motion_admission(history,5)["support_timing"])

    def test_randomized_three_way_blocks(self):
        from scripts.async_schedules import randomized_blocks
        for seed in range(12):
            a,b=randomized_blocks(["a","b","c"],seed)
            self.assertEqual([a,b],randomized_blocks(["a","b","c"],seed))
            self.assertEqual(sorted(a),sorted(b))
            self.assertNotEqual(a[-1],b[0])
            self.assertTrue(all(x!=y for x,y in zip(a,b)))
        with self.assertRaises(ValueError):
            randomized_blocks(["a","b","a"],42)

    def test_paired_field_diagnostics(self):
        from scripts.async_duel_report import field_comparison
        def votes(i,approved):
            n=12 if approved else 2
            return [i,1024,48,40,n,n,n,n,0,0,0,2]
        h=dict(support=[votes(i,i%2) for i in range(4)],
               original=[votes(i,i>=2) for i in range(4)],
               timing=[[i,0,1,1,0,0,0,0] for i in range(4)],
               stages=[[i,1,1,i%2] for i in range(4)])
        self.assertEqual(field_comparison(h),dict(both=1,neither=1,compact_only=1,regional_only=1,
                         attempts=4,regional_votes=28,compact_votes=28))
        h["original"][0][0]=4
        with self.assertRaises(ValueError):
            field_comparison(h)
        h["original"].pop(0)
        with self.assertRaises(ValueError):
            field_comparison(h)

    def test_camera_guidance_only_counts_wide_approved_and_timely(self):
        from scripts.async_duel_report import camera_guidance
        h=dict(camera=[[i,3,80,55,50,4,dx,0,0,1] for i,dx in enumerate([8,10,-40,64])],
               stages=[[i,1,1,int(i!=2)] for i in range(4)],
               timing=[[i,1,2,3,.01,8,3,int(i==1)] for i in range(4)])
        self.assertEqual(camera_guidance(h),dict(attempts=4,enhanced=4,confident=4,
                         guided=3,outside=2,guided_pass=2,guided_ready=1))
        for col,value in ((0,4),(1,5),(4,5),(5,2),(6,129),(7,-49),(9,0)):
            row=h["camera"][0]
            h["camera"][0]=row.copy()
            h["camera"][0][col]=value
            with self.assertRaises(ValueError):
                camera_guidance(h)
            h["camera"][0]=row
        h["camera"].pop()
        with self.assertRaises(ValueError):
            camera_guidance(h)

    def test_known_camera_direction_and_local_distractor(self):
        row=[1,3,96,96,96,4,-40,0,0,1]
        h=dict(camera=[row],original_camera=[row.copy()])
        async_duel.check_camera_fixture(h,17)
        for load in (11,14,18):
            with self.assertRaises(ValueError):
                async_duel.check_camera_fixture(h,load)
        row[6]=8
        with self.assertRaises(ValueError):
            async_duel.check_camera_fixture(h,17)

    def test_paired_motion_excludes_partial_enhancement_and_checks_counts(self):
        from scripts.async_duel_report import paired_motion
        from copy import deepcopy
        rows=[[i,64,4,4,4,4,4,4,4,0,0,2] for i in (1,2)]
        raw=[[i,64,4,4,4,4,3,3,4,0,0,2] for i in (1,2)]
        reasons=[[i,4,60]+[0]*13+[60]+[0]*5 for i in (1,2)]
        camera=[[i,i+1,36,32,24,4,-40,0,0,1] for i in (1,2)]
        h=dict(support=rows,hierarchy=rows,reasons=reasons,camera=camera,
               original=raw,original_wide=raw,original_reasons=reasons,original_camera=camera,
               stages=[[i,0,1,1] for i in (1,2)],timing=[[i,0,1,2,.01,8,3,0] for i in (1,2)])
        result=paired_motion(h)
        self.assertEqual(result["totals"],dict(attempts=2,paired=1,original_only=0,
                                              enhanced_only=1,both_camera=1,agree=1))
        self.assertEqual(result["original"]["outside"],1)
        self.assertEqual(result["enhanced"]["wide_small_seed"],60)
        swap=dict(h,original=rows,original_wide=rows,support=raw,hierarchy=raw,
                  stages=[[i,0,1,0] for i in (1,2)])
        for code,key in enumerate(("original_ready","original_expired","original_interrupted")):
            swap["timing"][1][-1]=code
            self.assertEqual(paired_motion(swap)["totals"][key],1)
        for field,index in (("original_camera",0),("camera",4),("reasons",2),("original_reasons",16)):
            bad=deepcopy(h)
            bad[field]=deepcopy(bad[field])
            bad[field][1][index]=0
            with self.assertRaises(ValueError):
                paired_motion(bad)

    def test_hierarchy_scores_only_new_same_frame_support(self):
        from scripts.async_duel_report import hierarchy_shadow
        samples=[[i,400,15,14,10,11,8,4,10,2,0,2] for i in range(1,4)]
        wide=[[i,400,40,30,24,25,18,13,24,3,15,2] for i in range(1,4)]
        h=dict(support=samples,hierarchy=wide,stages=[[i,0,1,0] for i in range(1,4)],
               timing=[[i,0,1,2,.01,8,3,i-1] for i in range(1,4)])
        c=hierarchy_shadow(h)["counts"]
        self.assertEqual([c[k] for k in ("attempts","original","candidate","ready","expired","interrupted")],
                         [3,0,3,1,1,1])
        self.assertEqual([c[k] for k in ("matches","strong","exact","changed")],[75,48,42,30])
        wide[1][6]=7
        with self.assertRaises(ValueError):
            hierarchy_shadow(h)
        wide.pop()
        with self.assertRaises(ValueError):
            hierarchy_shadow(h)

    def test_motion_support_agrees_with_both_gpu_acceptance_rules(self):
        from scripts.async_duel_report import warp_support
        h=dict(support=[[1,400,32,25,19,22,12,12,16,4,1,2],
                        [2,400,40,29,23,26,20,8,20,2,4,3],
                        [3,400,50,45,30,37,19,11,14,12,0,0]],
               timing=[[n,0,1,2,.01,8,3,int(n==2)] for n in range(1,4)],
               stages=[[n,0,1,int(n!=3)] for n in range(1,4)])
        stats=warp_support(h)
        self.assertEqual(stats["pass"]["attempts"],2)
        self.assertEqual(stats["pass"]["ready"],1)
        self.assertEqual(stats["reject"]["forced"],1)
        self.assertEqual(stats["reject"]["near_pct"],9.25)
        self.assertEqual(stats["reject"]["possible_ready"],1)
        h["support"][2][5]=30
        self.assertEqual(warp_support(h)["reject"]["possible_ready"],0)
        h["support"][2][7]=12
        with self.assertRaises(ValueError):
            warp_support(h)
        h["support"].pop()
        with self.assertRaises(ValueError):
            warp_support(h)

    def test_real_draw_scoring_uses_only_actual_submissions(self):
        from scripts.async_duel_report import warp_draw
        h=dict(draws=[[1,1,2,.5,8,3,0],[2,10,3,1,5,7,1],[3,3,3,1,6,4,3],
                      [4,1,2,.2,-.1,2,4],[5,-1,-1,-1,6,0,-1]],
               starts=3,timing=[[1,.3,1,2,.1,7,3,0],[2,6,2,9,.1,4,3,1]],
               predictions=[[1,1,.1,.5,15,20]])
        c=warp_draw(h,1)["counts"]
        self.assertEqual([c[k] for k in ("allow_ready","allow_fills","risk_expired","unknown_missing",
                                         "source","deadline")],[1]*6)
        with self.assertRaises(ValueError):
            warp_draw(h,2)
        h["draws"][1][-1]=2
        with self.assertRaises(ValueError):
            warp_draw(h,2)
        h.update(starts=2,timing=h["timing"][:1])
        self.assertEqual(warp_draw(h,2)["counts"]["veto"],1)
        h["draws"][0][1]=-2
        with self.assertRaises(ValueError):
            warp_draw(h,2)

    def test_draw_budget_rejects_stale_or_unmatched_measurements(self):
        from scripts.async_duel_report import warp_draw
        h=dict(draws=[[3,13,1,.5,8,10,1],[8,10,1,1,12,10,0]],starts=2,
               timing=[[3,14,2,17,.01,8,3,1],[8,1,2,4,.01,12,3,0]],predictions=[])
        self.assertEqual(warp_draw(h,3)["counts"]["risk_expired"],1)
        h["timing"][0][0]=4
        with self.assertRaises(ValueError):
            warp_draw(h,3)
        h["timing"]=h["timing"][1:]
        h["starts"]=1
        h["draws"][0][-1]=2
        self.assertEqual(warp_draw(h,4)["counts"]["veto"],1)
        with self.assertRaises(ValueError):
            warp_draw(h,3)

    def test_queue_probe_only_scores_matched_submissions(self):
        from scripts.async_duel_report import warp_probe
        h=dict(queue_probes=[[1,7,25,.5,.4,0],[2,8,40,1,9,1],[3,10,12,1,2,3],
                             [4,1,20,2,-1,4],[5,5,20,.3,-2,5]],
               probe_busy=0,probe_bypass=0,starts=2,
               timing=[[1,.4,1,2,.1,5,3,0],[2,7,2,10,.1,6,3,1]],predictions=[[1,1,.1,.5,15,20]])
        r=warp_probe(h,5)
        self.assertEqual((r["invalid"],r["unretired"],r["motion"],r["source"],r["deadline"]),(1,1,1,1,1))
        self.assertEqual(r["scored"]["pending"]["queued_late"],1)
        self.assertEqual(r["scored"]["clear"]["submitted_fill"],1)
        with self.assertRaises(ValueError):
            warp_probe(h,2)
        h["queue_probes"][1][-1]=2
        with self.assertRaises(ValueError):
            warp_probe(h,4)
        h.update(starts=1,timing=h["timing"][:1])
        self.assertEqual(warp_probe(h,4)["veto"],1)

    def test_probe_cancellation_has_no_motion_verdict(self):
        from scripts.async_duel_report import motion_admission
        h=dict(suitability=[[30,20,10,1,-3,50,3,2],[30,20,10,1,1,50,3,2]],
               unknown=0,starts=1,idle_history=0,history_us=0,motion_probes=0,
               queue_probes=[[1,7,25,1,2,2]],timing=[[2,.4,1,2,.1,5,3,0]])
        score=motion_admission(h,6)
        self.assertEqual((score["canceled"],score["skipped"],score["support_timing"]["ready"]),(1,0,1))
        with self.assertRaises(ValueError):
            motion_admission(h,5)

    def test_stage_profile_joins_expired_work_and_distinguishes_indirect_veto(self):
        from scripts.async_duel_report import warp_stages
        rows=[[1,0,1,0,1,2,1,0,0],[2,1,2,1,1,2,1,4,0],[3,0,0,1,1,2,0,5,0]]
        timing=[[1,7,4,12,.1,5,3,1],[2,1,8,10,.1,6,3,1],[3,1,8,10,.1,4,3,1]]
        result=warp_stages(dict(stages=rows,timing=timing))
        self.assertEqual(result["missed"],dict(queue=1,resolve=1,uncertain=1))
        self.assertEqual(result["supported_missed"],dict(resolve=1,uncertain=1))
        self.assertEqual(result["groups"]["veto"]["n"],1)
        self.assertEqual(result["groups"]["rebuild"]["n"],2)
        self.assertEqual(result["longest"][0]["frame"],2)
        for invalid in (rows[:-1],rows[::-1],[rows[0][:3]+[1]+rows[0][4:]]+rows[1:]):
            with self.assertRaises(ValueError):
                warp_stages(dict(stages=invalid,timing=timing))
        timing[0][1]=-1
        rows[1][-1]=500
        self.assertEqual(warp_stages(dict(stages=rows,timing=timing))["invalid"],2)

    def test_warp_residence_includes_misses_without_counting_host_polling(self):
        from scripts.async_duel_report import warp_residence
        rows=[[1,.5,2,3,.01,7,4,0],[4,22,3,55,.01,15,4,1],
              [6,2,4,300,.02,9,4,2],[7,-1,3,8,.4,12,4,0]]
        result=warp_residence(dict(starts=5,timing=rows))
        self.assertEqual((result["invalid"],result["missing"]),(1,1))
        self.assertEqual(result["all"]["total_ms"]["p50"],6)
        self.assertEqual(result["expired"]["queue_over_budget"],1)
        self.assertEqual(result["interrupted"]["total_ms"]["p50"],6)
        for bad in (rows[::-1],[[1,9,3,2,.01,9,4,0]],[[1,float("nan"),1,3,0,9,4,0]]):
            with self.assertRaises(ValueError):
                warp_residence(dict(starts=5,timing=bad))

    def test_pending_warp_is_not_an_expired_dispatch(self):
        from scripts.async_duel_report import warp_attempts
        history=dict(starts=10,busy=7,late=8,static=1,predictions=[[],[],[]],
                     gates=dict(draw_wait=3,acquire=1,deadline=2,retirement=1,warp_wait=8,regional=1))
        self.assertEqual(warp_attempts(history),dict(pending=3,expired=5,interrupted=2,completed=3))
        for field,value in (("busy",2),("late",7),("starts",7),("static",3)):
            with self.assertRaises(ValueError):
                warp_attempts(dict(history,**{field:value}))

    def test_warp_counts_only_confirmed_and_ordered_display_events(self):
        from scripts.async_duel_report import warp_display
        fills=[[i+1,2,.6,.5,t+50,t+60] for i,(t,_) in enumerate(self.calls)]
        rows=self.rows+[dict(self.rows[0],present_start_qpc=str(row[4]+4)) for row in fills]
        def report():
            return warp_display(self.calls,fills,rows,1000,0,4000,20,4)
        ok=report()
        self.assertEqual((ok["real"],ok["fills"],ok["displayed_hz"]),(40,40,20))
        self.assertEqual(ok["soc_mj_per_display"],250)
        self.assertEqual(ok["gaps_ms"]["p95"],50)
        self.assertEqual(ok["bursts"],dict(intervals=79,short=0,long=0,paired=0))
        rows[-1]["dropped"]="1"
        self.assertIsNone(report()["soc_mj_per_display"])
        self.assertIsNone(report()["bursts"])
        rows.pop()
        self.assertFalse(report()["qualified"])
        fills[0][4]=5
        with self.assertRaises(ValueError):
            report()

    def test_bridge_timeline_distinguishes_queue_and_readback(self):
        from scripts.async_duel_report import dx_proxy_stages
        row=[1,1.25,1.5,17,1,2]
        stats=dx_proxy_stages([row]*5,8)
        self.assertEqual(stats["ready"],5)
        self.assertEqual(stats["ms"]["start"]["p50"],.25)
        self.assertEqual(stats["ms"]["tail"]["p95"],15)
        for bad in ([1,2,3,-1,0],[1,2,3,1,0,2],[2,1,3,1,0],[1,2,3,1,2],
                    [1,2,float("nan"),1,0]):
            with self.assertRaises(ValueError):
                dx_proxy_stages([bad],1)
        with self.assertRaises(ValueError):
            dx_proxy_stages([row],5)

    def test_cooperative_controls_dont_alias(self):
        from scripts.async_schedules import duel_jobs
        p=dict(modes=["dx12"],groups=[1,8],window=2,compare_unbounded=True)
        self.assertEqual([t[-1] for t in duel_jobs(p)],
                         ["dx12-g1-w0","dx12-g1-w2","dx12-g8-w0","dx12-g8-w2"])
        with self.assertRaises(ValueError):
            list(duel_jobs(dict(p,window=0)))

    def test_cooperative_only_on_generated_runs(self):
        import contextlib
        import io
        for opt in (["--window","2"],["--rate","50"],["--groups","1","1"],
                    ["--groups","1","8","--pid","12"],["--groups","2","--graphics","4"],
                    ["--groups","8","--verify"]):
            with self.subTest(opt=opt), patch("sys.argv",["async_duel","--modes","dx12",*opt]), \
                    contextlib.redirect_stderr(io.StringIO()),self.assertRaises(SystemExit):
                async_duel.main()

    def test_bridge_policies_use_the_direct_input_path(self):
        from scripts.async_schedules import BRIDGE, ZERO_CAPTURE, THREE_BUFFERS, ZERO_GPU
        for name,flags in BRIDGE.items():
            self.assertIn(name,ZERO_CAPTURE)
            self.assertNotIn(name,ZERO_GPU)
            self.assertIn(name,THREE_BUFFERS)
            self.assertEqual(name in PACK_MODES,"fuse" in flags)
            self.assertEqual(name.endswith("-time"),"dx-time" in flags)
            self.assertEqual("uma" in name,"dx-uma" in flags)
        self.assertEqual(BRIDGE["zero-dx12-uma-host"],("dx-uma","ring","tiled","host","fuse"))
        self.assertEqual(BRIDGE["zero-dx12-uma-host-wake"],("dx-uma","ring","tiled","host","fuse","dx-wake"))
        self.assertEqual(BRIDGE["zero-dx12-uma-compact-host"],("dx-uma","dx-compact","ring","tiled","host","fuse"))

    def test_dx12_and_wgc_priority_trials_contract(self):
        from scripts.async_schedules import DX12_MODES, DX12_TRIALS, THREE_BUFFERS, ZERO_GPU
        for key,flag in (("dx12-uma","--dx12-uma-proxy"),("dx12-ring","--dx12-grid-ring"),
                         ("dx12-host-grid","--dx12-host-grid"),("dx12-idskip","--identity-align-skip"),
                         ("dx12-slack","--slack-eco"),("dx12-slipstream","--pass1-slipstream")):
            self.assertIn(key,DX12_MODES)
            self.assertEqual(DX12_TRIALS[key],(flag,))
        for name in ("framewarp", "framewarp-fit", "framewarp-fence-fit",
                     "framewarp-eco", "framewarp-fit-eco", "fence", "fit", "fence-fit"):
            route="dx12-"+name
            self.assertIn(route, DX12_MODES)
            flags=DX12_TRIALS[route]
            self.assertEqual("--framewarp-auto" in flags, name.startswith("framewarp"))
            self.assertEqual("--dx12-fence-pack" in flags, "fence" in name)
            self.assertEqual("--dx12-draw-fit" in flags, "fit" in name)
            if "fit" in name or "fence" in name:
                self.assertIn("--dx12-grid-ring",flags)
        self.assertEqual(DX12_TRIALS["dx12-p1-combo"],
                         ("--dx12-uma-proxy","--dx12-host-grid","--identity-align-skip","--slack-eco"))
        self.assertEqual(WGC_TRIALS["zero-compute-host-skipsem"],("ring","tiled","host","skip-ready-sem"))
        self.assertEqual(WGC_TRIALS["zero-compute-host-highc"],("ring","tiled","host","high-compute"))
        self.assertEqual(WGC_TRIALS["zero-compute-host-p2"],("ring","tiled","host","fuse","skip-ready-sem","high-compute"))
        for mode in ("zero-compute-host-skipsem","zero-compute-host-highc","zero-compute-host-p2"):
            self.assertIn(mode,ZERO_GPU)
            self.assertIn(mode,THREE_BUFFERS)
        session=dict(
            vk_capture=False,vk_ahead=True,vk_on12=False,vk_zero=True,vk_hint=False,vk_split_input=False,
            vk_dx_compute=False,vk_ring=True,vk_tiled=True,vk_host=True,vk_fuse=True,
            vk_skip_ready_sem=True,vk_high_compute=True,vk_predict_present=False,vk_refresh=False,
            vk_batch=False,vk_trim=False,vk_smooth=False,vk_admit=False,vk_lane=2,wgc_buffers=3,
            live_stages_ms=dict(capture_buffers=3),
            hybrid_check=True,
            hybrid=dict(vulkan_frames=10,vk_gate=dict(grid_writes=5,grid_reuse=2,host_ms=1.2,grid_upload=5),
                        vk_direct=dict(frames=10,released=10,imports=2,peak=3,superseded=0,switches=0,lanes=[0,0,10])),
        )
        self.assertIsNone(pacing_stats(session,"zero-compute-host-p2"))
        for patch in (dict(vk_skip_ready_sem=False),dict(vk_high_compute=False)):
            with self.subTest(patch=patch),self.assertRaises(ValueError):
                pacing_stats(dict(session,**patch),"zero-compute-host-p2")

    def events(self,rows):
        return display_events(self.calls,rows,1000,0,4000)

    def test_display_coverage_accounts_for_holds_and_gaps(self):
        shown=[0,0,1,90,0,0,0,0,0,1]
        plain=[0]*10
        edits=[shown,shown,plain,shown,plain,shown]
        events={0:100,1:110,2:140,4:200,5:210}
        result=display_coverage(events,edits)
        self.assertEqual(result,dict(intervals=3,observed_ms=50,enhanced_ms=40,enhanced_pct=80,age_ms=30))
        self.assertIsNone(display_coverage({0:100,2:120},edits))
        self.assertIsNone(display_coverage({0:110,1:100},edits))
        with self.assertRaises(ValueError):
            display_coverage({0:80,1:90},edits)

    def test_independent_pickup_join(self):
        captures=[[0,0,t-2,t] for t,_ in self.calls]
        rows=[[99,101,102],[199,207,211],[299,301,305]]
        stats=pickup_stats(rows,captures,self.calls,1000,90,250)
        self.assertEqual((stats["delivered"], stats["before_return"]),(2,1))
        for broken in (rows[::-1],rows*2,[[195,201,202]],[[199,203,201]]):
            with self.assertRaises(ValueError):
                pickup_stats(broken,captures,self.calls,1000,0,4000)

    def test_selection_window_excludes_old_and_reused_publications(self):
        edits=[[0,12,1,0,0,0,0,9],[0,23,2,0,0,0,0,22],
               [0,34,2,0,0,0,0,22],[0,45,3,0,0,0,0,45]]
        stats=selection_window([10,20,30,40],edits,{0:1,1:2,3:3},{1:26})
        self.assertEqual((stats["gained"],stats["timed"]),(2,1))
        for early in ([10,20,30],[10,20,35,40]):
            with self.assertRaises(ValueError):
                selection_window(early,edits,{1:2},{})

    def test_late_offer_can_precede_final_draw(self):
        captures=[[0,0,t-10,t] for t,_ in self.calls]
        rows=[[92,95,97]]
        with self.assertRaises(ValueError):
            pickup_stats(rows,captures,self.calls,1000,0,4000)
        self.assertEqual(pickup_stats(rows,captures,self.calls,1000,0,4000,late=True)["delivered"],1)
        with self.assertRaises(ValueError):
            pickup_stats([[92,91,97]],captures,self.calls,1000,0,4000,late=True)

    def test_publication_overlap_counts_new_sequences_only(self):
        edits = [[0, t-1, seq, 0, 0, 0, 0, published]
                 for t,seq,published in [(0,0,0),(100,1,5),(200,1,5),(300,3,211)]]
        stats=selection_stats(edits,self.calls[:4],1000)
        self.assertEqual(stats["changed"],2)
        self.assertEqual(stats["published_during_previous_call"],1)
        self.assertEqual((stats["skipped"],stats["skipped_after_80ms"],stats["gaps_over_80ms"]),(1,1,3))
        with self.assertRaises(ValueError):
            selection_stats(edits[::-1],self.calls[:4],1000)

    def test_drawing_load_matches_scored_interval(self):
        load=dict(start=20,end=5020,hz=1000,chunks=1,checksum=3,batches=250)
        self.assertEqual(draw_rate(load,1,1000,100,4500),50)
        for change in (dict(start=101),dict(end=4499),dict(hz=999),dict(chunks=4),
                       dict(batches=0),dict(checksum=0)):
            with self.assertRaises(ValueError):
                draw_rate(dict(load,**change),1,1000,100,4500)

    def test_on_time_only(self):
        self.rows[8]["dropped"]="1"
        self.rows[10]["present_start_qpc"]="1012"
        records={}
        times,result=display_events(self.calls,self.rows,1000,0,4000,timed_records=records)
        self.assertEqual(records.keys(),times.keys())
        self.assertIs(records[7],self.rows[7])
        self.assertEqual(times[7],716.5)
        self.assertNotIn(8,times)
        self.assertNotIn(10,times)
        self.assertEqual(result["flagged"],1)
        self.assertEqual(result["timed"],38)

    def test_partial_stream_does_not_count_as_display(self):
        for events in (self.rows[:15], self.rows+[dict(r,swap_chain_index="3") for r in self.rows]):
            times,info=self.events(events)
            self.assertEqual(times,{})
            self.assertEqual(info["status"],"insufficient coverage")

    def test_game_never_has_resize_or_verification(self):
        for flag in (["--resize"],["--verify"],["--graphics","4"],["--source-interval","4"]):
            with patch("sys.argv", ["async_duel","--pid","45","--modes","vulkan",*flag]), \
                    patch("sys.stderr"), self.assertRaises(SystemExit):
                async_duel.main()

    def test_visible_cadence_requires_every_call(self):
        self.assertEqual(display_gaps({7:80,5:10,6:30},3),[20,50])
        self.assertEqual(display_gaps({5:10,7:80},3),[])
        self.assertEqual(display_gaps({5:30,6:30},2),[])
        self.assertEqual(display_gaps({5:30,6:10},2),[])
        self.assertEqual(burst_counts([81,12,9,80,11,91]),
                         dict(intervals=6,short=2,long=3,paired=2))

    def test_presentation_policy_validation(self):
        direct=dict(imports=3,frames=150,released=150,peak=3,lanes=[0,0,150],switches=0)
        meter=dict(opportunities=50,busy=30,timeouts=10,synced=6,sleep_ms=11,wait_ms=25,
                   samples=80,period_ms=8.333)
        hybrid=dict(vk_direct=direct,vulkan_frames=150,local_copies=0,vk_present=meter)
        row=dict(vk_zero=True,vk_ahead=True,vk_lane=2,hybrid=hybrid,hybrid_check=False,
                 wgc_buffers=3,live_stages_ms={"capture_buffers":3},vk_predict_present=True,vk_refresh=True)
        self.assertIsNone(pacing_stats(row,"zero-compute-sync"))
        for other in ("zero-compute","zero-compute-predict","zero-compute-refresh"):
            with self.assertRaises(ValueError):
                pacing_stats(row,other)
        for invalid in (dict(samples=0),dict(timeouts=31),dict(period_ms=0),dict(synced=51)):
            with self.assertRaises(ValueError):
                pacing_stats(dict(row,hybrid=dict(hybrid,vk_present=dict(meter,**invalid))),"zero-compute-sync")

    def test_priority_stays_in_generated_trials(self):
        with patch("sys.argv", ["async_duel","--pid","45","--modes","zero-gfx-high"]), \
                patch("sys.stderr"), self.assertRaises(SystemExit):
            async_duel.main()

    def test_mirrored_requires_both_complete_traces_and_pools_energy(self):
        def make(seconds,watt,fresh):
            return dict(events=dict(expected=40,timed=40,flagged=0,modes={"8":40}),
                        coverage=dict(intervals=39,observed_ms=1000*seconds,enhanced_ms=800*seconds),
                        bursts=dict(intervals=39,long=1,paired=1),timed_fresh=fresh,source_hz=120,
                        seconds=seconds,watts={"SOC":watt})
        runs={"0-zero-compute":make(2,10,10)}
        self.assertEqual(mirrored_results(runs),{})
        runs["1-zero-compute"]=last=make(3,20,30)
        def pooled():
            return mirrored_results(runs)["zero-compute"]
        self.assertEqual(pooled()["watts"],{"SOC":16})
        self.assertEqual(pooled()["timed_mj"],2000)
        self.assertEqual(pooled()["timed_hz"],8)
        self.assertEqual(pooled()["enhanced_pct"],80)
        self.assertEqual(pooled()["long"],2)
        def pacing(cadence,centered):
            return dict(qualified=True,transition_pacing=dict(cadence_band=cadence,real_frames=40,
                        intervals=39,fill_frames=10,paced_fills=centered))
        with patch.dict(runs["0-zero-compute"],slip_display=pacing("30->60",0)), \
                patch.dict(last,slip_display=pacing("30->60",8)):
            self.assertEqual(pooled()["framewarp"]["useful_displays_per_joule"],88/80)
            self.assertEqual(pooled()["framewarp"]["useful_hz"],88/5)
            last["slip_display"]=pacing("60->120",8)
            self.assertNotIn("framewarp",pooled())
        for valid in (True, False):
            with patch.dict(last,mode="dx12-slip-camera-steady-eco",slip_display=dict(qualified=valid)):
                self.assertEqual(pooled()["qualified"],valid)
        for mode in ("zero-compute-queue-fill","zero-compute-precheck-fill","zero-compute-precheck-fill-eco"):
            with patch.dict(last,mode=mode,warp_display=dict(qualified=False)):
                self.assertFalse(pooled()["qualified"])
        for bad in (dict(timed=39),dict(modes={"1":40}),dict(flagged=1)):
            with patch.dict(last["events"],bad):
                self.assertEqual(pooled(),{"qualified":False})
        del last["bursts"]
        self.assertFalse(pooled()["qualified"])

    def test_mailbox_needs_unbroken_mode_eight(self):
        quality=dict(expected=40,timed=40,flagged=0,modes={"8":40})
        self.assertTrue(mailbox_qualified(quality,[8]*39))
        self.assertFalse(mailbox_qualified(quality,[]))
        for updates in (dict(modes={"8":39,"3":1}),dict(timed=39),dict(flagged=1)):
            self.assertFalse(mailbox_qualified(dict(quality,**updates),[8]*39))

    def test_capture_gate_and_grid_routes_are_independent(self):
        self.assertTrue(set(WGC_TRIALS).issubset(ZERO_MODES))
        self.assertIn("zero-gfx-paired",BATCH_MODES)
        self.assertIn("zero-compute-tiled",PACK_MODES)
        self.assertIn("zero-compute-pulse-fuse-host",PACK_MODES)
        self.assertEqual(WGC_TRIALS["zero-compute-pulse-fuse-host"],
                         WGC_TRIALS["zero-compute-pulse-fuse"]+WGC_TRIALS["zero-compute-host"])
        direct=dict(imports=3,frames=90,released=90,peak=2,lanes=[0,0,90],switches=0)
        gate=dict(calls=90,drained=90,age=[.4]*70,invalid=20,skipped=10,wait_ms=25,
                  grid_writes=50,grid_reuse=40,grid_upload=0)
        hybrid=dict(vk_direct=direct,vulkan_frames=90,local_copies=0,vk_gate=gate)
        row=dict(vk_zero=True,vk_ahead=True,vk_lane=2,hybrid=hybrid,hybrid_check=False,
                 wgc_buffers=3,live_stages_ms={"capture_buffers":3})
        self.assertIsNone(pacing_stats(dict(row,vk_pre=True),"zero-compute-pre"))
        self.assertIsNone(pacing_stats(dict(row,vk_ring=True),"zero-compute-ring"))
        warp=dict(copies=0,history_draws=70,skipped=20,history_checks=0,predictions=[])
        dual=dict(row,vk_ring=True,vk_host=True,vk_tiled=True,vk_warp=1,vk_history_target=True,
                  hybrid=dict(hybrid,vk_warp=warp,vk_gate=dict(gate,host_ms=1,grid_upload=50)))
        self.assertIsNone(pacing_stats(dual,"zero-compute-target-shadow"))
        self.assertIsNone(pacing_stats(dict(dual,vk_warp=2),"zero-compute-target-fill"))
        gates=dict(clock=0,cadence=5,jitter=3,arrival=4,delay=0,fence=6,warmup=0,cooldown=2)
        def variable(**changes):
            data=dict(warp,starts=1,gates=gates,plan=[[40,30,39,.375,15]])
            data.update(changes)
            return dict(dual,vk_variable=True,hybrid=dict(dual["hybrid"],vk_warp=data))
        self.assertIsNone(pacing_stats(variable(),"zero-compute-variable-shadow"))
        self.assertIsNone(pacing_stats(dict(variable(),vk_warp=2),"zero-compute-variable-fill"))
        timed=dict(variable(),vk_warp=2,vk_warp_queue=1)
        scheduled=dict(timed,vk_warp_queue=2)
        def precheck(**updates):
            counters=dict(avoided=1,audits=0,prechecks=1,timing=[[1,.5,2,3,.01,7,4,0]])
            counters.update(updates)
            return dict(variable(**counters),vk_warp=2,vk_warp_queue=3)
        for i,suffix in enumerate(("observe","gate","idle","consensus-observe","consensus","coordinated"),1):
            route="zero-compute-motion-"+suffix+"-fill"
            self.assertIsNone(pacing_stats(dict(precheck(),vk_warp_predict=i),route))
            with self.assertRaises(ValueError):
                pacing_stats(precheck(),route)
        shadow=dict(precheck(stages=[[1,0,1,0,.1,.3,.1,0,0]]),vk_warp_predict=6,
                    vk_warp_stages=True,vk_warp_support=True,vk_warp_hierarchy=True)
        self.assertIsNone(pacing_stats(shadow,"zero-compute-hierarchy-shadow-fill"))
        capture=dict(shadow,vk_warp_hierarchy=False,vk_warp_capture=True)
        with self.assertRaises(ValueError):
            pacing_stats(capture,"zero-compute-capture-guide-fill")
        data=capture["hybrid"]["vk_warp"]
        capture["hybrid"]=dict(capture["hybrid"],vk_warp=dict(data,capture_guides=data["history_draws"]))
        self.assertIsNone(pacing_stats(capture,"zero-compute-capture-guide-fill"))
        field=dict(capture,vk_warp_field=True)
        with self.assertRaises(ValueError):
            pacing_stats(field,"zero-compute-field-fill")
        field["hybrid"]=dict(capture["hybrid"],vk_warp=dict(capture["hybrid"]["vk_warp"],capture_fields=2))
        self.assertIsNone(pacing_stats(field,"zero-compute-field-fill"))
        combined=dict(field,vk_field_adaptive=True,vk_field_cubic=True,vk_field_box=True)
        for suffix in ("","-eco"):
            self.assertIsNone(pacing_stats(combined,"zero-compute-field-combined-fill"+suffix))
        for suffix,flags in (("box",dict(vk_field_box=True)),
                             ("adaptive",dict(vk_field_adaptive=True)),
                             ("cubic",dict(vk_field_cubic=True)),
                             ("adaptive-cubic",dict(vk_field_cubic=True,vk_field_adaptive=True)),
                             ("adaptive-compare",dict(vk_field_compare=True,vk_field_adaptive=True))):
            mode=f"zero-compute-field-{suffix}-fill"
            self.assertIsNone(pacing_stats(dict(field,**flags),mode))
            with self.assertRaises(ValueError):
                pacing_stats(field,mode)
        with self.assertRaises(ValueError):
            pacing_stats(field,"zero-compute-field-latest-fill")
        self.assertIsNone(pacing_stats(dict(field,vk_latest_ready=True),"zero-compute-field-latest-fill"))
        lazy=dict(field,vk_field_lazy=True)
        data=dict(field["hybrid"]["vk_warp"],field_chances=2,capture_fields=0)
        data["field_deferred"]=data["starts"]
        lazy["hybrid"]=dict(field["hybrid"],vk_warp=data)
        self.assertIsNone(pacing_stats(lazy,"zero-compute-field-lazy-fill"))
        with self.assertRaises(ValueError):
            pacing_stats(lazy,"zero-compute-field-smart-fill")
        data["field_deferred"]-=1
        with self.assertRaises(ValueError):
            pacing_stats(lazy,"zero-compute-field-lazy-fill")
        guided=dict(capture,vk_warp_guided=True)
        self.assertIsNone(pacing_stats(guided,"zero-compute-camera-guide-fill"))
        with self.assertRaises(ValueError):
            pacing_stats(guided,"zero-compute-capture-guide-fill")
        with self.assertRaises(ValueError):
            pacing_stats(capture,"zero-compute-camera-guide-fill")
        self.assertIsNone(pacing_stats(dict(shadow,vk_warp_pair=True),"zero-compute-pair-shadow-fill"))
        with self.assertRaises(ValueError):
            pacing_stats(shadow,"zero-compute-pair-shadow-fill")
        with self.assertRaises(ValueError):
            pacing_stats(shadow,"zero-compute-motion-coordinated-support-fill")
        for policy,suffix in enumerate(("observe","gate","budget-observe","budget-gate"),1):
            trial=dict(precheck(),vk_warp_predict=6,vk_warp_draw=policy)
            self.assertIsNone(pacing_stats(trial,"zero-compute-draw-"+suffix+"-fill"))
            with self.assertRaises(ValueError):
                pacing_stats(trial,"zero-compute-motion-coordinated-fill")
        for policy,suffix in enumerate(("observe","gate","adaptive","early","early-observe"),1):
            trial=dict(precheck(),vk_warp_predict=6,vk_warp_probe=policy)
            self.assertIsNone(pacing_stats(trial,"zero-compute-probe-"+suffix+"-fill"))
            with self.assertRaises(ValueError):
                pacing_stats(trial,"zero-compute-motion-coordinated-fill")
        profiled=dict(precheck(stages=[[1,0,1,0,.1,.3,.1,0,0]]),vk_warp_stages=True)
        self.assertIsNone(pacing_stats(profiled,"zero-compute-precheck-stages-fill"))
        with self.assertRaises(ValueError):
            pacing_stats(profiled,"zero-compute-precheck-fill")
        suppressed=dict(precheck(gates=dict(gates,cooldown=0),idle_history=1,motion_cooldown=1),vk_warp_predict=6)
        self.assertIsNone(pacing_stats(suppressed,"zero-compute-motion-coordinated-fill"))
        self.assertIsNone(pacing_stats(dict(suppressed,vk_warp_patch=True),"zero-compute-motion-coordinated-patch-fill"))
        with self.assertRaises(ValueError):
            pacing_stats(suppressed,"zero-compute-motion-coordinated-patch-fill")
        with self.assertRaises(ValueError):
            pacing_stats(dict(suppressed,vk_warp_predict=5),"zero-compute-motion-consensus-fill")
        self.assertIsNone(pacing_stats(precheck(),"zero-compute-precheck-fill"))
        self.assertIsNone(pacing_stats(precheck(),"zero-compute-precheck-fill-eco"))
        self.assertIsNone(pacing_stats(precheck(prechecks=0,avoided=0),"zero-compute-precheck-fill"))
        for bad in (precheck(avoided=2),precheck(audits=1),precheck(timing=[]),scheduled):
            with self.assertRaises(ValueError):
                pacing_stats(bad,"zero-compute-precheck-fill")
        self.assertIsNone(pacing_stats(timed,"zero-compute-timed-fill"))
        self.assertIsNone(pacing_stats(scheduled,"zero-compute-queue-fill"))
        self.assertIsNone(pacing_stats(dict(scheduled,vk_warp=1),"zero-compute-queue-shadow"))
        with self.assertRaises(ValueError):
            pacing_stats(scheduled,"zero-compute-variable-fill")
        with self.assertRaises(ValueError):
            pacing_stats(timed,"zero-compute-queue-fill")
        for bad in (dual,variable(starts=2),variable(skipped=19,history_draws=71),
                    variable(plan=[[40,10,30,.5,20]]),variable(plan=[[40,30,30,.5,15]])):
            with self.assertRaises(ValueError):
                pacing_stats(bad,"zero-compute-variable-shadow")
        with self.assertRaises(ValueError):
            pacing_stats(variable(),"zero-compute-target-shadow")
        for bad in (dict(copies=1,history_draws=69),dict(skipped=21),dict(history_checks=71),
                    dict(predictions=[[4,2,.8,.5,5,7]])):
            with self.assertRaises(ValueError):
                pacing_stats(dict(dual,hybrid=dict(dual["hybrid"],vk_warp=dict(warp,**bad))),
                             "zero-compute-target-shadow")
        with self.assertRaises(ValueError):
            pacing_stats(dual,"zero-compute-warp-shadow")
        for flags,mode in [({"vk_pre":True},"zero-compute"),({},"zero-compute-one"),
                           ({"vk_ring":True,"vk_tiled":True},"zero-compute-tiled"),
                           ({"vk_fuse":True},"zero-compute-lean")]:
            with self.assertRaises(ValueError):
                pacing_stats(dict(row,**flags),mode)
        gate.update(invalid=0)
        with self.assertRaises(ValueError):
            pacing_stats(dict(row,vk_pre=True),"zero-compute-pre")

    def test_capture_fence_bounds(self):
        markers=[[1,5,8,.001,12,13,14,15],[2,20,21,.001,32,33,35,36]]
        calls=[(7,9),(20,22)]
        fences=[[1,2,2,4,1],[2,18,25,27,0]]
        result=fence_stages(fences,markers,calls,1000,0,30)
        self.assertEqual(result["ready"],1)
        self.assertAlmostEqual(result["ms"]["dispatch_min"]["p95"],6.999)
        result=fence_stages(fences,markers,calls,1000,10,30)
        self.assertEqual(result["ms"]["pending_min"]["p50"],5)
        self.assertEqual(result["ms"]["pending_max"]["p50"],7)
        self.assertAlmostEqual(result["ms"]["dispatch_min"]["p50"],4.999)
        prior_busy=[markers[0][:-1]+[30],markers[1]]
        blocked=fence_stages(fences,prior_busy,calls,1000,10,30)
        self.assertAlmostEqual(blocked["ms"]["residual_min"]["p50"],1.998)
        # Observer scheduled after the GPU starts cannot prove queue delay.
        late=[fences[0],[2,18,25,39,0]]
        self.assertEqual(fence_stages(late,markers,calls,1000,10,30)["ms"]["dispatch_min"]["p50"],0)
        for bad in (fences[:1],fences[::-1],[fences[0],[2,18,35,39,0]],[fences[0],[2,18,25,27,1]]):
            with self.assertRaises(ValueError):
                fence_stages(bad,markers,calls,1000,0,30)

    def test_tiled_timer_needs_exact_draw_join(self):
        markers=[[1,2,3,0,4,5,6,8],[2,7,8,0,9,10,11,17]]
        calls=[(2,3),(7,8)]
        result=elapsed_stages([[2,4],[1,1]],markers,calls,6,8)
        self.assertEqual(result["tiled_draw"]["p95"],4)
        self.assertEqual(result["outside_draw"]["p95"],2)
        for bad in ([[1,1]],[[1,1],[1,1]],[[1,3],[2,1]],[[1,0],[2,2]]):
            with self.assertRaises(ValueError):
                elapsed_stages(bad,markers,calls,1,8)

    def test_gpu_marker_join(self):
        rows=[[2,105,109,.001,106,110,111,112],[1,5,9,.001,6,8,10,11]]
        calls=[(8,10),(108,110)]
        result=gpu_stages(rows,calls,1000,0,115,{0:15})
        self.assertEqual((result["samples"],result["displayed"]),(2,1))
        self.assertEqual(result["ms"]["after_draw"]["p50"],4)
        self.assertEqual((result["close"],result["separate"]),(0,2))
        self.assertEqual(result["ms"]["draw_after_proxy"]["p50"],1)
        for bad in (rows[:1], [rows[0],rows[0]], [[2,105,109,.5,106,110,111,112],rows[1]]):
            with self.assertRaises(ValueError):
                gpu_stages(bad,calls,1000,0,115,{})
        with self.assertRaises(ValueError):
            gpu_stages(rows,calls,1000,0,115,{0:9})

    def test_cross_queue_marker_overlap(self):
        rows=[[1,1,4,.001,2,3,6,14],[2,8,11,.001,9,12,15,16]]
        result=gpu_stages(rows,[(3,5),(10,12)],1000,0,20,{0:16,1:18})
        self.assertEqual(result["ms"]["prior_draw_overlap"]["p50"],3)
        self.assertEqual(result["ms"]["proxy_after_prior"]["p50"],0)
        self.assertEqual(result["ms"]["proxy_elapsed"]["p95"],4)
        for name,lane in (("gfx",0),("second",1),("compute",2)):
            mode=f"zero-{name}-time"
            self.assertIn(mode,async_duel.CLOCK_MODES)
            self.assertIn(mode,async_duel.PICKUP_MODES)
            self.assertEqual(async_duel.INPUT_LANES.get(mode,0),lane)

    def test_batch_marker_join(self):
        rows=[[1,9,9,.001,10,11,12,13]]
        calls=[(8,10)]
        self.assertEqual(gpu_stages(rows,calls,1000,0,15,{},batch=True)["close"],1)
        with self.assertRaises(ValueError):
            gpu_stages(rows,calls,1000,0,15,{})
        for proxy,draw in ((7,7),(7,9),(9,9.5),(11,11)):
            with self.assertRaises(ValueError):
                gpu_stages([[1,proxy,draw,.001,12,13,14,15]],calls,1000,0,15,{},batch=True)

    def test_auto_rejects_impossible_queue_counts(self):
        stats=dict(imports=3,frames=120,released=120,peak=2,lanes=[27,27,66],switches=3)
        h=dict(vulkan_frames=120,vk_direct=stats,local_copies=0)
        row=dict(vk_zero=True,vk_ahead=True,vk_lane=3,hybrid=h,hybrid_check=False,
                 wgc_buffers=3,live_stages_ms={"capture_buffers":3})
        self.assertIsNone(pacing_stats(row,"zero-auto"))
        for bad in (dict(lanes=[119]),dict(lanes=[10,10,10]),dict(switches=120),dict(superseded=1)):
            with self.assertRaises(ValueError):
                pacing_stats(dict(row,hybrid=dict(h,vk_direct=dict(stats,**bad))),"zero-auto")
        with self.assertRaises(ValueError):
            pacing_stats(dict(row,vk_lane=2),"zero-compute")

    def test_three_buffer_controls(self):
        pool=dict(wgc_buffers=3,live_stages_ms={"capture_buffers":3})
        self.assertIsNone(pacing_stats(pool,"dx12-three"))
        for missing in ("live_stages_ms","wgc_buffers"):
            with self.assertRaises(ValueError):
                pacing_stats({k:v for k,v in pool.items() if k!=missing},"dx12-three")
        h=dict(vulkan_frames=42,local_copies=42)
        row=dict(pool,vk_capture=True,vk_ahead=True,hybrid=h,hybrid_check=False)
        self.assertIsNone(pacing_stats(row,"capture-three"))
        for invalid in (dict(local_copies=0),dict(local_copies=41),dict(vk_direct=dict(frames=1))):
            with self.assertRaises(ValueError):
                pacing_stats(dict(row,hybrid=dict(h,**invalid)),"capture-three")

    def test_zero_copy_requires_complete_retirement(self):
        stats=dict(imports=3,frames=120,released=120,peak=2)
        h=dict(vulkan_frames=120,vk_direct=stats,local_copies=0)
        row=dict(vk_zero=True,vk_capture=True,vk_ahead=True,vk_lane=0,
                 hybrid=h,hybrid_check=False,wgc_buffers=3,live_stages_ms={"capture_buffers":3})
        self.assertIsNone(pacing_stats(row,"zero"))
        for mode,lane in (("zero-gfx",0),("zero-second",1),("zero-compute",2)):
            route=dict(row,vk_capture=False,vk_lane=lane)
            self.assertIsNone(pacing_stats(route,mode))
            with self.assertRaises(ValueError):
                pacing_stats(dict(route,vk_lane=(lane+1)%3),mode)
        for changes in (dict(vk_zero=False),dict(wgc_buffers=2),dict(live_stages_ms={"capture_buffers":2}),
                        dict(hybrid=dict(h,local_copies=1)),dict(hybrid=dict(h,vulkan_frames=119))):
            with self.assertRaises(ValueError):
                pacing_stats(dict(row,**changes),"zero")
        for changes in (dict(imports=0),dict(released=119),dict(peak=4),dict(peak=0)):
            with self.assertRaises(ValueError):
                pacing_stats(dict(row,hybrid=dict(h,vk_direct=dict(stats,**changes))),"zero")
        # Reference draws and CPU parity checks only belong to diagnostic runs.
        self.assertIsNone(pacing_stats(dict(row,hybrid_check=True,hybrid=dict(h,local_copies=4)),"zero"))

    def test_capture_device_isolation(self):
        for mode,field in (("capture-on12","vk_on12"),("capture-hint","vk_hint")):
            row=dict(vk_capture=True,vk_ahead=True,**{field:True})
            self.assertIsNone(pacing_stats(row,mode))
            with self.assertRaises(ValueError):
                pacing_stats(row,"capture-ahead")
            with self.assertRaises(ValueError):
                pacing_stats(dict(row,vk_hint=True,vk_on12=True),mode)

    def test_timed_budget_uses_identical_rows(self):
        edits=[[0,0,1,5,8,9,17,19],[],[0,0,3,21,25,25,26,28]]
        calls=[(20,21),(25,27),(30,32)]
        result=timed_budget(edits,calls,{0:31,2:36},{0,2},1000)
        self.assertEqual(result["input"],3.5)
        self.assertEqual(result["total"],20.5)
        self.assertAlmostEqual(result["total"],sum(v for k,v in result.items() if k!="total"))
        with self.assertRaises(ValueError):
            timed_budget(edits,calls,{0:18},{0},1000)

    def test_capture_timeline_routes(self):
        for mode,ahead,split in (("capture",False,False), ("capture-ahead",True,False),
                                 ("capture-split",True,True)):
            for name in (mode,mode+"-eco"):
                self.assertIn(name,async_duel.PICKUP_MODES)
                self.assertEqual(async_duel.executable(name),async_duel.executable("select"))
                row=dict(vk_capture=True,vk_ahead=ahead,vk_split_input=split)
                self.assertIsNone(pacing_stats(row,name))
                for key,value in row.items():
                    with self.assertRaises(ValueError):
                        pacing_stats(dict(row,**{key:not value}),name)
                with self.assertRaises(ValueError):
                    pacing_stats(row,"select")

    def test_pacing_arms(self):
        timers=dict(bounded=7,borrowed=5,forced=2)
        gate=dict(holds=9,held_ms=34,released=3,replaced=4)
        session=dict(vk_smooth=True,vk_admit=True,hybrid=dict(vk_pacing=timers,vulkan_frames=20),
                     async_handoff=dict(vk_admission=gate))
        self.assertEqual(pacing_stats(session,"paced"),dict(**timers,**gate))
        for route in ("select","smooth","admit"):
            with self.assertRaises(ValueError):
                pacing_stats(session,route)
        for field,value in (("bounded",4),("forced",6),("borrowed",8)):
            with self.subTest(field=field),self.assertRaises(ValueError):
                pacing_stats(dict(session,hybrid=dict(vulkan_frames=20,vk_pacing=dict(timers,**{field:value}))),"paced")
        with self.assertRaises(ValueError):
            pacing_stats(session,"trim")
        timers["gpu_busy"]=2
        self.assertEqual(pacing_stats(dict(session,vk_trim=True),"trim")["gpu_busy"],2)
        timers["gpu_busy"]=3
        with self.assertRaises(ValueError):
            pacing_stats(dict(session,vk_trim=True),"trim")
        timers["gpu_busy"]=0
        gate["replaced"]=9
        with self.assertRaises(ValueError):
            pacing_stats(session,"paced")

    def test_pickup_variants_keep_the_same_binary(self):
        for mode in async_duel.PICKUP_MODES:
            self.assertEqual(async_duel.executable(mode),async_duel.executable("prime"))

    def test_focus_loss_closes_collector(self):
        args = SimpleNamespace(pid=45,seconds=20)
        with patch.object(async_duel,"focused_target",return_value=123), \
                patch.object(async_duel,"foreground",return_value=False), \
                patch.object(async_duel,"GameTrace") as trace, patch.object(async_duel.time,"sleep"):
            with self.assertRaisesRegex(RuntimeError,"Focus lost"):
                with async_duel.game_source(async_duel.OUT/"trial.json",args):
                    self.fail("A background game must never be used")
            trace.return_value.stop.assert_called_once()

    def test_only_declared_polling_change_is_allowed(self):
        config=dict(sync_mode=False, enabled=True, native_mode=True, os_hdr_enabled=True,
                    rpc_polling_us=1000, use_preset_polling=True, preset="2x_320_384")
        session=dict(config=config,effective_share_cpu=True)
        reference=workload(session,"fragment")
        with self.assertRaises(ValueError):
            workload(session,"typed-eco")
        config.update(rpc_polling_us=250,use_preset_polling=False)
        self.assertEqual(workload(session,"typed-eco"),reference)
        with self.assertRaises(ValueError):
            workload(session,"vulkan")
        config.update(sync_mode=True)
        with self.assertRaises(ValueError):
            workload(session,"typed-eco")

    def test_plot_missing_display_is_unknown(self):
        run = dict(first_ms=100, mode="dx12", seconds=12., source_hz=60.,
                   presented_hz=60., fresh_hz=30., samples=360, timed_fresh=0,
                   soc_series=[[0,20],[12,19]], soc_mj=650.,
                   watts=dict(SOC=19.5,GPU=2.,NPU=3.),
                   ms=dict(source_to_offer=dict(p50=1.),inference=dict(p50=14.)))
        page = comparison_html({"<sample>": run})
        self.assertIn("0 / 360", page)
        self.assertIn("19.50 W mean", page)
        self.assertIn("—", page)
        self.assertNotIn("<sample>", page)
        self.assertNotIn("Independent input pickup", page)
        worker = dict(delivered=120, before_return=27, queue_lead_ms=dict(p50=-1.5))
        page = comparison_html({"control":run,"pickup":dict(run,worker=worker)})
        self.assertIn("27 / 120",page)
        self.assertIn("-1.50",page)

    def test_wrong_process_and_duplicate_reports(self):
        for change in (dict(pid="2"),dict(qpc_frequency="1001"),dict(until_displayed_ms="nan")):
            with self.assertRaises(ValueError):
                self.events([dict(self.rows[0],**change)]+self.rows[1:])
        with self.assertRaises(ValueError):
            self.events(self.rows+self.rows[-1:])
