"""Deterministic Checkpoint 01 tests for transition scoring and causal taper replay."""
import unittest

from scripts.async_duel_report import slip_display, transition_pacing
from scripts.framewarp_taper_replay import POLICIES, simulate_policy, verify_causality

TICK = 1000.0 / 120.0


def _synth_records(
    count: int = 40,
    *,
    cadence_band: str = "30->60",
    delay_fn=None,
    watts_fn=None,
    ac_fn=None,
    power_age_fn=None,
    hot_fn=None,
    cut_at: set[int] | None = None,
    refresh_fn=None,
    uniform_fn=None,
    cubic_fn=None,
    dropped_at: set[int] | None = None,
    mode_fn=None,
    wrap_start_id: int = 1,
    wrap_start_refresh: int = 4,
    ticks_override_fn=None,
):
    ticks_default = 2 if cadence_band == "60->120" else 4
    recs = []
    cap = 1000.0
    ref_cnt = wrap_start_refresh
    pid = wrap_start_id
    for i in range(count):
        rf = refresh_fn(i) if refresh_fn else TICK
        step_ticks = ticks_override_fn(i) if ticks_override_fn else ticks_default
        if i > 0:
            cap += step_ticks * rf
            ref_cnt = (ref_cnt + step_ticks) & 0xFFFFFFFF
            pid = (pid + 1) & 0xFFFFFFFF
        pres_end = cap + 1.0
        d = delay_fn(i) if delay_fn else 12.0
        dropped = bool(dropped_at and i in dropped_at)
        pmode = mode_fn(i) if mode_fn else "8"
        disp = None if (dropped or pmode != "8") else (pres_end + d)
        age = power_age_fn(i) if power_age_fn else 10.0
        recs.append({
            "present_id": pid,
            "refresh_count": ref_cnt,
            "capture_ms": cap,
            "present_end_ms": pres_end,
            "display_ms": disp,
            "dropped": dropped,
            "present_mode": pmode,
            "next_capture_ms": None,
            "ac": ac_fn(i) if ac_fn else 1,
            "watts": watts_fn(i) if watts_fn else 24.0,
            "power_stamp_ms": (cap - age) if age is not None else None,
            "hot": bool(hot_fn(i)) if hot_fn else False,
            "expected_work_ms": 14.0,
            "refresh_ms": rf,
            "scene_cut": bool(cut_at and i in cut_at),
            "uniform_motion": bool(uniform_fn(i)) if uniform_fn else True,
            "cubic": bool(cubic_fn(i)) if cubic_fn else False,
        })
    for i in range(len(recs) - 1):
        recs[i]["next_capture_ms"] = recs[i + 1]["capture_ms"]
    return recs


