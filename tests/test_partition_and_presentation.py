"""Synthetic plan and runtime checks. No display, SDK or models required."""
import unittest

from scripts.dragonfly_v81 import plan_partition_edges
from scripts.presentation_modes import readback_args, trial_order, verify


def tensor(name, role, bits=16, width=64, scale="0.05"):
    return [name, str(role), str(bits), "0", scale, "128", "4", "1", "32", str(width), "32", "-"]


def stages():
    return [dict(name=f"p{i}", inputs=[tensor(src,1)], outputs=[tensor(dst,2)])
            for i,(src,dst) in enumerate(zip("iabc","abco"))]


class PartitionPlanTests(unittest.TestCase):
    def test_same_stage_does_not_alias_and_skip_keeps_slot_live(self):
        chain = stages()
        # A disjoint edge may use the same physical slot with a new encoding.
        chain[2]["outputs"][0][4] = chain[3]["inputs"][0][4] = "0.1"
        plan = plan_partition_edges(chain)
        self.assertEqual([e["slot"] for e in plan["edges"]], [0,1,0])
        self.assertEqual(plan["peak_live_bytes"], 2*32*64*32*2)
        chain[-1]["inputs"].append(tensor("a",1))
        plan = plan_partition_edges(chain)
        self.assertEqual(plan["edges"][0]["consumers"], [1,3])
        self.assertEqual(plan["slots"], 3)
        self.assertEqual(plan["peak_live_bytes"], plan["allocated_ion_bytes"])

    def test_rejects_inconsistent_boundaries(self):
        for field, value in ((0,"later"),(2,"8"),(4,"nan"),(4,"0.08"),(5,"42"),(6,"3"),(9,"65")):
            with self.subTest(field=field, value=value), self.assertRaises(ValueError):
                chain = stages()
                chain[2]["inputs"][0][field] = value
                plan_partition_edges(chain)
        for name in ("a","unused"):
            with self.subTest(name=name), self.assertRaises(ValueError):
                chain = stages()
                chain[1]["outputs"].append(tensor(name,2))
                plan_partition_edges(chain)

    def test_limits_before_allocation(self):
        chain = stages()
        chain[0]["outputs"][0][9] = chain[1]["inputs"][0][9] = "32769"
        with self.assertRaisesRegex(ValueError,"Oversized"):
            plan_partition_edges(chain)
        chain = stages()
        for i in range(4):
            chain[0]["outputs"].append(tensor(f"skip{i}",2,width=32768))
            chain[-1]["inputs"].append(tensor(f"skip{i}",1,width=32768))
        with self.assertRaisesRegex(ValueError,"256 MiB"):
            plan_partition_edges(chain)


