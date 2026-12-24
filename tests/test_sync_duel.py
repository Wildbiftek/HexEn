import os
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

from scripts.sync_duel import check_publication, check_route, check_upload, dxgi_stats, dxgi_ticks, game_cadence, motion_metrics, post_present, recovery_result


class SyncComparisonTests(unittest.TestCase):
    def setUp(self):
        self.rows = [
            dict(source_seq=i+1, source_ms=10+i*20, dequeue_ms=11+i*20,
                 ready_ms=13+i*20, call_ms=24+i*20, end_ms=25+i*20, matched=1)
            for i in range(4)
        ]
        self.report = dict(config=dict(preset="b"), dx12_failed=False,
                           direct_wgc=True, compute_proxy=True,
                           hybrid=dict(dx12_frames=4, direct_inputs=4, local_copies=0))

    def check(self):
        check_route(self.report, self.rows, "b", "matched", True, True)

    def test_reject_wrong_slot_or_fallback(self):
        self.check()
        for key, value in (("matched", 0), ("source_seq", 1), ("source_ms", 10),
                           ("ready_ms", 50), ("call_ms", float("nan"))):
            with self.subTest(key=key):
                old = self.rows[1][key]
                self.rows[1][key] = value
                with self.assertRaises(ValueError):
                    self.check()
                self.rows[1][key] = old
        self.report["hybrid"]["local_copies"] = 1
        with self.assertRaises(ValueError):
            self.check()

    def test_draw_clock_joins_reordered_queries_and_skips_unshown(self):
        records={i:dict(present_start_qpc=24+i*20,render_present_ms="4") for i in (0,2)}
        queue=[[12+d,-1,-1,12+d,12+d,12+d,23+d,25+d,27+d,24.5+d]
               for d in (40,20,0)]
        result=post_present(self.rows,{0:31,2:78},records,1000,queue)
        self.assertEqual(result["paired"],2)
        self.assertEqual(result["matched"],3)
        self.assertEqual(result["slowest_5pct_mean_ms"],dict(
            call_to_display=14,return_to_display=13,submit_to_start=2,draw_span=2,lead=0,eligible_to_start=2,
            end_gpu_from_return=2,end_gpu_to_display=11,end_gpu_to_pm_ready=1,pm_ready_to_display=10))
        with self.assertRaises(ValueError):
            post_present(self.rows,{}, {},1000,queue+queue)

    def test_draw_clock_separates_intentional_fence_wait(self):
        sample=[12,-1,-1,12,12,12,14,26,27,24.5]
        self.rows[0]["published_ms"]=23
        r=post_present(self.rows,{0:32},{0:{}},1000,[sample])
        self.assertEqual(r["ms"]["lead"]["p50"],9)
        self.assertEqual(r["ms"]["submit_to_start"]["p95"],12)
        self.assertEqual(r["ms"]["eligible_to_start"]["p95"],3)
        for invalid in (13,25,float("nan")):
            self.rows[0]["published_ms"]=invalid
            with self.assertRaises(ValueError):
                post_present(self.rows,{0:32},{0:{}},1000,[sample])

    def test_long_wait_checks_exact_predecessor_before_fence_release(self):
        self.rows[1]["published_ms"]=43
        first=[12,-1,-1,12,12,12,23,25,40,24.5]
        second=[32,-1,-1,32,32,32,34,78,79,44.5]
        def score(queue):
            return post_present(self.rows,{1:89},{1:{}},1000,queue)["prior_draw"]
        self.assertEqual(score([second,first]),dict(long_waits=1,paired=1,finished_before_eligible=1))
        self.assertEqual(score([second]),dict(long_waits=1,paired=0,finished_before_eligible=0))
        first[8]=42.5
        self.assertEqual(score([first,second])["finished_before_eligible"],0)
        second[7]=76
        self.assertEqual(score([first,second])["long_waits"],0)

    def test_draw_clock_never_substitutes_nearest_present(self):
        sample=[12,-1,-1,12,12,12,23,23,24,25.1]
        r=post_present(self.rows,{0:32},{},1000,[sample])
        self.assertEqual(r,dict(timed=1,paired=0,queries=1,matched=0))
        sample[-1]=24.9
        r=post_present(self.rows,{0:32},{0:{}},1000,[sample])
        self.assertEqual(r["ms"]["end_gpu_from_return"]["p95"],-1)
        self.assertNotIn("pm_ready_to_display",r["ms"])
        sample[-2]=22
        with self.assertRaises(ValueError):
            post_present(self.rows,{}, {},1000,[sample])

    def test_timing_pair_requires_adjacent_frames(self):
        result = motion_metrics(self.rows, {0: 26, 1: 49, 3: 100})
        self.assertEqual(result["pairs"], 1)
        self.assertEqual(result["rms_ms"], 3)
        self.assertEqual(result["longest_ms"], 23)
        self.assertEqual(result["return_to_display"]["p95"],15)
        self.assertEqual(motion_metrics(self.rows, {0: 26, 3: 100}), {})

    def test_display_tail_uses_same_observations_and_signed_pickup(self):
        self.rows[1]["dequeue_ms"]=28
        result=motion_metrics(self.rows, {0:26,1:54,3:85})
        self.assertEqual(result["slowest_5pct"],dict(count=1,mean_ms=dict(
            age=24,source_to_pickup=-2,pickup_to_ready=5,ready_to_call=11,call_to_display=10)))
        self.assertEqual(result["call_to_display"]["p95"],10)
        self.assertEqual(result["pickup_to_display"]["p95"],26)

    def test_recovery_requires_real_retry_and_return_to_fresh_output(self):
        fields = ["source_seq", "source_ms", "call_ms", "width", "height",
                  "matched", "dx12", "passthrough", "qnn"]
        rows = [
            [1, 10, 30, 2880, 1800, 1, 1, 0, 15],
            [2, 40, 65, 2880, 1800, 0, 0, 0, 15],
            [3, 800, 820, 1920, 1200, 1, 1, 0, 15],
            [4, 900, 920, 2880, 1800, 1, 1, 0, 15],
        ]
        dx = dict(overlap_suspended=False, total_faults=1, retries_used=1)
        npu = dict(degraded_passthrough=False, consecutive_rebuilds=0,
                   total_faults=0, rebuilds_succeeded=0)
        session = dict(config=dict(hdr_active=True), capture=dict(actual="Window WGC"),
                       qpc_window=[1, 1000], qpc_frequency=1000, dx12_failed=False,
                       overlap_recovery=dx, npu_recovery=npu,
                       live_stages_ms=dict(sync=dict(columns=fields, events=rows)))
        self.assertEqual(recovery_result(session, "slot")["fallback"], 1)
        dx.update(total_faults=0, retries_used=0)
        with self.assertRaises(ValueError):
            recovery_result(session, "slot")
        npu.update(total_faults=1, rebuilds_succeeded=1)
        rows[1][-3:] = [1, 1, 0]
        self.assertEqual(recovery_result(session, "npu")["passthrough"], 1)
        rows[1][-1] = 15
        with self.assertRaises(ValueError):
            recovery_result(session, "npu")
        rows[1][-1] = 0
        session["qpc_window"][1] = 3000
        with self.assertRaises(ValueError):
            recovery_result(session, "npu")

    def test_game_cadence_rejects_partial_steady_windows(self):
        # Ignore other events during collector startup, before player timing.
        source, gaps = game_cadence([90, 70, 100, 800, 850, 900, 950], 100, 1000, 800, 1000, 1000)
        self.assertEqual(source, [.1, .8, .85, .9, .95])
        self.assertEqual(gaps, [50, 50, 50])
        for ticks in ([], [950], [800, 900, 950], [100, 200], [100, 800, 950], [100, 100, 150]):
            with self.subTest(ticks=ticks), self.assertRaises(ValueError):
                game_cadence(ticks, 100, 1000, 100, 1000, 1000)

    def test_cadence_lock_header(self):
        compiler = shutil.which("g++" if os.name == "nt" else "c++")
        if not compiler and os.name == "nt":
            from scripts.run_universal_overlay import COMPILER
            compiler = COMPILER if COMPILER.is_file() else None
        if not compiler:
            self.skipTest("C++17 compiler unavailable")
        root = Path(__file__).resolve().parents[1]
        with tempfile.TemporaryDirectory() as folder:
            exe = Path(folder) / "sync_cadence.exe"
            flags = ["-static"] if os.name == "nt" else []
            subprocess.run(
                [compiler, "-std=c++17", "-O1", *flags, "-Inative", "tests/sync_cadence.cpp", "-o", str(exe)],
                cwd=root, check=True, timeout=120,
            )
            subprocess.run([str(exe)], cwd=folder, check=True, timeout=20)

    def test_sync_overlap_header(self):
        compiler = shutil.which("g++" if os.name == "nt" else "c++")
        if not compiler and os.name == "nt":
            from scripts.run_universal_overlay import COMPILER
            compiler = COMPILER if COMPILER.is_file() else None
        if not compiler:
            self.skipTest("C++17 compiler unavailable")
        root = Path(__file__).resolve().parents[1]
        with tempfile.TemporaryDirectory() as folder:
            exe = Path(folder) / "sync_overlap.exe"
            flags = ["-static"] if os.name == "nt" else []
            subprocess.run(
                [compiler, "-std=c++17", "-O1", *flags, "-Inative", "tests/sync_overlap.cpp", "-o", str(exe)],
                cwd=root, check=True, timeout=120,
            )
            subprocess.run([str(exe)], cwd=folder, check=True, timeout=20)

    def test_sync_selfcheck_header(self):
        compiler = shutil.which("g++" if os.name == "nt" else "c++")
        if not compiler and os.name == "nt":
            from scripts.run_universal_overlay import COMPILER
            compiler = COMPILER if COMPILER.is_file() else None
        if not compiler:
            self.skipTest("C++17 compiler unavailable")
        root = Path(__file__).resolve().parents[1]
        with tempfile.TemporaryDirectory() as folder:
            exe = Path(folder) / "sync_selfcheck.exe"
            flags = ["-static"] if os.name == "nt" else []
            subprocess.run(
                [compiler, "-std=c++17", "-O1", *flags, "-Inative", "tests/sync_selfcheck.cpp", "-o", str(exe)],
                cwd=root, check=True, timeout=120,
            )
            subprocess.run([str(exe)], cwd=folder, check=True, timeout=20)

    def test_present_clock_requires_lossless_single_chain(self):
        header = "start,10000000,50,0\ntick\n"
        events = "120,42,0,42,1,0,0\n460,42,0,42,1,0,0\n"
        footer = "end,0,0,0,0,0\n"
        with tempfile.TemporaryDirectory() as d:
            path = Path(d) / "clock.csv"
            path.write_text(header + events + footer)
            self.assertEqual(dxgi_ticks(path,42,10000000), [120,460])
            for data in [events.replace("460","100"), events.replace("460,42","460,41"),
                         events.replace("460,42,0,42,1","460,42,0,42,2")]:
                path.write_text(header + data + footer)
                with self.assertRaises(ValueError):
                    dxgi_ticks(path,42,10000000)
            for end in ("", "end,0,1,0,0,0\n"):
                path.write_text(header + events + end)
                with self.assertRaises(ValueError):
                    dxgi_ticks(path,42,10000000)

    def test_present_clock_recovers_missing_and_reversed_events(self):
        ticks = list(range(100000, 2200000, 100000))
        with tempfile.TemporaryDirectory() as d:
            path = Path(d) / "game.csv"
            path.write_text("pid,qpc_frequency,present_start_qpc\n" +
                            "".join(f"42,10000000,{t+35}\n" for t in reversed(ticks[4:])))
            r = dxgi_stats(ticks, path, 42, 10000000, 0, 2200000)
            self.assertEqual(r["presents"], len(ticks))
            self.assertEqual(r["pm_missing"], 4)
            self.assertEqual(r["pm_max_offset_us"], 3.5)
            self.assertEqual(r["pm_out_of_order"], 16)
            self.assertEqual(r["worst_gap_ms"], 10)
            with self.assertRaises(ValueError):
                dxgi_stats([t+1000 for t in ticks], path, 42, 10000000, 0, 2200000)
            with self.assertRaises(ValueError):
                dxgi_stats(ticks + [2201000], path, 42, 10000000, 0, 1100000)

    def test_matched_upload_has_only_one_grid_per_draw(self):
        for preset, width, height in [("2x_320_384",384,224),("1x_448",448,256),
                                      ("2x_512_640",640,360)]:
            with self.subTest(preset=preset):
                payload=width*height*8*3
                trace=dict(events=[1,2,3],upload_bytes=payload,resident_draws=3)
                check_upload(trace,preset,True)
                trace["upload_bytes"]=payload*2
                with self.assertRaises(ValueError):
                    check_upload(trace,preset,True)
                with self.assertRaises(ValueError):
                    check_upload(trace,preset,False)
                trace["resident_draws"]=0
                check_upload(trace,preset,False)

    def test_cancelled_draw_releases_without_publishing_stale_edits(self):
        trace=dict(columns=["matched","ready_ms","published_ms","call_ms"],
                   events=[[1,11,20,22],[0,31,0,32],[1,41,50,51]],cancelled=1)
        check_publication(trace,"npu")
        with self.assertRaises(ValueError):
            check_publication(trace,None)
        for i,stamp in ((0,0),(0,23),(1,31),(2,40)):
            with self.subTest(i=i,stamp=stamp),self.assertRaises(ValueError):
                events=[e[:] for e in trace["events"]]
                events[i][2]=stamp
                check_publication(dict(trace,events=events),"npu")

    def test_clock_order(self):
        with self.assertRaises(ValueError):
            motion_metrics(self.rows, {0: 26, 1: 43})
        with self.assertRaises(ValueError):
            motion_metrics(self.rows, {0: 55, 1: 52})