class TaperTransitionTests(unittest.TestCase):
    def test_mixed_misses_do_not_claim_recovery(self):
        # Empty, uneven, empty, centered, uneven, empty.
        events = [(0, False), (4, False), (5, True), (8, False),
                  (12, False), (14, True), (16, False), (19, True),
                  (20, False), (24, False)]
        merged = [(0, 0, fill) for _, fill in events]
        observed = {i: t * TICK for i, (t, _) in enumerate(events)}
        tp = transition_pacing(merged, observed, 1000, 1, 7 / 30)
        self.assertEqual(tp["missed_placement"], {"late": 1, "early": 1, "uneven_successor": 0})
        self.assertAlmostEqual(tp["late_fill_after_return_ms"]["p50"], 19*TICK, places=3)
        shifted = dict(observed)
        shifted[6] += TICK
        changed = transition_pacing(merged, shifted, 1000, 1, 7 / 30)
        self.assertEqual(changed["missed_placement"]["uneven_successor"], 2)
        self.assertIsNone(changed["late_fill_after_return_ms"])
        self.assertEqual(sum(changed["missed_placement"].values()), changed["off_center_fills"])
        self.assertEqual(tp["consecutive_missed_midpoints"]["max_streak"], 3)
        self.assertEqual(tp["recovery_intervals"]["runs"], 2)
        self.assertEqual(tp["recovery_intervals"]["median_intervals"], 3)
        self.assertEqual(tp["recovery_intervals"]["unrecovered"], 1)

    def test_real_vs_combined_gaps_and_30_vs_60_thresholds(self):
        # 30 FPS on 120 Hz (30->60): real frames every 33.333 ms, plus 1 off-center fill
        # in the first half that makes combined p95 look fast while real_p95 matches 33.333+16.667.
        hz = 12000
        # 36 real calls at 30 Hz with 3 real 50 ms stalls (frames 28, 30, 32 -> >8% of 35 real gaps,
        # so real_gaps p95 = 50 ms), while 28 fills keep combined intervals dense enough that comb p95 <= 34 ms
        # (reproducing the exact dilution pattern seen in slip-roomGuard.log).
        hz = 12000
        real_times = []
        t = 100.0
        for i in range(36):
            real_times.append(t)
            step = 6 * TICK if i in (27, 29, 31) else 4 * TICK
            t += step
        calls = [(int(rt * 12), int((rt + 1.0) * 12)) for rt in real_times]
        fills = [
            (int((real_times[i] + 1.0 + 2 * TICK) * 12), int((real_times[i] + 2.0 + 2 * TICK) * 12))
            for i in range(26)
        ]
        # Make interval 10 off-center (+9 ms delay -> failed midpoint), plus 25 paced fills
        events = []
        merged = sorted([(a, b, 0) for a, b in calls] + [(a, b, 1) for a, b in fills])
        for idx_m, (a, b, is_fill) in enumerate(merged):
            delay = "11.0" if (is_fill and idx_m == 21) else "3.0"
            events.append(dict(
                pid="7", qpc_frequency=str(hz), present_start_qpc=str(a + 1),
                swap_chain_index="0", present_mode="8", dropped="0", until_displayed_ms=delay,
            ))
        r = slip_display(calls, fills, events, hz, 0, calls[-1][1] + 1000, 12.0, 1.2)
        self.assertTrue(r["qualified"])
        tp = r["transition_pacing"]
        self.assertEqual(tp["cadence_band"], "30->60")
        self.assertGreater(tp["real_gaps_ms"]["p95"], 45.0)
        self.assertLess(tp["combined_gaps_ms"]["p95"], 35.0)
        self.assertEqual(tp["paced_fills"], 25)
        self.assertEqual(tp["off_center_fills"], 1)
        self.assertEqual(tp["empty_intervals"], 9)
        self.assertGreaterEqual(tp["consecutive_missed_midpoints"]["max_streak"], 9)
        self.assertEqual(tp["recovery_intervals"]["unrecovered"], 1)
        self.assertAlmostEqual(tp["useful_displays_per_joule"], (36 + 25) / 12.0, places=3)

        # Distinct 60->120 check: same midpoint deviation (3.0 ms off center) fails 60->120
        # threshold (2.083 ms) even though it passed 30->60 (4.167 ms)!
        calls60 = [(int((100 + i * 2 * TICK) * 12), int((101 + i * 2 * TICK) * 12)) for i in range(60)]
        fills60 = [(int((101 + (i * 2 + 1) * TICK) * 12), int((102 + (i * 2 + 1) * TICK) * 12)) for i in range(59)]
        ev60 = []
        for idx_m, (a, b, is_fill) in enumerate(sorted([(a, b, 0) for a, b in calls60] + [(a, b, 1) for a, b in fills60])):
            delay = "6.0" if (is_fill and idx_m == 21) else "3.0"
            ev60.append(dict(
                pid="7", qpc_frequency=str(hz), present_start_qpc=str(a + 1),
                swap_chain_index="0", present_mode="8", dropped="0", until_displayed_ms=delay,
            ))
        r60 = slip_display(calls60, fills60, ev60, hz, 0, calls60[-1][1] + 1000, 20.0, 1.0)
        tp60 = r60["transition_pacing"]
        self.assertEqual(tp60["cadence_band"], "60->120")
        self.assertEqual(tp60["paced_fills"], 58)
        self.assertEqual(tp60["off_center_fills"], 1)
        self.assertIn("worst_transitions", tp60)

    def test_causality_never_peeks_future_frames_or_future_displays(self):
        recs = _synth_records(
            36,
            cadence_band="30->60",
            delay_fn=lambda i: 22.0 if 14 <= i <= 20 else (16.2 if 8 <= i <= 13 else 12.0),
        )
        for policy in POLICIES:
            self.assertTrue(verify_causality(recs, policy, "30->60"), f"Causality leaked in {policy}")

    def test_isolated_late_capture_and_repeated_congestion(self):
        # 60 FPS with 1 isolated 3-tick delay + 1-tick catch-up at frames 14..15
        recs60 = _synth_records(
            40,
            cadence_band="60->120",
            delay_fn=lambda i: 13.0,
            ticks_override_fn=lambda i: 3 if i == 14 else (1 if i == 15 else 2),
        )
        out_taper = simulate_policy(recs60, policy="tapered_hysteretic", cadence_band="60->120")
        self.assertFalse(out_taper["decisions"][14]["allow_fill"])
        self.assertFalse(out_taper["decisions"][15]["allow_fill"])
        self.assertGreater(out_taper["admitted"], 18)

        # Repeated 30 FPS congestion (> 20 ms real display delay on frames 12..25):
        # Coast suppresses fills during congestion and recovers cleanly once calm returns.
        recs_cong = _synth_records(
            45,
            cadence_band="30->60",
            delay_fn=lambda i: 21.5 if 12 <= i <= 25 else 12.5,
        )
        res_full = simulate_policy(recs_cong, policy="full", cadence_band="30->60")
        res_coast = simulate_policy(recs_cong, policy="immediate_coast", cadence_band="30->60")
        res_taper = simulate_policy(recs_cong, policy="tapered_hysteretic", cadence_band="30->60")
        self.assertGreater(res_coast["suppressed_in_coast"], 8)
        self.assertGreater(res_taper["suppressed_in_coast"], 8)
        self.assertLess(res_taper["admitted"], res_full["admitted"])
        self.assertGreaterEqual(res_taper["recovery_events"], 1)
        self.assertTrue(any(d["allow_fill"] for d in res_taper["decisions"][34:]))

    def test_short_recovery_followed_by_relapse_prevents_premature_fill(self):
        # Congestion 12..20, only 2 clean frames 21..22, then immediate relapse 23..28
        recs = _synth_records(
            42,
            cadence_band="30->60",
            delay_fn=lambda i: 21.0 if (12 <= i <= 20 or 23 <= i <= 28) else 12.0,
        )
        res = simulate_policy(recs, policy="tapered_hysteretic", cadence_band="30->60")
        for i in range(14, 30):
            self.assertFalse(res["decisions"][i]["allow_fill"], f"Premature fill during brief relapse at {i}")
        self.assertLessEqual(res["switches_per_min"], 600.0)

    def test_scene_cut_refresh_change_and_id_wrap(self):
        # Wrap Present ID and refresh counter across 0xFFFFFFFF -> 0
        recs_wrap = _synth_records(
            30,
            cadence_band="30->60",
            cut_at={14},
            refresh_fn=lambda i: (1000.0 / 60.0) if i >= 22 else TICK,
            wrap_start_id=0xFFFFFFF0,
            wrap_start_refresh=0xFFFFFFEC,
        )
        res = simulate_policy(recs_wrap, policy="tapered_hysteretic", cadence_band="30->60")
        self.assertFalse(res["decisions"][14]["allow_fill"])
        self.assertFalse(res["decisions"][15]["allow_fill"])
        self.assertTrue(any(d["allow_fill"] for d in res["decisions"][8:13]))
        for i in range(22, 30):
            self.assertFalse(res["decisions"][i]["allow_fill"], "Accepted 60 Hz refresh without reset")

    def test_power_thermal_stale_and_identical_poll_hysteresis(self):
        # Frame 10: >= 45 W trip; frames 11..12: SAME timestamp < 42 W (must NOT rearm!)
        # Frames 13..14: TWO distinct timestamps < 42 W (may rearm!)
        # Frame 24: stale power (> 3000 ms); frame 26: battery (ac=0); frame 28: Hot
        recs = _synth_records(38, cadence_band="30->60")
        for i in range(len(recs)):
            recs[i]["power_stamp_ms"] = recs[i]["capture_ms"] - 10.0
        recs[10]["watts"] = 45.2
        recs[11]["watts"] = 38.0
        recs[11]["power_stamp_ms"] = recs[11]["capture_ms"] - 5.0
        recs[12]["watts"] = 38.0
        recs[12]["power_stamp_ms"] = recs[11]["power_stamp_ms"]  # Identical poll timestamp!
        recs[13]["watts"] = 39.0
        recs[13]["power_stamp_ms"] = recs[13]["capture_ms"] - 5.0
        recs[14]["watts"] = 39.5
        recs[14]["power_stamp_ms"] = recs[14]["capture_ms"] - 5.0
        recs[24]["power_stamp_ms"] = recs[24]["capture_ms"] - 3500.0
        recs[26]["ac"] = 0
        recs[28]["hot"] = True

        res = simulate_policy(recs, policy="tapered_hysteretic", cadence_band="30->60")
        for i in (10, 11, 12, 24, 26, 28):
            self.assertFalse(res["decisions"][i]["allow_fill"])
        self.assertEqual(res["decisions"][12]["power_ok"], False, "Identical <42W timestamp wrongly rearmed")
        self.assertEqual(res["decisions"][14]["power_ok"], True, "Distinct second <42W sample failed to rearm")

    def test_economy_sheds_slow_general_and_cubic_work(self):
        # Soft margin shrink (16.1 ms) enters Economy and vetoes slow/cubic draws,
        # while still permitting uniform linear fills.
        recs_slow = _synth_records(
            30,
            cadence_band="30->60",
            delay_fn=lambda i: 16.1 if 10 <= i <= 20 else 12.0,
            uniform_fn=lambda i: False,
        )
        res_slow = simulate_policy(recs_slow, policy="tapered_hysteretic", cadence_band="30->60")
        self.assertGreater(res_slow["mode_counts"]["Economy"], 0)
        self.assertGreater(res_slow["economy_fast_vetoes"], 0)

        recs_fast = _synth_records(
            30,
            cadence_band="30->60",
            delay_fn=lambda i: 16.1 if 10 <= i <= 20 else 12.0,
            uniform_fn=lambda i: True,
        )
        res_fast = simulate_policy(recs_fast, policy="tapered_hysteretic", cadence_band="30->60")
        self.assertGreater(res_fast["mode_counts"]["Economy"], 0)
        self.assertEqual(res_fast["economy_fast_vetoes"], 0)
        self.assertGreater(res_fast["admitted"], res_slow["admitted"])

    def test_incomplete_or_flagged_events_stay_unknown(self):
        hz = 1000
        calls = [(10 + i * 33, 12 + i * 33) for i in range(25)]
        fills = [(27 + i * 33, 28 + i * 33) for i in range(24)]
        events = [
            dict(pid="7", qpc_frequency=str(hz), present_start_qpc=str(a + 1),
                 swap_chain_index="0", present_mode="8", dropped="0", until_displayed_ms="3")
            for a, _ in sorted(calls + fills)
        ]
        events[4]["present_mode"] = "4"
        r = slip_display(calls, fills, events, hz, 0, calls[-1][1] + 50, 8.0, 0.8)
        self.assertFalse(r["qualified"])
        self.assertIsNone(r["transition_pacing"])

        recs_incomplete = _synth_records(24, dropped_at={10, 12}, mode_fn=lambda i: "4" if i == 15 else "8")
        res = simulate_policy(recs_incomplete, policy="tapered_hysteretic", cadence_band="30->60")
        self.assertGreaterEqual(res["unknown_events"], 3)


if __name__ == "__main__":
    unittest.main()