class PresentationTests(unittest.TestCase):
    def test_stall_delay_and_deferred_upload(self):
        self.assertEqual(readback_args("stall2"), ["--readback-stall"])
        self.assertEqual(readback_args("upload32"), ["--capture-gate-ms","32","--readback-stall"])
        self.assertEqual(readback_args("marker"), ["--capture-gate-ms","0","--readback-stall"])
        self.assertEqual(readback_args("pressure32"),
                         ["--capture-gate-ms","32","--gate-pressure","--readback-stall"])
        self.assertEqual(readback_args("window"), ["--refresh-window", "--readback-stall"])
        self.assertEqual(readback_args("stall_late"), ["--readback-stall"])
        self.assertEqual(readback_args("stall_queue1"), ["--readback-stall"])
        self.assertEqual(readback_args("strips2"), ["--balance-compose", "--readback-stall"])
        self.assertEqual(readback_args("stall1"), ["--wgc-buffers","1","--readback-stall"])
        self.assertEqual(readback_args("stall32"), ["--readback-refresh-ms","32","--readback-stall"])
        ring=dict(peak=1,consumed=80,fallback=0,refreshes=10,deferred_admissions=0)
        data=dict(config=dict(sync_mode=False),readback_depth=-1,present_queue=2,
                  readback_budget=True,readback_refresh=True,refresh_stall=True,refresh_after_ms=36,
                  live_stages_ms=dict(ring=ring,admission=dict(attached=1,waits=80,fallback=0,timeouts=0),
                                      admission_wait=dict(n=80),capture_buffers=2))
        with self.assertRaises(ValueError):
            verify(data,"auto",2,"stall2")
        ring["deferred_admissions"]=9
        verify(data,"auto",2,"stall2")
        self.assertIn("--catchup-redraw",readback_args("catchup2"))
        catchup=dict(data,admission_budget=2,catchup_redraw=True)
        verify(catchup,"auto",2,"catchup2")
        wake=dict(data,admission_budget=2,cooldown_wake=True)
        self.assertIn("--cooldown-wake",readback_args("wake2"))
        verify(wake,"auto",2,"wake2")
        service=dict(wake,service_budget=True)
        verify(service,"auto",2,"service2")
        verify(dict(service,balance_tail=True),"auto",2,"tail2")
        verify(dict(service,prefer_copy=True),"auto",2,"copy2")
        self.assertIn("--prefer-copy",readback_args("copy2"))
        with self.assertRaisesRegex(ValueError,"pending copy"):
            verify(service,"auto",2,"copy2")
        with self.assertRaisesRegex(ValueError,"post-redraw"):
            verify(service,"auto",2,"tail2")
        with self.assertRaisesRegex(ValueError,"cooldown wake"):
            verify(wake,"auto",2,"overlap2")
        with self.assertRaisesRegex(ValueError,"catch-up"):
            verify(catchup,"auto",2,"overlap2")
        timed=dict(data["live_stages_ms"]["admission"],fallback=1,timeouts=1,recovered=1)
        stress=dict(data,live_stages_ms=dict(data["live_stages_ms"],admission=timed))
        with self.assertRaisesRegex(ValueError,"presentation path"):
            verify(stress,"auto",2,"stall2")
        verify(stress,"auto",2,"stall2",study_timeouts=True)
        timed["recovered"]=0
        with self.assertRaisesRegex(ValueError,"presentation path"):
            verify(stress,"auto",2,"stall2",study_timeouts=True)
        for budget in (2,8):
            mode = f"overlap{budget}"
            self.assertEqual(readback_args(mode),[f"--admission-overlap-{budget}","--readback-stall"])
            verify(dict(data,admission_budget=budget),"auto",2,mode)
            with self.assertRaisesRegex(ValueError,"budget"):
                verify(data,"auto",2,mode)
        self.assertEqual(readback_args("redraw_only"),["--redraw-only","--readback-stall"])
        verify(dict(data,redraw_only=True),"auto",2,"redraw_only")
        with self.assertRaises(ValueError):
            verify(dict(data,redraw_only=True),"auto",2,"stall2")
        with self.assertRaises(ValueError):
            verify(dict(data,redraw_only=True,gate_ms=32),"auto",2,"redraw_only")
        gated=dict(data, gate_ms=32, gate_pressure=True,overall=dict(overlay_presents_ok=82,suppressed_edits=2))
        with self.assertRaises(ValueError):
            verify(gated, "auto", 2, "pressure32")
        gated["live_stages_ms"]=dict(data["live_stages_ms"],samples=80,request_to_map={"n":80},request_age={"n":80},
                                     ring=dict(ring,gate_waits=60,gate_issued=70))
        verify(gated,"auto",2,"pressure32")
        verify(dict(gated,gate_backoff=True),"auto",2,"backoff32")
        self.assertIn("--gate-load",readback_args("load32"))
        load_ring=dict(gated["live_stages_ms"]["ring"],load_samples=80,load_moderate=0,
                       load_heavy=80,gate_issued=0,gate_waits=0)
        load=dict(gated,gate_backoff=True,gate_load=True,
                  live_stages_ms=dict(gated["live_stages_ms"],ring=load_ring))
        verify(load,"auto",2,"load32")
        self.assertIn("--gate-load-hold",readback_args("load_hold32"))
        verify(dict(load,gate_load_hold=True),"auto",2,"load_hold32")
        self.assertIn("--gate-load-extend",readback_args("load48"))
        verify(dict(load,gate_load_extend=True),"auto",2,"load48")
        with self.assertRaises(ValueError):
            verify(load,"auto",2,"load48")
        with self.assertRaises(ValueError):
            verify(load,"auto",2,"load_hold32")
        with self.assertRaises(ValueError):
            verify(load,"auto",2,"backoff32")
        load_ring.update(gate_issued=1)
        with self.assertRaises(ValueError):
            verify(load,"auto",2,"load32")
        load_ring.update(load_moderate=24,load_heavy=56,gate_waits=1)
        verify(load,"auto",2,"load32")
        guarded = dict(gated,gate_backoff=True,gate_guard=True)
        with self.assertRaises(ValueError):
            verify(guarded,"auto",2,"guard32")
        guarded["live_stages_ms"]["ring"]["gate_clipped"]=30
        verify(guarded,"auto",2,"guard32")
        self.assertIn("--gate-guard",readback_args("guard32"))
        self.assertIn("--gate-rescue",readback_args("rescue32"))
        for mode,flag in (("probe32","gate_probe"),("release32","gate_release")):
            self.assertIn("--"+flag.replace("_","-"),readback_args(mode))
            record = dict(gated,gate_backoff=True,gate_rescue=True,**{flag:True})
            verify(record,"auto",2,mode)
            with self.assertRaises(ValueError):
                verify(record,"auto",2,"rescue32")
        self.assertIn("--gate-hybrid",readback_args("hybrid32"))
        hybrid = dict(gated,gate_backoff=True,gate_hybrid=True)
        verify(hybrid,"auto",2,"hybrid32")
        with self.assertRaises(ValueError):
            verify(hybrid,"auto",2,"rescue32")
        with self.assertRaises(ValueError):
            verify(dict(hybrid,gate_rescue=True),"auto",2,"hybrid32")
        verify(dict(gated,gate_backoff=True,gate_rescue=True),"auto",2,"rescue32")
        with self.assertRaises(ValueError):
            verify(guarded,"auto",2,"rescue32")
        with self.assertRaises(ValueError):
            verify(guarded,"auto",2,"backoff32")
        with self.assertRaises(ValueError):
            verify(gated,"auto",2,"backoff32")
        with self.assertRaises(ValueError):
            verify(dict(gated, overall=dict(overlay_presents_ok=85,suppressed_edits=2)), "auto", 2, "pressure32")
        marker=dict(gated, gate_ms=0, gate_pressure=False)
        with self.assertRaises(ValueError):
            verify(marker,"auto",2,"marker")
        marker["live_stages_ms"]=dict(gated["live_stages_ms"],ring=dict(ring,gate_waits=0,gate_issued=50))
        verify(marker,"auto",2,"marker")
        verify(dict(gated,gate_pressure=False,gate_after_present=True),"auto",2,"present32")
        with self.assertRaises(ValueError):
            verify(gated,"auto",2,"upload32")
        gated["live_stages_ms"]["ring"]["gate_failures"]=1
        with self.assertRaises(ValueError):
            verify(gated,"auto",2,"pressure32")
        with self.assertRaises(ValueError):
            verify(data, "auto", 2, "window")
        verify(dict(data, refresh_window=True), "auto", 2, "window")
        with self.assertRaises(ValueError):
            verify(data,"auto",2,"strips2")
        verify(dict(data,balance_compose=True,effective_share_cpu=True),"auto",2,"strips2")
        with self.assertRaises(ValueError):
            verify(data,"auto",2,"stall40")
        data["refresh_stall"]=False
        with self.assertRaises(ValueError):
            verify(data,"auto",2,"stall2")

    def test_wgc_pool_and_timing_must_be_active(self):
        self.assertEqual(readback_args("pool1"), ["--wgc-buffers","1"])
        self.assertEqual(readback_args("system1"), ["--wgc-buffers","1","--wgc-interval","system"])
        stages=dict(ring=dict(peak=1,consumed=80,fallback=0),
                    admission=dict(attached=1,waits=80,fallback=0,timeouts=0),
                    admission_wait=dict(n=80),capture_buffers=2,interval_before=160000,interval_after=10000)
        data=dict(config=dict(sync_mode=False),readback_depth=-1,present_queue=2,
                  wgc_buffers=1,wgc_interval_policy=1,live_stages_ms=stages)
        with self.assertRaises(ValueError):
            verify(data,"auto",2,"pool1")
        stages["capture_buffers"]=1
        verify(data,"auto",2,"pool1")
        with self.assertRaises(ValueError):
            verify(data,"auto",2,"guarded2")
        data["wgc_interval_policy"]=0
        with self.assertRaises(ValueError):
            verify(data,"auto",2,"system1")
        stages["interval_after"]=160000
        verify(data,"auto",2,"system1")

    def test_whole_copy_must_execute(self):
        data = dict(config=dict(sync_mode=False), readback_depth=-1, present_queue=2,
                    readback_whole=True,readback_profile=True,readback_refresh=True,
                    live_stages_ms=dict(admission=dict(attached=1,waits=7,fallback=0,timeouts=0),
                        admission_wait=dict(n=7),ring=dict(peak=2,consumed=6,fallback=0,whole_copies=0)))
        self.assertEqual(readback_args("whole_refresh",True),
                         ["--readback-profile","--readback-whole","--readback-refresh"])
        with self.assertRaises(ValueError):
            verify(data,"auto",2,"whole_refresh",True)
        data["live_stages_ms"]["ring"]["whole_copies"]=7
        verify(data,"auto",2,"whole_refresh",True)
        data.update(readback_whole=False,refresh_after_ms=24)
        verify(data,"auto",2,"gap24",True)
        with self.assertRaises(ValueError):
            verify(data,"auto",2,"gap32",True)
        with self.assertRaises(ValueError):
            verify(data,"auto",2,"budget24",True)
        data["readback_budget"]=True
        verify(data,"auto",2,"budget24",True)
        ring=data["live_stages_ms"]["ring"]
        ring.update(proxy_checks=3,proxy_reuses=3)
        verify(data,"auto",2,"budget24",True)
        ring["proxy_mismatches"]=1
        with self.assertRaises(ValueError):
            verify(data,"auto",2,"budget24",True)
        ring["proxy_mismatches"]=0
        self.assertEqual(readback_args("budget24"),["--readback-refresh-ms","24","--readback-budget"])
        with self.assertRaises(ValueError):
            verify(data,"auto",2,"gap24",True)

    def test_each_mode_occupies_every_position(self):
        for size in (2,3,4,5,6):
            arms = list(range(size))
            orders = [trial_order(arms,i) for i in range(size if size%2==0 else 2*size)]
            self.assertEqual(orders[:2], [arms, arms[::-1]])
            for column in zip(*orders):
                self.assertEqual(sorted(column), sorted(arms * (1 + size%2)))

    def test_rejects_missing_or_fallback_paths(self):
        gate = dict(attached=1, waits=120, fallback=0, timeouts=0)
        ring = dict(submitted=121, consumed=120, peak=2, fallback=0)
        data = dict(config=dict(sync_mode=False), readback_depth=-1, present_queue=2,
                    live_stages_ms=dict(admission=gate, admission_wait=dict(n=120), ring=ring))
        verify(data,"auto",2)
        for target,field,bad in [(gate,"waits",0),(gate,"attached",0),(gate,"timeouts",1),
                                 (gate,"fallback",1),(ring,"peak",3),(ring,"fallback",1),
                                 (ring,"consumed",0),(data,"present_queue",1)]:
            old = target[field]
            target[field] = bad
            with self.subTest(field=field), self.assertRaises(ValueError):
                verify(data,"auto",2)
            target[field] = old
        data["present_queue"] = -1
        verify(data,"auto","late")
