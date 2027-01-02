"""Fire-and-Forget Live AC Benchmark Suite for HexEn vk-r32-hardening (Steps 1, 4, 5).

Runs strict mirrored ABBA / ABCCBA live-game comparisons (>= 30 s per arm, warm SoC)
with hardware SoC / GPU / NPU watt rails, reporting median and min..max spread for:
  - corrections/s (fresh_s)
  - correction age p50 / p95 (ms)
  - display gap p95 (ms)
  - game FPS
  - SoC / GPU / NPU watts

Phases:
  step1       Clair Obscur Async 2x_512_640:
                (1A) Foveation off vs balanced (DX12 --no-framewarp & Pure Vulkan, cap off)
                (1B) Thermal relative cap off vs on (DX12 & Pure Vulkan, foveate balanced)
  step1_60fps Optional 60 FPS Hot game (e.g. RE3 / Skyrim / KCD2) Async 1x_640:
                Thermal relative cap off vs on (DX12 --no-framewarp & Pure Vulkan)
  step4       Clair Obscur Main Experiment (Pure Vulkan vs Vulkan+--vk-dx12-input vs DX12):
                (4A) Async 1x_640 mirrored A B C C B A
                (4B) Sync  1x_384 mirrored A B C C B A
                Evaluates KEEP rule: Async age95 drop >= 15 ms, Sync age95 <= 40 ms,
                game FPS drop <= 1.0%, 0 faults.
  step5       Clair Obscur Vulkan Sync Overlap regression check (2x_320_384 mirrored ABBA):
                Pure Vulkan Sync (--no-vk-sync-overlap) vs --vk-sync-overlap

Pure Vulkan remains untouched whenever --vk-dx12-input off (default).
"""
from __future__ import annotations

import argparse
import ctypes as ct
import ctypes.wintypes as wt
import json
from pathlib import Path
import statistics
import subprocess
import sys
import time
import winsound

ROOT = Path(__file__).resolve().parent.parent
if str(ROOT) not in sys.path:
    sys.path.insert(0, str(ROOT))

from scripts import bench_stats as bs
from scripts import camera_macro as cm
from scripts import display_confirm as dc
from scripts import fidelity_control as fc
from scripts import run_universal_overlay as ruo
from scripts.benchmark_sustained_session import TelemetrySampler, window_power


def _flag_value(extra_args: list[str], flag: str, default: str = "") -> str:
    for i, tok in enumerate(extra_args):
        if tok == flag and i + 1 < len(extra_args):
            return extra_args[i + 1]
        if tok.startswith(flag + "="):
            return tok.split("=", 1)[1]
    return default


def extract_session_metrics(
    sess: dict,
    *,
    mode: str,
    presentation: str,
    extra_args: list[str] | None = None,
) -> tuple[dict, list[str]]:
    """Strictly extract session JSON telemetry keys.

    Any missing required key is recorded in missing_keys (failing arm validity)
    rather than silently defaulting to 0.
    """
    missing: list[str] = []

    def req(obj: dict | None, key: str, path: str):
        if not isinstance(obj, dict) or key not in obj or obj[key] is None:
            missing.append(f"{path}.{key}")
            return None
        return obj[key]

    ov = sess.get("overall")
    ah = sess.get("async_handoff")
    hyb = sess.get("hybrid")
    rc = sess.get("renderer_counts")
    cfg = sess.get("config")
    vk_rec = sess.get("vk_recovery")
    cnt = sess.get("counters")
    dxin = sess.get("vk_dx12_input")
    sync_ov = sess.get("sync_overlap")
    fw_stats = sess.get("vk_framewarp_stats")

    dur = float(req(ov, "duration_s", "overall") or 0.0)
    presents = int(req(ov, "overlay_presents_ok", "overall") or 0)
    game_fps = float(req(ov, "game_fps_avg", "overall") or 0.0)
    fresh_s = float(req(ov, "fresh_corrections_per_s", "overall") or 0.0)
    age_p50 = float(req(ov, "correction_age_p50_ms", "overall") or 0.0)
    age_p95 = float(req(ov, "correction_age_p95_ms", "overall") or 0.0)
    gap_p95 = float(req(ov, "overlay_gap_p95_ms", "overall") or 0.0)
    gap_p99: float | None = (
        float(ov["overlay_gap_p99_ms"])
        if isinstance(ov, dict) and ov.get("overlay_gap_p99_ms") is not None
        else None
    )
    long_gap_share_pct: float | None = (
        float(ov["overlay_long_gap_share_pct"])
        if isinstance(ov, dict) and ov.get("overlay_long_gap_share_pct") is not None
        else None
    )
    if long_gap_share_pct is None:
        pj_rows = (sess.get("present_join") or {}).get("rows") if isinstance(sess.get("present_join"), dict) else None
        if pj_rows:
            pj_gaps = [float(r[7]) for r in pj_rows if isinstance(r, (list, tuple)) and len(r) >= 8 and int(r[2]) == 0 and float(r[7]) > 0.0]
            if pj_gaps:
                med_g = statistics.median(pj_gaps)
                if med_g > 0.0:
                    long_gap_share_pct = 100.0 * sum(1 for g in pj_gaps if g > 1.5 * med_g) / len(pj_gaps)

    dx12_frames = int((rc or {}).get("dx12") or 0)
    vk_frames = int((hyb or {}).get("vk_frames") or 0) or int(((hyb or {}).get("vk_direct") or {}).get("frames") or 0)
    cpu_frames = int((rc or {}).get("cpu") or 0)

    # Strict r33 Step 1a key checks (no silent zero on missing keys!)
    vk_dx12_submits: int | None = None
    vk_dx12_waits_skipped: int | None = None
    vk_dx12_late_draw_fallbacks: int | None = None
    vk_dx12_service_p50: float | None = None
    vk_dx12_service_p95: float | None = None
    vk_dx12_gpu_p50: float | None = None
    vk_dx12_gpu_p95: float | None = None
    vk_dx12_auto_on: int | None = None
    vk_dx12_auto_off: int | None = None
    vk_dx12_service_backoffs: int | None = None
    vk_dx12_service_reprobes: int | None = None
    vk_dx12_busy_skips: int | None = None
    vk_dx12_mode_str = str((dxin or {}).get("mode") or "") if isinstance(dxin, dict) else ""
    if presentation == "vulkan":
        vk_dx12_submits = int(req(dxin, "submits", "vk_dx12_input") or 0)
        vk_dx12_waits_skipped = int(req(dxin, "waits_skipped", "vk_dx12_input") or 0)
        vk_dx12_service_p50 = float(req(dxin, "service_ms_p50", "vk_dx12_input") or 0.0)
        vk_dx12_service_p95 = float(req(dxin, "service_ms_p95", "vk_dx12_input") or 0.0)
        vk_dx12_auto_on = int(req(dxin, "auto_on_transitions", "vk_dx12_input") or 0)
        vk_dx12_auto_off = int(req(dxin, "auto_off_transitions", "vk_dx12_input") or 0)
        if isinstance(dxin, dict):
            if dxin.get("late_draw_fallbacks") is not None:
                vk_dx12_late_draw_fallbacks = int(dxin["late_draw_fallbacks"])
            if dxin.get("busy_skips") is not None:
                vk_dx12_busy_skips = int(dxin["busy_skips"])
            if dxin.get("gpu_ms_p50") is not None:
                vk_dx12_gpu_p50 = float(dxin["gpu_ms_p50"])
            if dxin.get("gpu_ms_p95") is not None:
                vk_dx12_gpu_p95 = float(dxin["gpu_ms_p95"])
            if dxin.get("service_backoffs") is not None:
                vk_dx12_service_backoffs = int(dxin["service_backoffs"])
            if dxin.get("service_reprobes") is not None:
                vk_dx12_service_reprobes = int(dxin["service_reprobes"])
        if vk_dx12_submits == 0:
            # Never report 0.0 ms timing when zero DX12 jobs ran; report None ("n/a").
            vk_dx12_service_p50 = None
            vk_dx12_service_p95 = None
            vk_dx12_gpu_p50 = None
            vk_dx12_gpu_p95 = None

    sync_overlapped: int | None = None
    if mode == "sync" or "sync_overlap" in sess:
        ov_raw = req(sync_ov, "overlapped_frames", "sync_overlap")
        if mode == "sync" and ov_raw is not None:
            sync_overlapped = int(ov_raw)

    npu_pickup_p50: float | None = None
    npu_pickup_p95: float | None = None
    if mode == "async":
        p50_raw = req(ah, "pickup_ms_med", "async_handoff")
        p95_raw = req(ah, "pickup_ms_p95", "async_handoff")
        if p50_raw is not None:
            npu_pickup_p50 = float(p50_raw)
        if p95_raw is not None:
            npu_pickup_p95 = float(p95_raw)

    vk_actual_present_mode: str | None = None
    vk_pace = sess.get("vk_present_pacing")
    present_wait_p50: float | None = None
    present_wait_p95: float | None = None
    present_wait_max: float | None = None
    present_wait_over_5ms: int | None = None
    present_wait_over_40ms: int | None = None
    pace_wait_placement = "n/a"
    acquire_p50: float | None = None
    acquire_p95: float | None = None
    acquire_max: float | None = None
    acquire_over_5ms: int | None = None
    acquire_over_40ms: int | None = None
    dx12_wait_calls: int | None = None
    dx12_wait_p50: float | None = None
    dx12_wait_p95: float | None = None
    dx12_wait_max: float | None = None
    dx12_wait_over_5ms: int | None = None
    dx12_wait_over_40ms: int | None = None
    extra_args = extra_args or []

    if presentation == "vulkan":
        pm_val = req(sess, "vk_actual_present_mode", "root")
        if isinstance(pm_val, str):
            vk_actual_present_mode = pm_val
        present_wait_p50 = float(req(vk_pace, "wait_ms_p50", "vk_present_pacing") or 0.0)
        present_wait_p95 = float(req(vk_pace, "wait_ms_p95", "vk_present_pacing") or 0.0)
        present_wait_max = float(req(vk_pace, "wait_ms_max", "vk_present_pacing") or 0.0)
        present_wait_over_5ms = int(req(vk_pace, "wait_over_5ms", "vk_present_pacing") or 0)
        present_wait_over_40ms = int(req(vk_pace, "wait_over_40ms", "vk_present_pacing") or 0)
        pb_mode_val = vk_pace.get("pace_before_capture_mode") if isinstance(vk_pace, dict) else None
        pb_active_frames = int(vk_pace.get("pace_before_capture_active_frames") or 0) if isinstance(vk_pace, dict) else 0
        if pb_mode_val == "auto":
            pace_wait_placement = "auto(on)" if pb_active_frames > 0 else "auto(off)"
        elif isinstance(vk_pace, dict) and vk_pace.get("pace_before_capture") is True:
            pace_wait_placement = "before_capture"
        elif sess.get("vk_pace_before_capture") is True or "--vk-pace-before-capture" in extra_args:
            pace_wait_placement = "before_capture"
        elif vk_actual_present_mode in ("fifo_latest", "fifo"):
            pace_wait_placement = "none"
        else:
            pace_wait_placement = "after_capture"
        acquire_p50 = float(req(vk_pace, "acquire_ms_p50", "vk_present_pacing") or 0.0)
        acquire_p95 = float(req(vk_pace, "acquire_ms_p95", "vk_present_pacing") or 0.0)
        acquire_max = float(req(vk_pace, "acquire_ms_max", "vk_present_pacing") or 0.0)
        acquire_over_5ms = int(req(vk_pace, "acquire_over_5ms", "vk_present_pacing") or 0)
        acquire_over_40ms = int(req(vk_pace, "acquire_over_40ms", "vk_present_pacing") or 0)
        dx12_wait_calls = int(req(vk_pace, "dx12_wait_calls", "vk_present_pacing") or 0)
        if dx12_wait_calls > 0:
            dx12_wait_p50 = float(req(vk_pace, "dx12_wait_ms_p50", "vk_present_pacing") or 0.0)
            dx12_wait_p95 = float(req(vk_pace, "dx12_wait_ms_p95", "vk_present_pacing") or 0.0)
            dx12_wait_max = float(req(vk_pace, "dx12_wait_ms_max", "vk_present_pacing") or 0.0)
            dx12_wait_over_5ms = int(req(vk_pace, "dx12_wait_over_5ms", "vk_present_pacing") or 0)
            dx12_wait_over_40ms = int(req(vk_pace, "dx12_wait_over_40ms", "vk_present_pacing") or 0)
        else:
            # Verify keys exist on Vulkan session logs, but store None ("n/a") when 0 waits occurred.
            req(vk_pace, "dx12_wait_ms_p50", "vk_present_pacing")
            req(vk_pace, "dx12_wait_ms_p95", "vk_present_pacing")
            req(vk_pace, "dx12_wait_ms_max", "vk_present_pacing")
            req(vk_pace, "dx12_wait_over_5ms", "vk_present_pacing")
            req(vk_pace, "dx12_wait_over_40ms", "vk_present_pacing")
    elif presentation == "dx12":
        # r35 Step 1a: DX12 waits on its frame-latency handle before capture and records
        # live_stages_ms.admission_wait (or root admission_wait). Never fabricate 0 when absent!
        ls = sess.get("live_stages_ms")
        aw = (ls.get("admission_wait") if isinstance(ls, dict) else None) or sess.get("admission_wait")
        if isinstance(aw, dict) and int(aw.get("n") or 0) > 0:
            if aw.get("p50") is not None:
                present_wait_p50 = float(aw["p50"])
            if aw.get("p95") is not None:
                present_wait_p95 = float(aw["p95"])
            pace_wait_placement = "before_capture"
        else:
            pace_wait_placement = "n/a"

    dx12_active_share_pct: float | None = None
    dx12_late_draw_rate_pct: float | None = None
    pace_before_active_pct: float | None = None
    vk_tier0_pct: float | None = None
    vk_tier1_pct: float | None = None
    vk_tier2_pct: float | None = None
    vk_tier2_blocked: int | None = None
    vk_tier2_gate: str | None = None
    vk_gate_fps_ewma: float | None = None
    vk_gate_fps_mean: float | None = None
    vk_gate_fps_p50: float | None = None
    vk_gate_fps_dropped_adjusted: int | None = None
    vk_single_submit_pct: float | None = None

    denom_frames = vk_frames if vk_frames > 0 else presents
    if presentation == "vulkan" and vk_dx12_submits is not None:
        if denom_frames > 0:
            dx12_active_share_pct = min(100.0, 100.0 * float(vk_dx12_submits) / float(denom_frames))
        if vk_dx12_submits > 0 and vk_dx12_late_draw_fallbacks is not None:
            dx12_late_draw_rate_pct = 100.0 * float(vk_dx12_late_draw_fallbacks) / float(vk_dx12_submits)

    if presentation == "vulkan":
        if isinstance(vk_pace, dict) and "pace_before_capture_active_frames" in vk_pace and denom_frames > 0:
            pace_before_active_pct = min(
                100.0, 100.0 * float(vk_pace.get("pace_before_capture_active_frames") or 0) / float(denom_frames)
            )
        vk_cs = sess.get("vk_contention_stats")
        if isinstance(vk_cs, dict) and vk_cs.get("enabled"):
            ft0 = int(vk_cs.get("frames_tier0") or 0)
            ft1 = int(vk_cs.get("frames_tier1") or 0)
            ft2 = int(vk_cs.get("frames_tier2") or 0)
            ft_tot = ft0 + ft1 + ft2
            if ft_tot > 0:
                vk_tier0_pct = 100.0 * ft0 / ft_tot
                vk_tier1_pct = 100.0 * ft1 / ft_tot
                vk_tier2_pct = 100.0 * ft2 / ft_tot
            vk_tier2_blocked = int(vk_cs.get("tier2_fps_blocked") or 0)
            if vk_cs.get("tier2_gate") is not None:
                vk_tier2_gate = str(vk_cs["tier2_gate"])
            if vk_cs.get("gate_fps_ewma") is not None and float(vk_cs["gate_fps_ewma"]) > 0.0:
                vk_gate_fps_ewma = float(vk_cs["gate_fps_ewma"])
            if vk_cs.get("gate_fps_mean") is not None and float(vk_cs["gate_fps_mean"]) > 0.0:
                vk_gate_fps_mean = float(vk_cs["gate_fps_mean"])
            if vk_cs.get("gate_fps_p50") is not None and float(vk_cs["gate_fps_p50"]) > 0.0:
                vk_gate_fps_p50 = float(vk_cs["gate_fps_p50"])
            if vk_cs.get("dropped_adjusted_frames") is not None:
                vk_gate_fps_dropped_adjusted = int(vk_cs["dropped_adjusted_frames"])
        pig = None
        early = None
        if isinstance(vk_pace, dict) and "proxy_piggybacked" in vk_pace and "proxy_early" in vk_pace:
            pig = int(vk_pace.get("proxy_piggybacked") or 0)
            early = int(vk_pace.get("proxy_early") or 0)
        elif isinstance(hyb, dict) and isinstance(hyb.get("vk_direct"), dict):
            vd = hyb["vk_direct"]
            if "proxy_piggybacked" in vd and "proxy_early" in vd:
                pig = int(vd.get("proxy_piggybacked") or 0)
                early = int(vd.get("proxy_early") or 0)
        if pig is not None and early is not None and (pig + early) > 0:
            vk_single_submit_pct = 100.0 * float(pig) / float(pig + early)

    fills_presented = int((fw_stats or {}).get("fills_presented") or 0) if isinstance(fw_stats, dict) else 0
    if "--vk-framewarp" in extra_args and not isinstance(fw_stats, dict):
        missing.append("root.vk_framewarp_stats")

    # r37 Steps 1, 2, 3, 5: flow shedding, draw stages, motion-match eval, and 6-stage pickup breakdown
    vk_flow_shed_pct: float | None = None
    vk_flow_shed_switches: int | None = (
        int(sess["vk_flow_steps_shed_switches"])
        if sess.get("vk_flow_steps_shed_switches") is not None else None
    )
    if presentation == "vulkan" and sess.get("vk_flow_steps_suspended_frames") is not None and denom_frames > 0:
        vk_flow_shed_pct = min(
            100.0, 100.0 * float(sess["vk_flow_steps_suspended_frames"]) / float(denom_frames)
        )

    mt_flow = ((ah or {}).get("motion_telemetry") or {}).get("flow_steps") if isinstance(ah, dict) else None
    vk_flow_backend = str(mt_flow["backend"]) if isinstance(mt_flow, dict) and mt_flow.get("backend") else None
    vk_flow_mode = str(mt_flow["mode"]) if isinstance(mt_flow, dict) and mt_flow.get("mode") else None
    vk_flow_steps_recorded = int(mt_flow["steps_recorded"]) if isinstance(mt_flow, dict) and mt_flow.get("steps_recorded") is not None else None
    vk_flow_chains_built = int(mt_flow["chains_built"]) if isinstance(mt_flow, dict) and mt_flow.get("chains_built") is not None else None
    vk_flow_chain_triggers = int(mt_flow["chain_triggers"]) if isinstance(mt_flow, dict) and mt_flow.get("chain_triggers") is not None else None

    hyb_flow = (hyb or {}).get("vk_flow") if isinstance(hyb, dict) else None
    vk_flow_catchup_waits = int(hyb_flow["catchup_waits"]) if isinstance(hyb_flow, dict) and hyb_flow.get("catchup_waits") is not None else None
    vk_flow_catchup_ready = int(hyb_flow["catchup_already_ready"]) if isinstance(hyb_flow, dict) and hyb_flow.get("catchup_already_ready") is not None else None
    vk_flow_inline_draws = int(hyb_flow["inline_step_draws"]) if isinstance(hyb_flow, dict) and hyb_flow.get("inline_step_draws") is not None else None
    vk_flow_step_gpu_p50: float | None = None
    vk_flow_step_gpu_p95: float | None = None
    if isinstance(hyb_flow, dict) and int(hyb_flow.get("step_gpu_ms_samples") or 0) > 0:
        if hyb_flow.get("step_gpu_ms_p50") is not None:
            vk_flow_step_gpu_p50 = float(hyb_flow["step_gpu_ms_p50"])
        if hyb_flow.get("step_gpu_ms_p95") is not None:
            vk_flow_step_gpu_p95 = float(hyb_flow["step_gpu_ms_p95"])

    vk_cu = sess.get("vk_flow_catchup") if isinstance(sess.get("vk_flow_catchup"), dict) else None
    vk_catchup_guessed = int(vk_cu["steps_guessed"]) if vk_cu and vk_cu.get("steps_guessed") is not None else None
    vk_catchup_too_old = int(vk_cu["steps_too_old"]) if vk_cu and vk_cu.get("steps_too_old") is not None else None
    vk_catchup_jobs_dropped = int(vk_cu["jobs_dropped"]) if vk_cu and vk_cu.get("jobs_dropped") is not None else None
    vk_catchup_ring_skips = int(vk_cu["ring_wait_skips"]) if vk_cu and vk_cu.get("ring_wait_skips") is not None else None
    vk_catchup_age_p50 = float(vk_cu["step_age_ms_p50"]) if vk_cu and int(vk_cu.get("step_age_samples") or 0) > 0 and vk_cu.get("step_age_ms_p50") is not None else None
    vk_catchup_age_p95 = float(vk_cu["step_age_ms_p95"]) if vk_cu and int(vk_cu.get("step_age_samples") or 0) > 0 and vk_cu.get("step_age_ms_p95") is not None else None

    dx_dt = sess.get("dx12_draw_timers") if isinstance(sess.get("dx12_draw_timers"), dict) else None
    dx12_dt_ok = bool(dx_dt and dx_dt.get("enabled") and int(dx_dt.get("samples") or 0) > 0)
    dx12_draw_samples = int(dx_dt["samples"]) if dx12_dt_ok else None
    dx12_draw_wait_p50 = float(dx_dt["submit_to_gpu_start_p50_ms"]) if dx12_dt_ok and dx_dt.get("submit_to_gpu_start_p50_ms") is not None else None
    dx12_draw_wait_p95 = float(dx_dt["submit_to_gpu_start_p95_ms"]) if dx12_dt_ok and dx_dt.get("submit_to_gpu_start_p95_ms") is not None else None
    dx12_draw_gpu_p50 = float(dx_dt["gpu_start_to_end_p50_ms"]) if dx12_dt_ok and dx_dt.get("gpu_start_to_end_p50_ms") is not None else None
    dx12_draw_gpu_p95 = float(dx_dt["gpu_start_to_end_p95_ms"]) if dx12_dt_ok and dx_dt.get("gpu_start_to_end_p95_ms") is not None else None
    dx12_draw_o10_pct = float(dx_dt["draw_over_10ms_pct"]) if dx12_dt_ok and dx_dt.get("draw_over_10ms_pct") is not None else None
    dx12_draw_step_p50 = float(dx_dt["step_ms_p50"]) if dx12_dt_ok and dx_dt.get("step_ms_p50") is not None else None
    dx12_draw_step_p95 = float(dx_dt["step_ms_p95"]) if dx12_dt_ok and dx_dt.get("step_ms_p95") is not None else None
    dx12_draw_flow_p50 = float(dx_dt["flow_ms_p50"]) if dx12_dt_ok and dx_dt.get("flow_ms_p50") is not None else None
    dx12_draw_recon_p50 = float(dx_dt["recon_ms_p50"]) if dx12_dt_ok and dx_dt.get("recon_ms_p50") is not None else None

    hyb_dx_flow = (hyb or {}).get("dx12_flow") if isinstance(hyb, dict) else None
    dx12_inline_step_draws = int(hyb_dx_flow["inline_step_draws"]) if isinstance(hyb_dx_flow, dict) and hyb_dx_flow.get("inline_step_draws") is not None else None
    hyb_bal = (hyb or {}).get("balance") if isinstance(hyb, dict) else None
    dx12_router_graphics = int(hyb_bal["graphics"]) if isinstance(hyb_bal, dict) and hyb_bal.get("graphics") is not None else None
    dx12_router_compute = int(hyb_bal["compute"]) if isinstance(hyb_bal, dict) and hyb_bal.get("compute") is not None else None
    dx12_router_rejected = int(hyb_bal["rejected"]) if isinstance(hyb_bal, dict) and hyb_bal.get("rejected") is not None else None
    dx12_router_slow = int(hyb_bal["slow"]) if isinstance(hyb_bal, dict) and hyb_bal.get("slow") is not None else None

    ssb = sess.get("sync_stage_breakdown") if isinstance(sess.get("sync_stage_breakdown"), dict) else None
    sync_stage_breakdown: dict | None = None
    if isinstance(ssb, dict) and int(ssb.get("samples") or 0) > 0:
        def _sp(k: str) -> dict | None:
            d = ssb.get(k)
            if not isinstance(d, dict) or int(d.get("n") or 0) <= 0:
                return None
            return {
                "p50": round(float(d["p50"]), 2) if d.get("p50") is not None else None,
                "p95": round(float(d["p95"]), 2) if d.get("p95") is not None else None,
            }
        sync_stage_breakdown = {
            "samples": int(ssb["samples"]),
            "capture_ms": _sp("capture_ms"),
            "capture_lead_ms": _sp("capture_lead_ms"),
            "proxy_ms": _sp("proxy_ms"),
            "npu_ms": _sp("npu_ms"),
            "draw_ms": _sp("draw_ms"),
            "present_ms": _sp("present_ms"),
            "present_wait_ms": _sp("present_wait_ms"),
            "acquire_ms": _sp("acquire_ms"),
            "total_ms": _sp("total_ms"),
        }
    st_th = sess.get("sync_thermal") if isinstance(sess.get("sync_thermal"), dict) else None
    sync_thermal_hot_frames = int(st_th.get("hot_frames") or 0) if isinstance(st_th, dict) else None
    sync_thermal_stride_skips = int(st_th.get("stride_skips") or 0) if isinstance(st_th, dict) else None

    stg = (hyb or {}).get("vk_stage_summary") if isinstance(hyb, dict) else None
    vk_stage_flow_p50 = float(stg["flow_ms_p50"]) if isinstance(stg, dict) and int(stg.get("samples") or 0) > 0 and stg.get("flow_ms_p50") is not None else None
    vk_stage_flow_p95 = float(stg["flow_ms_p95"]) if isinstance(stg, dict) and int(stg.get("samples") or 0) > 0 and stg.get("flow_ms_p95") is not None else None
    vk_stage_flow_o10 = float(stg["flow_over_10ms_pct"]) if isinstance(stg, dict) and int(stg.get("samples") or 0) > 0 and stg.get("flow_over_10ms_pct") is not None else None
    vk_stage_recon_p50 = float(stg["recon_ms_p50"]) if isinstance(stg, dict) and int(stg.get("samples") or 0) > 0 and stg.get("recon_ms_p50") is not None else None
    vk_stage_recon_p95 = float(stg["recon_ms_p95"]) if isinstance(stg, dict) and int(stg.get("samples") or 0) > 0 and stg.get("recon_ms_p95") is not None else None
    vk_stage_recon_o10 = float(stg["recon_over_10ms_pct"]) if isinstance(stg, dict) and int(stg.get("samples") or 0) > 0 and stg.get("recon_over_10ms_pct") is not None else None
    vk_stage_draw_p50 = float(stg["draw_ms_p50"]) if isinstance(stg, dict) and int(stg.get("samples") or 0) > 0 and stg.get("draw_ms_p50") is not None else None
    vk_stage_draw_p95 = float(stg["draw_ms_p95"]) if isinstance(stg, dict) and int(stg.get("samples") or 0) > 0 and stg.get("draw_ms_p95") is not None else None

    mme = (ah or {}).get("motion_match_eval") if isinstance(ah, dict) else None
    mme_enabled = bool(mme.get("enabled")) if isinstance(mme, dict) else False
    mme_samples = int(mme.get("samples") or 0) if isinstance(mme, dict) else 0
    mme_gpu_flow_samples = int(mme.get("gpu_flow_samples") or 0) if isinstance(mme, dict) else 0
    mme_eval_ms_p50: float | None = None
    mme_eval_ms_p95: float | None = None
    mme_bad_pct: float | None = None
    mme_bad_moving_pct: float | None = None
    mme_bad_still_pct: float | None = None
    mme_gave_up_pct: float | None = None
    mme_moving_share_pct: float | None = None
    mme_by_age: dict | None = None
    if isinstance(mme, dict) and mme_enabled and mme_samples > 0:
        ov_m = mme.get("overall") if isinstance(mme.get("overall"), dict) else {}
        if mme.get("eval_ms_p50") is not None:
            mme_eval_ms_p50 = float(mme["eval_ms_p50"])
        if mme.get("eval_ms_p95") is not None:
            mme_eval_ms_p95 = float(mme["eval_ms_p95"])
        if int(ov_m.get("tiles_total") or 0) > 0:
            mme_bad_pct = float(ov_m.get("bad_pct") or 0.0)
            mme_gave_up_pct = float(ov_m.get("gave_up_pct") or 0.0)
            mme_moving_share_pct = float(ov_m.get("moving_share_pct") or 0.0)
        if int(ov_m.get("tiles_moving") or 0) > 0:
            mme_bad_moving_pct = float(ov_m.get("bad_moving_pct") or 0.0)
        if int(ov_m.get("tiles_still") or 0) > 0:
            mme_bad_still_pct = float(ov_m.get("bad_still_pct") or 0.0)
        if isinstance(mme.get("by_age"), dict):
            mme_by_age = {
                k: {
                    "frames": int(v.get("frames") or 0),
                    "bad_moving_pct": round(float(v.get("bad_moving_pct") or 0.0), 2) if int(v.get("tiles_moving") or 0) > 0 else None,
                    "bad_still_pct": round(float(v.get("bad_still_pct") or 0.0), 2) if int(v.get("tiles_still") or 0) > 0 else None,
                    "gave_up_pct": round(float(v.get("gave_up_pct") or 0.0), 2) if int(v.get("tiles_total") or 0) > 0 else None,
                }
                for k, v in mme["by_age"].items() if isinstance(v, dict)
            }

    pb = (ah or {}).get("pickup_breakdown") if isinstance(ah, dict) else None
    pickup_breakdown: dict | None = None
    if isinstance(pb, dict) and int(pb.get("samples") or 0) > 0:
        def _st(key: str) -> dict | None:
            d = pb.get(key)
            if not isinstance(d, dict) or int(d.get("n") or 0) <= 0:
                return None
            return {
                "n": int(d["n"]),
                "p50": round(float(d["p50"]), 2) if d.get("p50") is not None else None,
                "p95": round(float(d["p95"]), 2) if d.get("p95") is not None else None,
            }
        pickup_breakdown = {
            "samples": int(pb["samples"]),
            "piggybacked_pct": round(float(pb.get("piggybacked_pct") or 0.0), 1),
            "via_dx12_pct": round(float(pb.get("via_dx12_pct") or 0.0), 1),
            "npu_busy_at_queue_pct": round(float(pb.get("npu_busy_at_queue_pct") or 0.0), 1),
            "gpu_ion_lifted_pct": round(float(pb.get("gpu_ion_lifted_pct") or 0.0), 1),
            "capture_wait_ms": _st("capture_wait_ms"),
            "capture_to_proxy_submit_ms": _st("capture_to_proxy_submit_ms"),
            "proxy_wall_ms": _st("proxy_wall_ms"),
            "gpu_queue_wait_ms": _st("gpu_queue_wait_ms"),
            "proxy_gpu_ms": _st("proxy_gpu_ms"),
            "ion_lift_gpu_ms": _st("ion_lift_gpu_ms"),
            "observer_unpack_ms": _st("observer_unpack_ms"),
            "worker_wakeup_ms": _st("worker_wakeup_ms"),
            "worker_wakeup_idle_ms": _st("worker_wakeup_idle_ms"),
            "ion_lift_cpu_ms": _st("ion_lift_cpu_ms"),
            "total_pickup_ms": _st("total_pickup_ms"),
        }

    def _r(val: float | None, ndigits: int) -> float | None:
        return round(val, ndigits) if val is not None else None

    out = {
        "duration_s": round(dur, 2),
        "presents_ok": presents,
        "disp_fps": round((presents / dur) if dur > 0 else 0.0, 2),
        "game_fps": round(game_fps, 2),
        "fresh_s": round(fresh_s, 2),
        "age_p50_ms": round(age_p50, 2),
        "age_p95_ms": round(age_p95, 2),
        "gap_p95_ms": round(gap_p95, 2),
        "gap_p99_ms": _r(gap_p99, 2),
        "long_gap_share_pct": _r(long_gap_share_pct, 2),
        "vk_tier0_pct": _r(vk_tier0_pct, 1),
        "vk_tier1_pct": _r(vk_tier1_pct, 1),
        "vk_tier2_pct": _r(vk_tier2_pct, 1),
        "vk_tier2_blocked": vk_tier2_blocked,
        "vk_tier2_gate": vk_tier2_gate,
        "vk_single_submit_pct": _r(vk_single_submit_pct, 1),
        "vk_gate_fps_ewma": _r(vk_gate_fps_ewma, 2),
        "vk_gate_fps_mean": _r(vk_gate_fps_mean, 2),
        "vk_gate_fps_p50": _r(vk_gate_fps_p50, 2),
        "vk_gate_fps_dropped_adjusted": vk_gate_fps_dropped_adjusted,
        "pace_before_active_pct": _r(pace_before_active_pct, 1),
        "preset": (cfg or {}).get("preset") or "",
        "foveated_preset": (cfg or {}).get("foveated_preset") or "",
        "foveation_enabled": bool(((cfg or {}).get("foveation") or {}).get("enabled")),
        "foveation_single": str(((cfg or {}).get("foveation") or {}).get("single") or ""),
        "thermal_relative_caps": bool(sess.get("thermal_relative_caps")),
        "thermal_state": sess.get("thermal_state") or "",
        "dx12_frames": dx12_frames,
        "vk_frames": vk_frames,
        "cpu_frames": cpu_frames,
        "dx12_failed": bool(sess.get("dx12_failed")),
        "vk_failed": bool(sess.get("vk_failed")),
        "vk_faults": int((vk_rec or {}).get("total_faults") or 0) if isinstance(vk_rec, dict) else 0,
        "vk_actual_present_mode": vk_actual_present_mode,
        "vk_dx12_mode": vk_dx12_mode_str if presentation == "vulkan" else None,
        "vk_dx12_submits": vk_dx12_submits,
        "vk_dx12_waits_skipped": vk_dx12_waits_skipped,
        "vk_dx12_busy_skips": vk_dx12_busy_skips,
        "vk_dx12_late_draw_fallbacks": vk_dx12_late_draw_fallbacks,
        "dx12_active_share_pct": _r(dx12_active_share_pct, 2),
        "dx12_late_draw_rate_pct": _r(dx12_late_draw_rate_pct, 2),
        "dx12_service_backoffs": vk_dx12_service_backoffs,
        "dx12_service_reprobes": vk_dx12_service_reprobes,
        "vk_dx12_service_p50_ms": _r(vk_dx12_service_p50, 2),
        "vk_dx12_service_p95_ms": _r(vk_dx12_service_p95, 2),
        "vk_dx12_gpu_p50_ms": _r(vk_dx12_gpu_p50, 2),
        "vk_dx12_gpu_p95_ms": _r(vk_dx12_gpu_p95, 2),
        "vk_dx12_auto_on": vk_dx12_auto_on,
        "vk_dx12_auto_off": vk_dx12_auto_off,
        "vk_dx12_adaptive_wait_enabled": (bool(sess["vk_dx12_input"].get("adaptive_wait_enabled")) if isinstance(sess.get("vk_dx12_input"), dict) and "adaptive_wait_enabled" in sess["vk_dx12_input"] else None),
        "vk_dx12_adaptive_wait_ms_last": (int(sess["vk_dx12_input"].get("adaptive_wait_ms_last") or 0) if isinstance(sess.get("vk_dx12_input"), dict) and "adaptive_wait_ms_last" in sess["vk_dx12_input"] else None),
        "vk_dx12_adaptive_wait_rises": (int(sess["vk_dx12_input"].get("adaptive_wait_rises") or 0) if isinstance(sess.get("vk_dx12_input"), dict) and "adaptive_wait_rises" in sess["vk_dx12_input"] else None),
        "vk_dx12_adaptive_wait_decays": (int(sess["vk_dx12_input"].get("adaptive_wait_decays") or 0) if isinstance(sess.get("vk_dx12_input"), dict) and "adaptive_wait_decays" in sess["vk_dx12_input"] else None),
        "vk_dx12_adaptive_wait_svc_p95_ms": (_r(float(sess["vk_dx12_input"]["adaptive_wait_svc_p95_ms"]), 2) if isinstance(sess.get("vk_dx12_input"), dict) and sess["vk_dx12_input"].get("adaptive_wait_svc_p95_ms") is not None else None),
        "vk_flow_8x8": (bool((sess.get("vk_flow_catchup") or {}).get("vk_flow_8x8")) if isinstance(sess.get("vk_flow_catchup"), dict) and "vk_flow_8x8" in sess["vk_flow_catchup"] else None),
        "dx12_flow_8x8": (bool(sess["dx12_flow_8x8"]) if "dx12_flow_8x8" in sess else None),
        "vk_late_apex_caps": (sess.get("vk_late_apex_caps") if isinstance(sess.get("vk_late_apex_caps"), str) else None),
        "late_apex_hit_oracle_pct": (_r(float(sess["late_apex_shadow"]["hit_rate_oracle_pct"]), 2) if isinstance(sess.get("late_apex_shadow"), dict) and sess["late_apex_shadow"].get("enabled") and sess["late_apex_shadow"].get("draws_with_gpu_ts", 0) > 0 else None),
        "late_apex_hit_feasible_pct": (_r(float(sess["late_apex_shadow"]["hit_rate_feasible_pct"]), 2) if isinstance(sess.get("late_apex_shadow"), dict) and sess["late_apex_shadow"].get("enabled") and sess["late_apex_shadow"].get("draws_with_gpu_ts", 0) > 0 else None),
        "late_apex_own_frame_pct": (_r(float(sess["late_apex_shadow"]["own_frame_hit_feasible_pct"]), 2) if isinstance(sess.get("late_apex_shadow"), dict) and sess["late_apex_shadow"].get("enabled") and sess["late_apex_shadow"].get("draws_with_gpu_ts", 0) > 0 else None),
        "late_apex_recov_age_p50_ms": (_r(float(sess["late_apex_shadow"]["recoverable_feasible_p50_hit_ms"]), 2) if isinstance(sess.get("late_apex_shadow"), dict) and sess["late_apex_shadow"].get("enabled") and sess["late_apex_shadow"].get("draws_with_newer_feasible", 0) > 0 else None),
        "late_apex_unused_inf_pct": (_r(float(sess["late_apex_shadow"]["unused_inference_pct"]), 2) if isinstance(sess.get("late_apex_shadow"), dict) and sess["late_apex_shadow"].get("enabled") and sess["late_apex_shadow"].get("corrections_published", 0) > 0 else None),
        "late_apex_recon_preempted_pct": (_r(float(sess["late_apex_shadow"]["recon_preempted_pct"]), 2) if isinstance(sess.get("late_apex_shadow"), dict) and sess["late_apex_shadow"].get("enabled") and sess["late_apex_shadow"].get("draws_with_gpu_ts", 0) > 0 else None),
        "vk_late_apex_mode": (sess["vk_late_apex"].get("mode") if isinstance(sess.get("vk_late_apex"), dict) else None),
        "vk_late_apex_hits": (int(sess["vk_late_apex"].get("wait_hits") or 0) if isinstance(sess.get("vk_late_apex"), dict) and sess["vk_late_apex"].get("mode") == "deferred" else None),
        "vk_late_apex_own_catches": (int(sess["vk_late_apex"].get("own_frame_catches") or 0) if isinstance(sess.get("vk_late_apex"), dict) and sess["vk_late_apex"].get("mode") == "deferred" else None),
        "vk_late_apex_hit_rate_pct": (_r(float(sess["vk_late_apex"]["hit_rate_pct"]), 1) if isinstance(sess.get("vk_late_apex"), dict) and sess["vk_late_apex"].get("mode") == "deferred" and sess["vk_late_apex"].get("wait_attempts", 0) > 0 else None),
        "vk_corr_ring_uploads": (int(sess["vk_corr_ring"].get("uploads_performed") or 0) if isinstance(sess.get("vk_corr_ring"), dict) else None),
        "vk_corr_ring_reused": (int(sess["vk_corr_ring"].get("uploads_reused") or 0) if isinstance(sess.get("vk_corr_ring"), dict) else None),
        "vk_corr_ring_saved_mb": (_r(float(sess["vk_corr_ring"].get("bytes_saved_by_reuse") or 0) / (1024.0 * 1024.0), 1) if isinstance(sess.get("vk_corr_ring"), dict) else None),
        "vk_c2s_breakdown": (sess["vk_c2s_breakdown"] if isinstance(sess.get("vk_c2s_breakdown"), dict) and int(sess["vk_c2s_breakdown"].get("samples") or 0) > 0 else None),
        "effective_queue_depth": (
            (2 if vk_actual_present_mode == "fifo_wait2" else (1 if vk_actual_present_mode == "fifo_wait1" else (0 if vk_actual_present_mode in ("fifo", "fifo_latest") else None)))
            if presentation == "vulkan"
            else (2 if mode == "async" else 1)
        ),
        "pace_wait_placement": pace_wait_placement,
        "pace_before_mode": (vk_pace.get("pace_before_capture_mode") if isinstance(vk_pace, dict) else None),
        "pace_before_auto_on": (int(vk_pace.get("pace_before_capture_auto_on") or 0) if isinstance(vk_pace, dict) and "pace_before_capture_auto_on" in vk_pace else None),
        "pace_before_auto_off": (int(vk_pace.get("pace_before_capture_auto_off") or 0) if isinstance(vk_pace, dict) and "pace_before_capture_auto_off" in vk_pace else None),
        "pace_before_active_frames": (int(vk_pace.get("pace_before_capture_active_frames") or 0) if isinstance(vk_pace, dict) and "pace_before_capture_active_frames" in vk_pace else None),
        "vk_flow_steps_suspended_frames": (int(sess.get("vk_flow_steps_suspended_frames") or 0) if "vk_flow_steps_suspended_frames" in sess else None),
        "vk_flow_shed_pct": _r(vk_flow_shed_pct, 1),
        "vk_flow_shed_switches": vk_flow_shed_switches,
        "vk_flow_backend": vk_flow_backend,
        "vk_flow_mode": vk_flow_mode,
        "vk_flow_steps_recorded": vk_flow_steps_recorded,
        "vk_flow_chains_built": vk_flow_chains_built,
        "vk_flow_chain_triggers": vk_flow_chain_triggers,
        "vk_flow_catchup_waits": vk_flow_catchup_waits,
        "vk_flow_catchup_ready": vk_flow_catchup_ready,
        "vk_flow_step_gpu_p50_ms": _r(vk_flow_step_gpu_p50, 3),
        "vk_flow_step_gpu_p95_ms": _r(vk_flow_step_gpu_p95, 3),
        "vk_stage_flow_p50_ms": _r(vk_stage_flow_p50, 3),
        "vk_stage_flow_p95_ms": _r(vk_stage_flow_p95, 3),
        "vk_stage_flow_over10_pct": _r(vk_stage_flow_o10, 2),
        "vk_stage_recon_p50_ms": _r(vk_stage_recon_p50, 3),
        "vk_stage_recon_p95_ms": _r(vk_stage_recon_p95, 3),
        "vk_stage_recon_over10_pct": _r(vk_stage_recon_o10, 2),
        "vk_stage_draw_p50_ms": _r(vk_stage_draw_p50, 3),
        "vk_stage_draw_p95_ms": _r(vk_stage_draw_p95, 3),
        "vk_flow_inline_draws": vk_flow_inline_draws,
        "vk_catchup_steps_guessed": vk_catchup_guessed,
        "vk_catchup_steps_too_old": vk_catchup_too_old,
        "vk_catchup_jobs_dropped": vk_catchup_jobs_dropped,
        "vk_catchup_ring_skips": vk_catchup_ring_skips,
        "vk_catchup_step_age_p50_ms": _r(vk_catchup_age_p50, 2),
        "vk_catchup_step_age_p95_ms": _r(vk_catchup_age_p95, 2),
        "dx12_draw_samples": dx12_draw_samples,
        "dx12_draw_wait_p50_ms": _r(dx12_draw_wait_p50, 3),
        "dx12_draw_wait_p95_ms": _r(dx12_draw_wait_p95, 3),
        "dx12_draw_gpu_p50_ms": _r(dx12_draw_gpu_p50, 3),
        "dx12_draw_gpu_p95_ms": _r(dx12_draw_gpu_p95, 3),
        "dx12_draw_over10_pct": _r(dx12_draw_o10_pct, 2),
        "dx12_draw_step_p50_ms": _r(dx12_draw_step_p50, 3),
        "dx12_draw_step_p95_ms": _r(dx12_draw_step_p95, 3),
        "dx12_draw_flow_p50_ms": _r(dx12_draw_flow_p50, 3),
        "dx12_draw_recon_p50_ms": _r(dx12_draw_recon_p50, 3),
        "dx12_inline_step_draws": dx12_inline_step_draws,
        "dx12_router_graphics": dx12_router_graphics,
        "dx12_router_compute": dx12_router_compute,
        "dx12_router_rejected": dx12_router_rejected,
        "dx12_router_slow": dx12_router_slow,
        "sync_stage_breakdown": sync_stage_breakdown,
        "sync_thermal_hot_frames": sync_thermal_hot_frames,
        "sync_thermal_stride_skips": sync_thermal_stride_skips,
        "vk_contend_shed_flow": (bool(sess.get("vk_contend_shed_flow")) if "vk_contend_shed_flow" in sess else None),
        "mme_enabled": mme_enabled,
        "mme_samples": mme_samples if mme_enabled else None,
        "mme_gpu_flow_samples": mme_gpu_flow_samples if mme_enabled else None,
        "mme_eval_ms_p50": _r(mme_eval_ms_p50, 3),
        "mme_eval_ms_p95": _r(mme_eval_ms_p95, 3),
        "mme_bad_pct": _r(mme_bad_pct, 2),
        "mme_bad_moving_pct": _r(mme_bad_moving_pct, 2),
        "mme_bad_still_pct": _r(mme_bad_still_pct, 2),
        "mme_gave_up_pct": _r(mme_gave_up_pct, 2),
        "mme_moving_share_pct": _r(mme_moving_share_pct, 2),
        "mme_by_age": mme_by_age,
        "pickup_breakdown": pickup_breakdown,
        "vk_tile_mem": (bool(sess.get("vk_tile_mem")) if "vk_tile_mem" in sess else None),
        "dx12_foveate_area": (bool(sess.get("dx12_foveate_area")) if "dx12_foveate_area" in sess else None),
        "pace_wait_p50_ms": _r(present_wait_p50, 3),
        "pace_wait_p95_ms": _r(present_wait_p95, 3),
        "present_wait_p50_ms": _r(present_wait_p50, 3),
        "present_wait_p95_ms": _r(present_wait_p95, 3),
        "present_wait_max_ms": _r(present_wait_max, 3),
        "present_wait_over_5ms": present_wait_over_5ms,
        "present_wait_over_40ms": present_wait_over_40ms,
        "acquire_p50_ms": _r(acquire_p50, 3),
        "acquire_p95_ms": _r(acquire_p95, 3),
        "acquire_max_ms": _r(acquire_max, 3),
        "acquire_over_5ms": acquire_over_5ms,
        "acquire_over_40ms": acquire_over_40ms,
        "dx12_wait_calls": dx12_wait_calls,
        "dx12_wait_p50_ms": _r(dx12_wait_p50, 3),
        "dx12_wait_p95_ms": _r(dx12_wait_p95, 3),
        "dx12_wait_max_ms": _r(dx12_wait_max, 3),
        "dx12_wait_over_5ms": dx12_wait_over_5ms,
        "dx12_wait_over_40ms": dx12_wait_over_40ms,
        "sync_overlapped": sync_overlapped,
        "npu_pickup_p50_ms": _r(npu_pickup_p50, 2),
        "npu_pickup_p95_ms": _r(npu_pickup_p95, 2),
        "fills_presented": fills_presented,
        "occluded": int((cnt or {}).get("present_occluded") or 0),
    }
    return out, missing


def beep(freq: int = 880, dur: int = 120) -> None:
    try:
        winsound.Beep(freq, dur)
    except Exception:
        pass


def beep_done() -> None:
    for f, d in ((659, 120), (880, 120), (1318, 240)):
        beep(f, d)
        time.sleep(0.05)


def check_ac_power() -> tuple[int, int]:
    class SYSTEM_POWER_STATUS(ct.Structure):
        _fields_ = [
            ("ACLineStatus", ct.c_byte),
            ("BatteryFlag", ct.c_byte),
            ("BatteryLifePercent", ct.c_byte),
            ("SystemStatusFlag", ct.c_byte),
            ("BatteryLifeTime", ct.c_ulong),
            ("BatteryFullLifeTime", ct.c_ulong),
        ]

    sps = SYSTEM_POWER_STATUS()
    ct.windll.kernel32.GetSystemPowerStatus(ct.byref(sps))
    return int(sps.ACLineStatus), int(sps.BatteryLifePercent)


def find_game_window(needle: str) -> tuple[int, int, int, int, str]:
    u32 = ct.windll.user32
    u32.SetProcessDpiAwarenessContext(ct.c_void_p(-4))
    found: list[tuple[int, int, int, int, str]] = []
    low_needle = needle.lower()

    @ct.WINFUNCTYPE(wt.BOOL, wt.HWND, wt.LPARAM)
    def cb(hwnd, _):
        if u32.IsWindowVisible(hwnd):
            buf = ct.create_unicode_buffer(256)
            u32.GetWindowTextW(hwnd, buf, 256)
            if low_needle in buf.value.lower():
                r = wt.RECT()
                u32.GetWindowRect(hwnd, ct.byref(r))
                pid = wt.DWORD()
                u32.GetWindowThreadProcessId(hwnd, ct.byref(pid))
                found.append((int(hwnd), int(pid.value), int(r.right - r.left), int(r.bottom - r.top), buf.value))
        return True

    u32.EnumWindows(cb, 0)
    if not found:
        raise RuntimeError(f"Could not find visible window matching {needle!r}")
    found.sort(key=lambda x: x[2] * x[3], reverse=True)
    return found[0]


def mirrored_schedule(
    specs: list[tuple[str, str, str, str, list[str], bool]],
    *,
    blocks: int = 2,
) -> list[tuple[str, str, str, str, str, list[str], bool, int]]:
    """Build interleaved paired blocks (blocks >= 6 recommended for r33 live runs).
    Each output tuple is (tag, group, mode, presentation, preset, extra_args, expect_foveated, block_idx).
    """
    return bs.interleaved_blocks_schedule(specs, blocks=blocks)


def resolve_aa_noise(
    aa_map: dict[tuple[str, str], dict],
    mode: str,
    preset: str,
) -> dict | None:
    """Return matching same-mode, same-preset A/A noise floor dict (never cross-preset)."""
    return aa_map.get((mode.lower(), preset))


def load_aa_noise_map(summary_path: Path) -> dict[tuple[str, str], dict]:
    """Load (mode, preset) -> A/A noise dict from a saved benchmark summary.json."""
    data = json.loads(summary_path.read_text(encoding="utf-8"))
    out: dict[tuple[str, str], dict] = {}
    arms_by_phase: dict[str, list[dict]] = {}
    for arm in data.get("arms") or []:
        if isinstance(arm, dict) and arm.get("phase"):
            arms_by_phase.setdefault(str(arm["phase"]), []).append(arm)
    for pid, sm in (data.get("summaries") or {}).items():
        if not isinstance(sm, dict) or "_aa_noise" not in sm:
            continue
        key = sm.get("_aa_key")
        if isinstance(key, list) and len(key) == 2:
            out[(str(key[0]).lower(), str(key[1]))] = sm["_aa_noise"]
        elif pid in arms_by_phase and arms_by_phase[pid]:
            a0 = arms_by_phase[pid][0]
            out[(str(a0.get("mode", "")).lower(), str(a0.get("preset", "")))] = sm["_aa_noise"]
    return out


def get_git_commit_info() -> dict[str, Any]:
    """Return current git HEAD hash and dirty flag for stamping into every result file (r35 Step 7)."""
    try:
        sha = subprocess.check_output(
            ["git", "rev-parse", "HEAD"], cwd=str(ROOT), text=True, stderr=subprocess.DEVNULL
        ).strip()
        porcelain = subprocess.check_output(
            ["git", "status", "--porcelain"], cwd=str(ROOT), text=True, stderr=subprocess.DEVNULL
        ).strip()
        return {"commit": sha, "short": sha[:7], "dirty": bool(porcelain)}
    except Exception:
        return {"commit": "unknown", "short": "unknown", "dirty": True}


def build_plan(args: argparse.Namespace) -> list[tuple[str, str, list[tuple[str, str, str, str, str, list[str], bool]]]]:
    """Return ordered list of (phase_id, description, scheduled_arms)."""
    want = set(args.phases)
    if "all" in want:
        want = {"step1", "step4", "step5"}
        if args.hot_60fps_title:
            want.add("step1_60fps")
    if "r35_all" in want:
        want.discard("r35_all")
        want.update({"r35_7a_async", "r35_7b_auto_long", "r35_7c_sync", "r35_7d_pace_before"})
    if "r36_all" in want:
        want.discard("r36_all")
        want.update({"r36_kcd2_gap", "r36_clair_cliff", "r36_dx12_fov_area"})
    if "r37_kcd2_diag" in want:
        want.discard("r37_kcd2_diag")
        want.update({"r37_step2_flow", "r37_step3_pickup", "r37_step4_pace", "r37_step5_framewarp", "r37_step6_dx12_fov"})
    if "r37_step7_final" in want:
        want.discard("r37_step7_final")
        want.update({"r37_step7a_async", "r37_step7b_long", "r37_step7c_sync"})

    plan: list[tuple[str, str, list[tuple[str, str, str, str, str, list[str], bool, int]]]] = []
    n_blocks = max(1, int(getattr(args, "blocks", 6)))
    long_blocks = max(1, int(getattr(args, "long_blocks", 4)))
    r37_long_s = max(30, int(getattr(args, "r37_long_seconds", 90)))
    r37_step4_blocks = max(2, int(getattr(args, "r37_step4_blocks", 4)))
    r37_7b_blocks = max(2, int(getattr(args, "r37_7b_blocks", 6)))
    mme_stride = int(getattr(args, "eval_motion_match", 0))
    mme_flags = ["--eval-motion-match", str(mme_stride)] if mme_stride > 0 else []

    if "r37_step2_flow" in want:
        plan.append((
            "r37_step2_flow_640",
            f"r37 Step 2 KCD II Flow Dissection (Async 1x_640, pure Vulkan): shed vs no-shed vs gpu-steps(no-catchup) vs cpu-steps(no-catchup) ({n_blocks} blocks)",
            mirrored_schedule([
                ("r37_s2_shed", "async", "vulkan", "1x_640",
                 ["--vk-dx12-input", "off", "--vk-present-mode", "fifo_wait2", "--vk-contend-shed-flow", "--no-vk-pace-before-capture", "--no-vk-framewarp", "--no-thermal-relative-caps"] + mme_flags, False),
                ("r37_s2_noshed", "async", "vulkan", "1x_640",
                 ["--vk-dx12-input", "off", "--vk-present-mode", "fifo_wait2", "--no-vk-contend-shed-flow", "--no-vk-pace-before-capture", "--no-vk-framewarp", "--no-thermal-relative-caps"] + mme_flags, False),
                ("r37_s2_gpu_nocu", "async", "vulkan", "1x_640",
                 ["--vk-dx12-input", "off", "--vk-present-mode", "fifo_wait2", "--no-vk-contend-shed-flow", "--no-flow-catchup", "--no-vk-pace-before-capture", "--no-vk-framewarp", "--no-thermal-relative-caps"] + mme_flags, False),
                ("r37_s2_cpu_nocu", "async", "vulkan", "1x_640",
                 ["--vk-dx12-input", "off", "--vk-present-mode", "fifo_wait2", "--flow-steps", "cpu", "--no-flow-catchup", "--no-vk-pace-before-capture", "--no-vk-framewarp", "--no-thermal-relative-caps"] + mme_flags, False),
            ], blocks=n_blocks),
        ))

    if "r37_step2_optA" in want:
        plan.append((
            "r37_step2_optA_640",
            f"r37 Step 2 Option A Gate (Async 1x_640): pv_shed vs pv_optA vs ship_shed vs ship_optA ({n_blocks} blocks)",
            mirrored_schedule([
                ("r37_oa_pv_shed", "async", "vulkan", "1x_640",
                 ["--vk-dx12-input", "off", "--vk-present-mode", "fifo_wait2", "--vk-contend-shed-flow", "--no-vk-shed-cpu-steps", "--no-vk-pace-before-capture", "--no-vk-framewarp", "--no-thermal-relative-caps"] + mme_flags, False),
                ("r37_oa_pv_optA", "async", "vulkan", "1x_640",
                 ["--vk-dx12-input", "off", "--vk-present-mode", "fifo_wait2", "--vk-contend-shed-flow", "--vk-shed-cpu-steps", "--no-vk-pace-before-capture", "--no-vk-framewarp", "--no-thermal-relative-caps"] + mme_flags, False),
                ("r37_oa_sh_shed", "async", "vulkan", "1x_640",
                 ["--no-vk-shed-cpu-steps"] + mme_flags, False),
                ("r37_oa_sh_optA", "async", "vulkan", "1x_640",
                 ["--vk-shed-cpu-steps"] + mme_flags, False),
            ], blocks=n_blocks),
        ))

    if "r37_step2_clair" in want:
        w = getattr(args, "step2_winner", "gpu_steps_nocatchup")
        winner_args = (
            ["--vk-dx12-input", "off", "--vk-present-mode", "fifo_wait2", "--flow-steps", "cpu", "--no-flow-catchup", "--no-vk-pace-before-capture", "--no-vk-framewarp", "--no-thermal-relative-caps"] + mme_flags
            if w == "cpu_steps_nocatchup"
            else ["--vk-dx12-input", "off", "--vk-present-mode", "fifo_wait2", "--no-vk-contend-shed-flow", "--no-flow-catchup", "--no-vk-pace-before-capture", "--no-vk-framewarp", "--no-thermal-relative-caps"] + mme_flags
        )
        plan.append((
            "r37_step2_clair_640",
            f"r37 Step 2 Clair Obscur Confirmation (Async 1x_640): shed vs {w} ({n_blocks} blocks)",
            mirrored_schedule([
                ("r37_s2c_shed", "async", "vulkan", "1x_640",
                 ["--vk-dx12-input", "off", "--vk-present-mode", "fifo_wait2", "--vk-contend-shed-flow", "--no-vk-pace-before-capture", "--no-vk-framewarp", "--no-thermal-relative-caps"] + mme_flags, False),
                (f"r37_s2c_{w[:11]}", "async", "vulkan", "1x_640", winner_args, False),
            ], blocks=n_blocks),
        ))

    if "r37_step3_pickup" in want:
        plan.append((
            "r37_step3_pickup_640",
            f"r37 Step 3 KCD II Pickup & Tier-2 vs DX12-Input Matrix (Async 1x_640, shedding ON, --trace-lifecycle, {n_blocks} blocks)",
            mirrored_schedule([
                ("r37_s3_off_t2a", "async", "vulkan", "1x_640",
                 ["--vk-dx12-input", "off", "--vk-tier2-gate", "auto", "--vk-contend-shed-flow", "--no-vk-pace-before-capture", "--no-vk-framewarp", "--no-thermal-relative-caps", "--trace-lifecycle"] + mme_flags, False),
                ("r37_s3_off_t2b", "async", "vulkan", "1x_640",
                 ["--vk-dx12-input", "off", "--vk-tier2-gate", "block", "--vk-contend-shed-flow", "--no-vk-pace-before-capture", "--no-vk-framewarp", "--no-thermal-relative-caps", "--trace-lifecycle"] + mme_flags, False),
                ("r37_s3_auto_t2b", "async", "vulkan", "1x_640",
                 ["--vk-dx12-input", "auto", "--vk-dx12-readback", "copy", "--vk-tier2-gate", "block", "--vk-contend-shed-flow", "--no-vk-pace-before-capture", "--no-vk-framewarp", "--no-thermal-relative-caps", "--trace-lifecycle"] + mme_flags, False),
                ("r37_s3_on_pboff", "async", "vulkan", "1x_640",
                 ["--vk-dx12-input", "on", "--vk-dx12-readback", "copy", "--vk-contend-shed-flow", "--no-vk-pace-before-capture", "--no-vk-framewarp", "--no-thermal-relative-caps", "--trace-lifecycle"] + mme_flags, False),
                ("r37_s3_on_pbon", "async", "vulkan", "1x_640",
                 ["--vk-dx12-input", "on", "--vk-dx12-readback", "copy", "--vk-contend-shed-flow", "--vk-pace-before-capture", "on", "--no-vk-framewarp", "--no-thermal-relative-caps", "--trace-lifecycle"] + mme_flags, False),
                ("r37_s3_dx12", "async", "dx12", "1x_640",
                 ["--no-framewarp", "--no-thermal-relative-caps", "--trace-lifecycle"] + mme_flags, False),
            ], blocks=n_blocks),
        ))

    if "r37_step4_pace" in want:
        plan.append((
            "r37_step4_pace_640",
            f"r37 Step 4 KCD II Pacing Retune ({r37_long_s}s arms, {r37_step4_blocks} blocks, shedding ON): off vs auto vs on",
            mirrored_schedule([
                ("r37_s4_pb_off", "async", "vulkan", "1x_640",
                 ["--vk-dx12-input", "off", "--vk-contend-shed-flow", "--vk-pace-before-capture", "off", "--no-vk-framewarp", "--no-thermal-relative-caps"] + mme_flags, False),
                ("r37_s4_pb_auto", "async", "vulkan", "1x_640",
                 ["--vk-dx12-input", "off", "--vk-contend-shed-flow", "--vk-pace-before-capture", "auto", "--no-vk-framewarp", "--no-thermal-relative-caps"] + mme_flags, False),
                ("r37_s4_pb_on", "async", "vulkan", "1x_640",
                 ["--vk-dx12-input", "off", "--vk-contend-shed-flow", "--vk-pace-before-capture", "on", "--no-vk-framewarp", "--no-thermal-relative-caps"] + mme_flags, False),
            ], blocks=r37_step4_blocks),
        ))

    if "r37_step5_framewarp" in want:
        plan.append((
            "r37_step5_framewarp_640",
            f"r37 Step 5 KCD II Shedding Bypass Check: --no-vk-framewarp vs --vk-framewarp (shed default, {n_blocks} blocks)",
            mirrored_schedule([
                ("r37_s5_fw_off", "async", "vulkan", "1x_640",
                 ["--vk-dx12-input", "off", "--vk-contend-shed-flow", "--no-vk-pace-before-capture", "--no-vk-framewarp", "--no-thermal-relative-caps"] + mme_flags, False),
                ("r37_s5_fw_on", "async", "vulkan", "1x_640",
                 ["--vk-dx12-input", "off", "--vk-contend-shed-flow", "--no-vk-pace-before-capture", "--vk-framewarp", "--no-thermal-relative-caps"] + mme_flags, False),
            ], blocks=n_blocks),
        ))

    if "r37_step6_dx12_fov" in want:
        plan.append((
            "r37_step6_dx12_fov_512_640",
            f"r37 Step 6 KCD II DX12 2x_512_640 Foveated Area Measurement (faster shader): off vs on ({n_blocks} blocks)",
            mirrored_schedule([
                ("r37_s6_fov_off", "async", "dx12", "2x_512_640",
                 ["--foveate", "balanced", "--no-dx12-foveate-area", "--no-framewarp", "--no-thermal-relative-caps"] + mme_flags, True),
                ("r37_s6_fov_on", "async", "dx12", "2x_512_640",
                 ["--foveate", "balanced", "--dx12-foveate-area", "--no-framewarp", "--no-thermal-relative-caps"] + mme_flags, True),
            ], blocks=n_blocks),
        ))

    if "r37_step7a_async" in want:
        plan.append((
            "r37_step7a_async_640",
            f"r37 Step 7a Final Async 1x_640 (pure shipped defaults, zero extra tuning flags, {n_blocks} blocks): vk_off vs shipped vs DX12",
            mirrored_schedule([
                ("r37_7a_vk_off", "async", "vulkan", "1x_640", ["--vk-dx12-input", "off"] + mme_flags, False),
                ("r37_7a_vk_ship", "async", "vulkan", "1x_640", list(mme_flags), False),
                ("r37_7a_dx12", "async", "dx12", "1x_640", list(mme_flags), False),
            ], blocks=n_blocks),
        ))

    if "r37_step7b_long" in want:
        plan.append((
            "r37_step7b_long_640",
            f"r37 Step 7b Final Long Async 1x_640 ({r37_long_s}s arms, {r37_7b_blocks} blocks, pure shipped defaults): vk_off vs shipped",
            mirrored_schedule([
                ("r37_7b_vk_off", "async", "vulkan", "1x_640", ["--vk-dx12-input", "off"] + mme_flags, False),
                ("r37_7b_vk_ship", "async", "vulkan", "1x_640", list(mme_flags), False),
            ], blocks=r37_7b_blocks),
        ))

    if "r37_step7c_sync" in want:
        plan.append((
            "r37_step7c_sync_384",
            f"r37 Step 7c Final Sync 1x_384 (pure shipped defaults, {n_blocks} blocks): Vulkan shipped vs DX12 Sync",
            mirrored_schedule([
                ("r37_7c_vk_ship", "sync", "vulkan", "1x_384", [], False),
                ("r37_7c_dx12", "sync", "dx12", "1x_384", [], False),
            ], blocks=n_blocks),
        ))

    # --- HexEn r38 phases ---
    if "r38_final" in want:
        want.discard("r38_final")
        want.update({"r38_step7a_motion", "r38_step7b_orbit", "r38_step7c_still", "r38_step7d_sync"})
    if "r38_step2_motion" in want:
        want.discard("r38_step2_motion")
        want.update({"r38_step2_orbit", "r38_step2_var"})
    if "r38_step4_draws" in want:
        want.discard("r38_step4_draws")
        want.update({"r38_step4_still", "r38_step4_orbit"})
    if "r38_dx12_catchup" in want:
        want.discard("r38_dx12_catchup")
        want.update({"r38_dx12_motion", "r38_dx12_orbit", "r38_dx12_sync"})
    if "r38_dx12_node1" in want:
        want.discard("r38_dx12_node1")
        want.update({"r38_dx12_n1_motion", "r38_dx12_n1_orbit"})

    r38_7c_s = max(30, int(getattr(args, "r38_7c_seconds", 60)))
    r38_clip_s = max(15, int(getattr(args, "r38_clip_seconds", 20)))
    r38_mme = ["--eval-motion-match", str(max(1, int(getattr(args, "eval_motion_match", 8) or 8)))]
    r38_new_rad = int(getattr(args, "r38_catchup_radius", 4))
    r38_new_smax = float(getattr(args, "r38_catchup_scale_max", 2.5))
    r38_use_ts = bool(getattr(args, "r38_catchup_time_scale", False))
    r38_new_motion_flags = (
        ["--vk-catchup-time-scale", "--vk-catchup-radius", str(r38_new_rad),
         "--vk-catchup-scale-max", f"{r38_new_smax:.2f}"]
        if r38_use_ts else
        ["--no-vk-catchup-time-scale", "--vk-catchup-radius", str(r38_new_rad)]
    )

    if "r38_record_clips" in want:
        clip_dir = (getattr(args, "out_dir", ROOT / "results" / "probes" / "r38_live_ac") / "clips")
        plan.append((
            "r38_record_clips_640",
            f"r38 Step 1 Record Real Proxy Clips ({r38_clip_s}s each: orbit, sweep, var_speed) + Auto Offline Replay",
            [
                ("r38_clip_orbit", "r38_clip_orbit", "async", "vulkan", "1x_640",
                 ["--record-motion-clip", str(clip_dir / "orbit.hxmclip"), "--record-motion-clip-max-frames", "1200"] + r38_mme, False, 1),
                ("r38_clip_sweep", "r38_clip_sweep", "async", "vulkan", "1x_640",
                 ["--record-motion-clip", str(clip_dir / "sweep.hxmclip"), "--record-motion-clip-max-frames", "1200"] + r38_mme, False, 1),
                ("r38_clip_var_speed", "r38_clip_var_speed", "async", "vulkan", "1x_640",
                 ["--record-motion-clip", str(clip_dir / "var_speed.hxmclip"), "--record-motion-clip-max-frames", "1200"] + r38_mme, False, 1),
            ],
        ))

    if "r38_step2_orbit" in want:
        plan.append((
            "r38_step2_orbit_640",
            f"r38 Step 2 Catch-Up Motion (orbit, scorer ON, {n_blocks} blocks): r37 vs unscaled r{r38_new_rad} vs time-scaled r{r38_new_rad}",
            mirrored_schedule([
                ("r38_s2o_r37", "async", "vulkan", "1x_640",
                 ["--no-vk-inline-gpu-step", "--no-vk-catchup-time-scale", "--vk-catchup-radius", "2"] + r38_mme, False),
                (f"r38_s2o_u_r{r38_new_rad}", "async", "vulkan", "1x_640",
                 ["--no-vk-inline-gpu-step", "--no-vk-catchup-time-scale", "--vk-catchup-radius", str(r38_new_rad)] + r38_mme, False),
                (f"r38_s2o_ts_r{r38_new_rad}", "async", "vulkan", "1x_640",
                 ["--no-vk-inline-gpu-step", "--vk-catchup-time-scale", "--vk-catchup-radius", str(r38_new_rad), "--vk-catchup-scale-max", f"{r38_new_smax:.2f}"] + r38_mme, False),
            ], blocks=n_blocks),
        ))

    if "r38_step2_var" in want:
        plan.append((
            "r38_step2_var_640",
            f"r38 Step 2 Catch-Up Motion (var_speed, scorer ON, {n_blocks} blocks): r37 vs unscaled r{r38_new_rad} vs time-scaled r{r38_new_rad}",
            mirrored_schedule([
                ("r38_s2v_r37", "async", "vulkan", "1x_640",
                 ["--no-vk-inline-gpu-step", "--no-vk-catchup-time-scale", "--vk-catchup-radius", "2"] + r38_mme, False),
                (f"r38_s2v_u_r{r38_new_rad}", "async", "vulkan", "1x_640",
                 ["--no-vk-inline-gpu-step", "--no-vk-catchup-time-scale", "--vk-catchup-radius", str(r38_new_rad)] + r38_mme, False),
                (f"r38_s2v_ts_r{r38_new_rad}", "async", "vulkan", "1x_640",
                 ["--no-vk-inline-gpu-step", "--vk-catchup-time-scale", "--vk-catchup-radius", str(r38_new_rad), "--vk-catchup-scale-max", f"{r38_new_smax:.2f}"] + r38_mme, False),
            ], blocks=n_blocks),
        ))

    if "r38_step3a_inline" in want:
        plan.append((
            "r38_step3a_inline_640",
            f"r38 Step 3A Pure Vulkan GPU Step Dissection (KCD II, dx12 off, pb off, {n_blocks} blocks): Step2-CPU vs subs[1]-GPU vs inline-drawCmd-GPU",
            mirrored_schedule([
                ("r38_s3a_cpu_ts", "async", "vulkan", "1x_640",
                 ["--vk-dx12-input", "off", "--no-vk-pace-before-capture", "--no-vk-inline-gpu-step", "--vk-contend-shed-flow", "--vk-shed-cpu-steps"] + list(r38_new_motion_flags) + r38_mme, False),
                ("r38_s3a_gpu_sub1", "async", "vulkan", "1x_640",
                 ["--vk-dx12-input", "off", "--no-vk-pace-before-capture", "--no-vk-contend-shed-flow", "--no-vk-inline-gpu-step"] + r38_mme, False),
                ("r38_s3a_gpu_inline", "async", "vulkan", "1x_640",
                 ["--vk-dx12-input", "off", "--no-vk-pace-before-capture", "--no-vk-contend-shed-flow", "--vk-inline-gpu-step"] + r38_mme, False),
            ], blocks=n_blocks),
        ))

    if "r38_step4_still" in want:
        plan.append((
            "r38_step4_draws_still_640",
            f"r38 Step 4 Slow Draws (still, scorer OFF, --dx12-draw-timers, {n_blocks} blocks): Shipped Vulkan vs DX12 Overlap",
            mirrored_schedule([
                ("r38_s4s_vk_ship", "async", "vulkan", "1x_640", [], False),
                ("r38_s4s_dx12", "async", "dx12", "1x_640", ["--dx12-draw-timers"], False),
            ], blocks=n_blocks),
        ))

    if "r38_step4_orbit" in want:
        plan.append((
            "r38_step4_draws_orbit_640",
            f"r38 Step 4 Slow Draws (orbit, scorer OFF, --dx12-draw-timers, {n_blocks} blocks): Shipped Vulkan vs DX12 Overlap",
            mirrored_schedule([
                ("r38_s4o_vk_ship", "async", "vulkan", "1x_640", [], False),
                ("r38_s4o_dx12", "async", "dx12", "1x_640", ["--dx12-draw-timers"], False),
            ], blocks=n_blocks),
        ))

    if "r38_step5_sync" in want:
        plan.append((
            "r38_step5_sync_384",
            f"r38 Step 5 Fair Sync Comparison (1x_384, {n_blocks} blocks): Vulkan shipped vs Vulkan --vk-sync-overlap vs DX12 Sync",
            mirrored_schedule([
                ("r38_s5_vk_ship", "sync", "vulkan", "1x_384", ["--no-vk-sync-overlap"], False),
                ("r38_s5_vk_ov", "sync", "vulkan", "1x_384", ["--vk-sync-overlap"], False),
                ("r38_s5_dx12", "sync", "dx12", "1x_384", [], False),
            ], blocks=n_blocks),
        ))

    if "r38_step6_fw" in want:
        plan.append((
            "r38_step6_fw_640",
            f"r38 Step 6 Live Framewarp Shedding Check (KCD II, {n_blocks} blocks): --no-vk-framewarp vs --vk-framewarp",
            mirrored_schedule([
                ("r38_s6_fw_off", "async", "vulkan", "1x_640", ["--no-vk-framewarp"], False),
                ("r38_s6_fw_on", "async", "vulkan", "1x_640", ["--vk-framewarp"], False),
            ], blocks=n_blocks),
        ))

    if "r38_step6_light" in want:
        plan.append((
            "r38_step6_light_640",
            "r38 Step 6 Light-Load Shed Switch Check (60+ FPS, 2 blocks): shipped Vulkan",
            mirrored_schedule([
                ("r38_s6_light_vk", "async", "vulkan", "1x_640", [], False),
            ], blocks=2),
        ))

    if "r38_step7a_motion" in want:
        plan.append((
            "r38_step7a_motion_640",
            f"r38 Step 7a Final Motion Gate (var_speed, scorer ON, {n_blocks} blocks): r37 vs shipped r38 inline GPU step",
            mirrored_schedule([
                ("r38_7a_r37", "async", "vulkan", "1x_640",
                 ["--no-vk-inline-gpu-step", "--no-vk-catchup-time-scale", "--vk-catchup-radius", "2"] + r38_mme, False),
                ("r38_7a_new", "async", "vulkan", "1x_640",
                 list(r38_mme), False),
            ], blocks=n_blocks),
        ))

    if "r38_step7b_orbit" in want:
        plan.append((
            "r38_step7b_orbit_640",
            f"r38 Step 7b Final Async Orbit (scorer OFF, {n_blocks} blocks): vk_off vs shipped vs DX12 Overlap",
            mirrored_schedule([
                ("r38_7b_vk_off", "async", "vulkan", "1x_640", ["--vk-dx12-input", "off"], False),
                ("r38_7b_vk_ship", "async", "vulkan", "1x_640", [], False),
                ("r38_7b_dx12", "async", "dx12", "1x_640", [], False),
            ], blocks=n_blocks),
        ))

    if "r38_step7c_still" in want:
        plan.append((
            "r38_step7c_still_640",
            f"r38 Step 7c Final Async Still (trimmed {r38_7c_s}s arms, scorer OFF, {n_blocks} blocks): vk_off vs shipped vs DX12 Overlap",
            mirrored_schedule([
                ("r38_7c_vk_off", "async", "vulkan", "1x_640", ["--vk-dx12-input", "off"], False),
                ("r38_7c_vk_ship", "async", "vulkan", "1x_640", [], False),
                ("r38_7c_dx12", "async", "dx12", "1x_640", [], False),
            ], blocks=n_blocks),
        ))

    if "r38_step7d_sync" in want:
        plan.append((
            "r38_step7d_sync_384",
            f"r38 Step 7d Final Sync 1x_384 ({n_blocks} blocks): shipped Vulkan vs DX12 Sync",
            mirrored_schedule([
                ("r38_7d_vk_ship", "sync", "vulkan", "1x_384", [], False),
                ("r38_7d_dx12", "sync", "dx12", "1x_384", [], False),
            ], blocks=n_blocks),
        ))

    if "r38_dx12_motion" in want:
        plan.append((
            "r38_dx12_motion_640",
            f"r38 DX12 Catch-Up Motion Gate (var_speed, scorer ON, {n_blocks} blocks): dx12_base vs dx12_inline vs vk_ship",
            mirrored_schedule([
                ("r38_dm_dx12_base", "async", "dx12", "1x_640",
                 ["--no-dx12-inline-gpu-step", "--no-dx12-early-pickup", "--dx12-draw-timers"] + r38_mme, False),
                ("r38_dm_dx12_inl", "async", "dx12", "1x_640",
                 ["--dx12-inline-gpu-step", "--no-dx12-early-pickup", "--dx12-draw-timers"] + r38_mme, False),
                ("r38_dm_vk_ship", "async", "vulkan", "1x_640",
                 list(r38_mme), False),
            ], blocks=n_blocks),
        ))

    if "r38_dx12_orbit" in want:
        plan.append((
            "r38_dx12_orbit_640",
            f"r38 DX12 Catch-Up Async Orbit Ablation (scorer OFF, {n_blocks} blocks): base vs inline vs +early_pickup vs +discard",
            mirrored_schedule([
                ("r38_do_base", "async", "dx12", "1x_640",
                 ["--no-dx12-inline-gpu-step", "--no-dx12-early-pickup", "--no-dx12-discard"], False),
                ("r38_do_inline", "async", "dx12", "1x_640",
                 ["--dx12-inline-gpu-step", "--no-dx12-early-pickup", "--no-dx12-discard"], False),
                ("r38_do_early", "async", "dx12", "1x_640",
                 ["--dx12-inline-gpu-step", "--dx12-early-pickup", "--no-dx12-discard"], False),
                ("r38_do_discard", "async", "dx12", "1x_640",
                 ["--dx12-inline-gpu-step", "--dx12-early-pickup", "--dx12-discard"], False),
            ], blocks=n_blocks),
        ))

    if "r38_dx12_sync" in want:
        sync_blocks = min(n_blocks, 4)
        plan.append((
            "r38_dx12_sync_384",
            f"r38 DX12 Catch-Up Sync Discard Check (1x_384, {sync_blocks} blocks): --no-dx12-discard vs --dx12-discard",
            mirrored_schedule([
                ("r38_ds_base", "sync", "dx12", "1x_384", ["--no-dx12-discard"], False),
                ("r38_ds_disc", "sync", "dx12", "1x_384", ["--dx12-discard"], False),
            ], blocks=sync_blocks),
        ))

    if "r38_dx12_n1_motion" in want:
        plan.append((
            "r38_dx12_n1_motion_640",
            f"r38 DX12 Node-1 Compute Step Motion Gate (var_speed, scorer ON, {n_blocks} blocks): dx12_base vs dx12_n1_early vs vk_ship",
            mirrored_schedule([
                ("r38_n1m_dx12_base", "async", "dx12", "1x_640",
                 ["--no-dx12-inline-gpu-step", "--no-dx12-early-pickup", "--dx12-draw-timers"] + r38_mme, False),
                ("r38_n1m_dx12_n1", "async", "dx12", "1x_640",
                 ["--dx12-inline-gpu-step", "--dx12-early-pickup", "--dx12-draw-timers"] + r38_mme, False),
                ("r38_n1m_vk_ship", "async", "vulkan", "1x_640",
                 list(r38_mme), False),
            ], blocks=n_blocks),
        ))

    if "r38_dx12_n1_orbit" in want:
        plan.append((
            "r38_dx12_n1_orbit_640",
            f"r38 DX12 Node-1 Compute Step Orbit Ablation (scorer OFF, {n_blocks} blocks): dx12_base vs dx12_early vs dx12_n1_early",
            mirrored_schedule([
                ("r38_n1o_base", "async", "dx12", "1x_640",
                 ["--no-dx12-inline-gpu-step", "--no-dx12-early-pickup"], False),
                ("r38_n1o_early", "async", "dx12", "1x_640",
                 ["--no-dx12-inline-gpu-step", "--dx12-early-pickup"], False),
                ("r38_n1o_n1_early", "async", "dx12", "1x_640",
                 ["--dx12-inline-gpu-step", "--dx12-early-pickup"], False),
            ], blocks=n_blocks),
        ))

    if "r41_shadow" in want or "r41_all" in want:
        plan.append((
            "r41_shadow_640",
            f"r41 Step 1 Read-Only Late-Apex Shadow & Preemption Forensics (1x_640, {n_blocks} blocks): Vulkan vs DX12 Overlap",
            mirrored_schedule([
                ("r41_sh_vk", "async", "vulkan", "1x_640", ["--vk-late-apex", "shadow"], False),
                ("r41_sh_dx12", "async", "dx12", "1x_640", ["--late-apex-shadow", "--dx12-draw-timers"], False),
            ], blocks=n_blocks),
        ))

    if "r41_late_apex" in want or "r41_all" in want:
        plan.append((
            "r41_late_apex_640",
            f"r41 Final Late Apex Uniform 1x_640 (scorer OFF, {n_blocks} blocks): vk_off vs vk_shipped (deferred default) vs dx12_overlap",
            mirrored_schedule([
                ("r41_vk_off", "async", "vulkan", "1x_640", ["--vk-late-apex", "shadow"], False),
                ("r41_vk_def", "async", "vulkan", "1x_640", ["--late-apex-shadow"], False),
                ("r41_dx12", "async", "dx12", "1x_640", ["--late-apex-shadow", "--dx12-draw-timers"], False),
            ], blocks=n_blocks),
        ))

    if "r41_late_apex_fov" in want or "r41_all" in want:
        plan.append((
            "r41_late_apex_fov512",
            f"r41 Final Late Apex 1x Foveated 1x_512 (scorer OFF, {n_blocks} blocks): vk_off vs vk_shipped (deferred default) vs dx12_fov",
            mirrored_schedule([
                ("r41_fov_vk_off", "async", "vulkan", "1x_640", ["--foveate", "step", "--vk-late-apex", "shadow"], True),
                ("r41_fov_vk_def", "async", "vulkan", "1x_640", ["--foveate", "step", "--late-apex-shadow"], True),
                ("r41_fov_dx12", "async", "dx12", "1x_640", ["--foveate", "step", "--late-apex-shadow", "--dx12-draw-timers"], True),
            ], blocks=n_blocks),
        ))

    if "r41_late_apex_mme" in want or "r41_all" in want:
        plan.append((
            "r41_late_apex_mme640",
            f"r41 Final Late Apex Picture Gate Uniform 1x_640 (var_speed, scorer ON, {n_blocks} blocks): vk_off vs vk_shipped",
            mirrored_schedule([
                ("r41_mme_vk_off", "async", "vulkan", "1x_640", ["--vk-late-apex", "shadow"] + r38_mme, False),
                ("r41_mme_vk_def", "async", "vulkan", "1x_640", ["--late-apex-shadow"] + r38_mme, False),
            ], blocks=n_blocks),
        ))

    if "r41_late_apex_mme_fov" in want or "r41_all" in want:
        plan.append((
            "r41_late_apex_mme_fov512",
            f"r41 Final Late Apex Picture Gate 1x Foveated 1x_512 (var_speed, scorer ON, {n_blocks} blocks): vk_off vs vk_shipped",
            mirrored_schedule([
                ("r41_mme_fov_off", "async", "vulkan", "1x_640", ["--foveate", "step", "--vk-late-apex", "shadow"] + r38_mme, True),
                ("r41_mme_fov_def", "async", "vulkan", "1x_640", ["--foveate", "step", "--late-apex-shadow"] + r38_mme, True),
            ], blocks=n_blocks),
        ))

    if "r42_step1_uni" in want or "r42_all" in want:
        plan.append((
            "r42_step1_uni_640",
            f"r42 Step 1+4 Uniform 1x_640 (scorer OFF, {n_blocks} blocks): Vulkan (+draw-complete-watch) vs DX12 Overlap",
            mirrored_schedule([
                ("r42_uni_vk", "async", "vulkan", "1x_640", ["--vk-draw-complete-watch"], False),
                ("r42_uni_dx12", "async", "dx12", "1x_640", ["--dx12-draw-timers"], False),
            ], blocks=n_blocks),
        ))

    if "r42_step1_fov" in want or "r42_all" in want:
        plan.append((
            "r42_step1_fov_512",
            f"r42 Step 1+4 1x Foveated 1x_512 (scorer OFF, {n_blocks} blocks): Vulkan (+draw-complete-watch) vs DX12 Overlap",
            mirrored_schedule([
                ("r42_fov_vk", "async", "vulkan", "1x_640", ["--foveate", "step", "--vk-draw-complete-watch"], True),
                ("r42_fov_dx12", "async", "dx12", "1x_640", ["--foveate", "step", "--dx12-draw-timers"], True),
            ], blocks=n_blocks),
        ))

    if "r42_step4_uni" in want:
        plan.append((
            "r42_step4_uni_640",
            f"r42 Step 4 Select/DX12 Overlap A/B + DX12 Control Uniform 1x_640 (scorer OFF, {n_blocks} blocks)",
            mirrored_schedule([
                ("r42_s4_vk_ser", "async", "vulkan", "1x_640", ["--vk-draw-complete-watch"], False),
                ("r42_s4_vk_ovl", "async", "vulkan", "1x_640", ["--vk-draw-complete-watch", "--vk-overlap-select-dx12"], False),
                ("r42_s4_dx12", "async", "dx12", "1x_640", ["--dx12-draw-timers"], False),
            ], blocks=n_blocks),
        ))

    if "r42_step4_fov" in want:
        plan.append((
            "r42_step4_fov_512",
            f"r42 Step 4 Select/DX12 Overlap A/B + DX12 Control 1x Foveated 1x_512 (scorer OFF, {n_blocks} blocks)",
            mirrored_schedule([
                ("r42_s4f_vk_ser", "async", "vulkan", "1x_640", ["--foveate", "step", "--vk-draw-complete-watch"], True),
                ("r42_s4f_vk_ovl", "async", "vulkan", "1x_640", ["--foveate", "step", "--vk-draw-complete-watch", "--vk-overlap-select-dx12"], True),
                ("r42_s4f_dx12", "async", "dx12", "1x_640", ["--foveate", "step", "--dx12-draw-timers"], True),
            ], blocks=n_blocks),
        ))

    if "r42_step5a_pure_vk" in want or "r42_all" in want:
        plan.append((
            "r42_step5a_pure_vk",
            f"r42 Step 5a Pure Vulkan Android/Linux Path ({n_blocks} blocks): uni vs fov (Late Apex ON) vs fov (Late Apex OFF)",
            mirrored_schedule([
                ("r42_pvk_uni", "async", "vulkan", "1x_640", ["--vk-dx12-input", "off", "--vk-draw-complete-watch"], False),
                ("r42_pvk_fov", "async", "vulkan", "1x_640", ["--vk-dx12-input", "off", "--foveate", "step", "--vk-draw-complete-watch"], True),
                ("r42_pvk_fov_nola", "async", "vulkan", "1x_640", ["--vk-dx12-input", "off", "--foveate", "step", "--no-vk-late-apex", "--vk-draw-complete-watch"], True),
            ], blocks=n_blocks),
        ))

    if "r42_step5b_dx12_8x8" in want or "r42_all" in want:
        plan.append((
            "r42_step5b_dx12_8x8",
            f"r42 Step 5b DX12 8x8 vs 16x16 Repeat Gate (var_speed, scorer ON, {n_blocks} blocks)",
            mirrored_schedule([
                ("r42_dx12_16x16", "async", "dx12", "1x_640", ["--no-dx12-flow-8x8", "--dx12-draw-timers"] + r38_mme, False),
                ("r42_dx12_8x8", "async", "dx12", "1x_640", ["--dx12-draw-timers"] + r38_mme, False),
            ], blocks=n_blocks),
        ))

    if "r43_step4_uni" in want:
        plan.append((
            "r43_step4_uni",
            f"r43 Step 4 Windows Presenter Gate — Uniform 1x_640: vkswapchain vs --vk-win-presenter dxgi vs DX12 ({n_blocks} blocks)",
            mirrored_schedule([
                ("r43_s4u_vk_sc", "async", "vulkan", "1x_640", ["--vk-win-presenter", "vkswapchain", "--vk-draw-complete-watch"], False),
                ("r43_s4u_vk_dxgi", "async", "vulkan", "1x_640", ["--vk-win-presenter", "dxgi", "--vk-draw-complete-watch"], False),
                ("r43_s4u_dx12", "async", "dx12", "1x_640", ["--dx12-draw-timers"], False),
            ], blocks=n_blocks),
        ))

    if "r43_step4_fov" in want:
        plan.append((
            "r43_step4_fov",
            f"r43 Step 4 Windows Presenter Gate — Foveated 1x_512: vkswapchain vs --vk-win-presenter dxgi vs DX12 ({n_blocks} blocks)",
            mirrored_schedule([
                ("r43_s4f_vk_sc", "async", "vulkan", "1x_640", ["--foveate", "step", "--vk-win-presenter", "vkswapchain", "--vk-draw-complete-watch"], True),
                ("r43_s4f_vk_dxgi", "async", "vulkan", "1x_640", ["--foveate", "step", "--vk-win-presenter", "dxgi", "--vk-draw-complete-watch"], True),
                ("r43_s4f_dx12", "async", "dx12", "1x_640", ["--foveate", "step", "--dx12-draw-timers"], True),
            ], blocks=n_blocks),
        ))

    if "r43_step2a_shadow" in want:
        plan.append((
            "r43_step2a_shadow",
            f"r43 Step 2a Late Apex Shadow Dry Run (per-frame short-queue + GPU-latch forensics, {n_blocks} blocks)",
            mirrored_schedule([
                ("r43_sh_vk_uni", "async", "vulkan", "1x_640", ["--vk-late-apex", "shadow", "--vk-draw-complete-watch"], False),
                ("r43_sh_vk_fov", "async", "vulkan", "1x_640", ["--foveate", "step", "--vk-late-apex", "shadow", "--vk-draw-complete-watch"], True),
                ("r43_sh_dx12_uni", "async", "dx12", "1x_640", ["--late-apex-shadow", "--dx12-draw-timers"], False),
                ("r43_sh_dx12_fov", "async", "dx12", "1x_640", ["--foveate", "step", "--late-apex-shadow", "--dx12-draw-timers"], True),
            ], blocks=n_blocks),
        ))

    if "r43_step2b_sweep_uni" in want:
        plan.append((
            "r43_step2b_sweep_uni",
            f"r43 Step 2b Budget Sweep 1x_640 Uniform (off, 8, 12, 16, 28 ms, {n_blocks} blocks)",
            mirrored_schedule([
                ("r43_swu_off", "async", "vulkan", "1x_640", ["--vk-late-apex", "shadow"], False),
                ("r43_swu_8", "async", "vulkan", "1x_640", ["--vk-late-apex", "deferred", "--vk-late-apex-budget-ms", "8"], False),
                ("r43_swu_12", "async", "vulkan", "1x_640", ["--vk-late-apex", "deferred", "--vk-late-apex-budget-ms", "12"], False),
                ("r43_swu_16", "async", "vulkan", "1x_640", ["--vk-late-apex", "deferred", "--vk-late-apex-budget-ms", "16"], False),
                ("r43_swu_28", "async", "vulkan", "1x_640", ["--vk-late-apex", "deferred", "--vk-late-apex-budget-ms", "28"], False),
            ], blocks=n_blocks),
        ))

    if "r43_step2b_sweep_fov" in want:
        plan.append((
            "r43_step2b_sweep_fov",
            f"r43 Step 2b Budget Sweep 1x_512 Foveated (off, 8, 12, 16, 28 ms, {n_blocks} blocks)",
            mirrored_schedule([
                ("r43_swf_off", "async", "vulkan", "1x_640", ["--foveate", "step", "--vk-late-apex", "shadow"], True),
                ("r43_swf_8", "async", "vulkan", "1x_640", ["--foveate", "step", "--vk-late-apex", "deferred", "--vk-late-apex-budget-ms", "8"], True),
                ("r43_swf_12", "async", "vulkan", "1x_640", ["--foveate", "step", "--vk-late-apex", "deferred", "--vk-late-apex-budget-ms", "12"], True),
                ("r43_swf_16", "async", "vulkan", "1x_640", ["--foveate", "step", "--vk-late-apex", "deferred", "--vk-late-apex-budget-ms", "16"], True),
                ("r43_swf_28", "async", "vulkan", "1x_640", ["--foveate", "step", "--vk-late-apex", "deferred", "--vk-late-apex-budget-ms", "28"], True),
            ], blocks=n_blocks),
        ))

    if "r43_step2c_marker" in want:
        plan.append((
            "r43_step2c_marker",
            f"r43 Step 2c/2e Capture Marker & Whole-Path Net Guard A/B (1x_512 Fov + 1x_640 Uni, {n_blocks} blocks)",
            mirrored_schedule([
                ("r43_mk_fov_off", "async", "vulkan", "1x_640", ["--foveate", "step", "--vk-late-apex", "shadow"], True),
                ("r43_mk_fov_def", "async", "vulkan", "1x_640", ["--foveate", "step", "--vk-late-apex", "deferred"], True),
                ("r43_mk_fov_mrk", "async", "vulkan", "1x_640", ["--foveate", "step", "--vk-late-apex", "deferred", "--vk-late-apex-marker", "--vk-late-apex-net-guard"], True),
                ("r43_mk_uni_off", "async", "vulkan", "1x_640", ["--vk-late-apex", "shadow"], False),
                ("r43_mk_uni_mrk", "async", "vulkan", "1x_640", ["--vk-late-apex", "deferred", "--vk-late-apex-marker", "--vk-late-apex-net-guard"], False),
            ], blocks=n_blocks),
        ))

    if "r36_kcd2_gap" in want:
        plan.append((
            "r36_kcd2_gap_640",
            f"r36 Track 1+2 KCD II Async 1x_640 Gap Closure: vk_off vs shed+pb_auto vs shed+notile vs auto+bonus2 vs DX12 ({n_blocks} blocks)",
            mirrored_schedule([
                ("r36_k_vk_off", "async", "vulkan", "1x_640",
                 ["--vk-dx12-input", "off", "--vk-present-mode", "fifo_wait2", "--no-vk-contend-shed-flow", "--no-vk-pace-before-capture", "--no-vk-framewarp", "--no-thermal-relative-caps"], False),
                ("r36_k_vk_shed", "async", "vulkan", "1x_640",
                 ["--vk-dx12-input", "off", "--vk-present-mode", "fifo_wait2", "--vk-contend-shed-flow", "--vk-pace-before-capture", "auto", "--no-vk-framewarp", "--no-thermal-relative-caps"], False),
                ("r36_k_vk_notile", "async", "vulkan", "1x_640",
                 ["--vk-dx12-input", "off", "--vk-present-mode", "fifo_wait2", "--vk-contend-shed-flow", "--no-vk-tile-mem", "--vk-pace-before-capture", "auto", "--no-vk-framewarp", "--no-thermal-relative-caps"], False),
                ("r36_k_vk_auto", "async", "vulkan", "1x_640",
                 ["--vk-dx12-input", "auto", "--vk-dx12-readback", "copy", "--vk-present-mode", "fifo_wait2", "--vk-contend-shed-flow", "--vk-pace-before-capture", "auto", "--vk-pace-before-wait-bonus", "2", "--no-vk-framewarp", "--no-thermal-relative-caps"], False),
                ("r36_k_dx12", "async", "dx12", "1x_640",
                 ["--no-framewarp", "--no-thermal-relative-caps"], False),
            ], blocks=n_blocks),
        ))

    if "r36_clair_cliff" in want:
        plan.append((
            "r36_clair_cliff_640",
            f"r36 Track 1+2 Clair Obscur Async 1x_640 Cliff Gate: r35_auto vs r36_auto vs r36_off vs DX12 ({n_blocks} blocks)",
            mirrored_schedule([
                ("r36_c_r35_auto", "async", "vulkan", "1x_640",
                 ["--vk-dx12-input", "auto", "--vk-dx12-readback", "copy", "--vk-present-mode", "fifo_wait2", "--no-vk-contend-shed-flow", "--no-vk-pace-before-capture", "--no-vk-framewarp", "--no-thermal-relative-caps"], False),
                ("r36_c_r36_auto", "async", "vulkan", "1x_640",
                 ["--vk-dx12-input", "auto", "--vk-dx12-readback", "copy", "--vk-present-mode", "fifo_wait2", "--vk-contend-shed-flow", "--vk-pace-before-capture", "auto", "--vk-pace-before-wait-bonus", "2", "--no-vk-framewarp", "--no-thermal-relative-caps"], False),
                ("r36_c_r36_off", "async", "vulkan", "1x_640",
                 ["--vk-dx12-input", "off", "--vk-present-mode", "fifo_wait2", "--vk-contend-shed-flow", "--vk-pace-before-capture", "auto", "--no-vk-framewarp", "--no-thermal-relative-caps"], False),
                ("r36_c_dx12", "async", "dx12", "1x_640",
                 ["--no-framewarp", "--no-thermal-relative-caps"], False),
            ], blocks=n_blocks),
        ))

    if "r36_dx12_fov_area" in want:
        plan.append((
            "r36_dx12_fov_area_512_640",
            f"r36 Track 3 DX12 Overlap Foveated 2x_512_640: 4-tap vs --dx12-foveate-area ({n_blocks} blocks)",
            mirrored_schedule([
                ("r36_dx_fov_off", "async", "dx12", "2x_512_640",
                 ["--foveate", "balanced", "--no-dx12-foveate-area", "--no-framewarp", "--no-thermal-relative-caps"], True),
                ("r36_dx_fov_on", "async", "dx12", "2x_512_640",
                 ["--foveate", "balanced", "--dx12-foveate-area", "--no-framewarp", "--no-thermal-relative-caps"], True),
            ], blocks=n_blocks),
        ))

    if "r36_step3_tier2" in want:
        plan.append((
            "r36_step3_tier2_640",
            f"r36 Step 3 Tier 2 Gate Experiment (Async 1x_640, Pure Vulkan): auto vs nogate vs block vs DX12 ({n_blocks} blocks)",
            mirrored_schedule([
                ("r36_t2_auto", "async", "vulkan", "1x_640",
                 ["--vk-dx12-input", "off", "--vk-present-mode", "fifo_wait2", "--vk-tier2-gate", "auto", "--no-vk-framewarp", "--no-thermal-relative-caps"], False),
                ("r36_t2_nogate", "async", "vulkan", "1x_640",
                 ["--vk-dx12-input", "off", "--vk-present-mode", "fifo_wait2", "--vk-tier2-gate", "nogate", "--no-vk-framewarp", "--no-thermal-relative-caps"], False),
                ("r36_t2_block", "async", "vulkan", "1x_640",
                 ["--vk-dx12-input", "off", "--vk-present-mode", "fifo_wait2", "--vk-tier2-gate", "block", "--no-vk-framewarp", "--no-thermal-relative-caps"], False),
                ("r36_t2_dx12", "async", "dx12", "1x_640",
                 ["--no-framewarp", "--no-thermal-relative-caps"], False),
            ], blocks=n_blocks),
        ))

    if "r36_step3_tier2_clair" in want:
        plan.append((
            "r36_step3_tier2_clair_640",
            f"r36 Step 3 Clair Obscur Tier 2 Check (Async 1x_640, Pure Vulkan): auto vs nogate ({n_blocks} blocks)",
            mirrored_schedule([
                ("r36_t2c_auto", "async", "vulkan", "1x_640",
                 ["--vk-dx12-input", "off", "--vk-present-mode", "fifo_wait2", "--vk-tier2-gate", "auto", "--no-vk-framewarp", "--no-thermal-relative-caps"], False),
                ("r36_t2c_nogate", "async", "vulkan", "1x_640",
                 ["--vk-dx12-input", "off", "--vk-present-mode", "fifo_wait2", "--vk-tier2-gate", "nogate", "--no-vk-framewarp", "--no-thermal-relative-caps"], False),
            ], blocks=n_blocks),
        ))

    if "r36_step4_isolate" in want:
        plan.append((
            "r36_step4_isolate_640",
            f"r36 Step 4 Single-Variable Isolation (1x_640, --trace-lifecycle): vk_no_npu vs vk_async vs vk_noflow vs vk_sync_640 vs DX12 ({n_blocks} blocks)",
            mirrored_schedule([
                ("r36_iso_vk_nonpu", "async", "vulkan", "1x_640",
                 ["--vk-dx12-input", "off", "--vk-present-mode", "fifo_wait2", "--vk-no-npu", "--no-vk-framewarp", "--no-thermal-relative-caps", "--trace-lifecycle"], False),
                ("r36_iso_vk_ship", "async", "vulkan", "1x_640",
                 ["--vk-dx12-input", "off", "--vk-present-mode", "fifo_wait2", "--no-vk-contend-shed-flow", "--no-vk-pace-before-capture", "--no-vk-framewarp", "--no-thermal-relative-caps", "--trace-lifecycle"], False),
                ("r36_iso_vk_noflow", "async", "vulkan", "1x_640",
                 ["--vk-dx12-input", "off", "--vk-present-mode", "fifo_wait2", "--vk-contend-shed-flow", "--no-vk-framewarp", "--no-thermal-relative-caps", "--trace-lifecycle"], False),
                ("r36_iso_vk_sync640", "sync", "vulkan", "1x_640",
                 ["--vk-dx12-input", "off", "--no-vk-sync-overlap", "--vk-present-mode", "fifo_wait2", "--trace-lifecycle"], False),
                ("r36_iso_dx12", "async", "dx12", "1x_640",
                 ["--no-framewarp", "--no-thermal-relative-caps", "--trace-lifecycle"], False),
            ], blocks=n_blocks),
        ))

    if "r36_step5_kcd2_2x2" in want:
        plan.append((
            "r36_step5_kcd2_2x2_640",
            f"r36 Step 5 KCD II 2x2 Factorial (pace_before off/on/auto x dx12_input off/on) ({n_blocks} blocks)",
            mirrored_schedule([
                ("r36_pb0_dx0", "async", "vulkan", "1x_640",
                 ["--vk-dx12-input", "off", "--vk-pace-before-capture", "off", "--vk-present-mode", "fifo_wait2", "--no-vk-framewarp", "--no-thermal-relative-caps"], False),
                ("r36_pb0_dx1", "async", "vulkan", "1x_640",
                 ["--vk-dx12-input", "on", "--vk-dx12-readback", "copy", "--vk-pace-before-capture", "off", "--vk-present-mode", "fifo_wait2", "--no-vk-framewarp", "--no-thermal-relative-caps"], False),
                ("r36_pb1_dx0", "async", "vulkan", "1x_640",
                 ["--vk-dx12-input", "off", "--vk-pace-before-capture", "on", "--vk-present-mode", "fifo_wait2", "--no-vk-framewarp", "--no-thermal-relative-caps"], False),
                ("r36_pb1_dx1", "async", "vulkan", "1x_640",
                 ["--vk-dx12-input", "on", "--vk-dx12-readback", "copy", "--vk-pace-before-capture", "on", "--vk-present-mode", "fifo_wait2", "--no-vk-framewarp", "--no-thermal-relative-caps"], False),
                ("r36_pba_auto", "async", "vulkan", "1x_640",
                 ["--vk-dx12-input", "auto", "--vk-dx12-readback", "copy", "--vk-pace-before-capture", "auto", "--vk-present-mode", "fifo_wait2", "--no-vk-framewarp", "--no-thermal-relative-caps"], False),
            ], blocks=n_blocks),
        ))

    if "r35_7a_async" in want:
        plan.append((
            "r35_7a_async_640",
            f"r35 Step 7a Async 1x_640 (fifo_wait2): Vulkan off vs Vulkan on vs DX12 Overlap ({n_blocks} blocks)",
            mirrored_schedule([
                ("r35_a_vk_off", "async", "vulkan", "1x_640",
                 ["--vk-dx12-input", "off", "--vk-present-mode", "fifo_wait2", "--no-vk-framewarp", "--no-thermal-relative-caps"], False),
                ("r35_a_vk_on", "async", "vulkan", "1x_640",
                 ["--vk-dx12-input", "on", "--vk-dx12-readback", "copy", "--vk-present-mode", "fifo_wait2", "--no-vk-framewarp", "--no-thermal-relative-caps"], False),
                ("r35_a_dx12", "async", "dx12", "1x_640",
                 ["--no-framewarp", "--no-thermal-relative-caps"], False),
            ], blocks=n_blocks),
        ))

    if "r35_7b_auto_long" in want:
        long_s = int(getattr(args, "long_arm_seconds", 150))
        plan.append((
            "r35_7b_auto_long_640",
            f"r35 Step 7b Async 1x_640 Long ({long_s}s arms, {long_blocks} blocks): Vulkan off vs Vulkan auto (>=2 re-probes)",
            mirrored_schedule([
                ("r35_al_vk_off", "async", "vulkan", "1x_640",
                 ["--vk-dx12-input", "off", "--vk-present-mode", "fifo_wait2", "--no-vk-framewarp", "--no-thermal-relative-caps"], False),
                ("r35_al_vk_auto", "async", "vulkan", "1x_640",
                 ["--vk-dx12-input", "auto", "--vk-dx12-readback", "copy", "--vk-present-mode", "fifo_wait2", "--no-vk-framewarp", "--no-thermal-relative-caps"], False),
            ], blocks=long_blocks),
        ))

    if "r35_7c_sync" in want:
        plan.append((
            "r35_7c_sync_384",
            f"r35 Step 7c Sync 1x_384 (fifo_wait2): Vulkan off vs Vulkan auto vs DX12 Sync ({n_blocks} blocks)",
            mirrored_schedule([
                ("r35_s_vk_off", "sync", "vulkan", "1x_384",
                 ["--vk-dx12-input", "off", "--no-vk-sync-overlap", "--vk-present-mode", "fifo_wait2"], False),
                ("r35_s_vk_auto", "sync", "vulkan", "1x_384",
                 ["--vk-dx12-input", "auto", "--vk-dx12-readback", "copy", "--no-vk-sync-overlap", "--vk-present-mode", "fifo_wait2"], False),
                ("r35_s_dx12", "sync", "dx12", "1x_384", [], False),
            ], blocks=n_blocks),
        ))

    if "r35_7d_pace_before" in want:
        plan.append((
            "r35_7d_pace_before_640",
            f"r35 Step 7d Async 1x_640 Pace-Before-Capture (Framewarp OFF): off vs on ({n_blocks} blocks)",
            mirrored_schedule([
                ("r35_pb_off", "async", "vulkan", "1x_640",
                 ["--vk-dx12-input", "auto", "--vk-present-mode", "fifo_wait2", "--no-vk-pace-before-capture", "--no-vk-framewarp", "--no-thermal-relative-caps"], False),
                ("r35_pb_on", "async", "vulkan", "1x_640",
                 ["--vk-dx12-input", "auto", "--vk-present-mode", "fifo_wait2", "--vk-pace-before-capture", "--no-vk-framewarp", "--no-thermal-relative-caps"], False),
            ], blocks=n_blocks),
        ))

    if "r35_7d_pace_fw" in want:
        plan.append((
            "r35_7d_pace_before_fw_640",
            f"r35 Step 7d Async 1x_640 Pace-Before-Capture (Framewarp ON): off vs on ({n_blocks} blocks)",
            mirrored_schedule([
                ("r35_pbfw_off", "async", "vulkan", "1x_640",
                 ["--vk-dx12-input", "auto", "--vk-present-mode", "fifo_wait2", "--no-vk-pace-before-capture", "--vk-framewarp", "--no-thermal-relative-caps"], False),
                ("r35_pbfw_on", "async", "vulkan", "1x_640",
                 ["--vk-dx12-input", "auto", "--vk-present-mode", "fifo_wait2", "--vk-pace-before-capture", "--vk-framewarp", "--no-thermal-relative-caps"], False),
            ], blocks=n_blocks),
        ))

    if "aa_async" in want:
        plan.append((
            "r33_aa_async_640",
            f"r33 Step 1e A/A Calibration (Async 1x_640, Pure Vulkan fifo_wait2, {n_blocks} blocks)",
            mirrored_schedule([
                ("aa_a_arm1", "async", "vulkan", "1x_640",
                 ["--vk-dx12-input", "off", "--vk-present-mode", "fifo_wait2", "--no-thermal-relative-caps"], False),
                ("aa_a_arm2", "async", "vulkan", "1x_640",
                 ["--vk-dx12-input", "off", "--vk-present-mode", "fifo_wait2", "--no-thermal-relative-caps"], False),
            ], blocks=n_blocks),
        ))

    if "aa_sync" in want:
        plan.append((
            "r33_aa_sync_384",
            f"r33 Step 1e A/A Calibration (Sync 1x_384, Pure Vulkan fifo_wait2, {n_blocks} blocks)",
            mirrored_schedule([
                ("aa_s_arm1", "sync", "vulkan", "1x_384",
                 ["--vk-dx12-input", "off", "--no-vk-sync-overlap", "--vk-present-mode", "fifo_wait2"], False),
                ("aa_s_arm2", "sync", "vulkan", "1x_384",
                 ["--vk-dx12-input", "off", "--no-vk-sync-overlap", "--vk-present-mode", "fifo_wait2"], False),
            ], blocks=n_blocks),
        ))

    if "r34_vs_dx12_async" in want:
        plan.append((
            "r34_vs_dx12_async_640",
            f"r34 Step 7a Async 1x_640 (fifo_wait2): Vulkan off vs Vulkan auto vs DX12 Overlap ({n_blocks} blocks)",
            mirrored_schedule([
                ("r34_a_vk_off", "async", "vulkan", "1x_640",
                 ["--vk-dx12-input", "off", "--vk-present-mode", "fifo_wait2", "--no-thermal-relative-caps"], False),
                ("r34_a_vk_auto", "async", "vulkan", "1x_640",
                 ["--vk-dx12-input", "auto", "--vk-dx12-readback", "copy", "--vk-present-mode", "fifo_wait2", "--no-thermal-relative-caps"], False),
                ("r34_a_dx12", "async", "dx12", "1x_640",
                 ["--no-framewarp", "--no-thermal-relative-caps"], False),
            ], blocks=n_blocks),
        ))

    if "r34_vs_dx12_sync" in want:
        plan.append((
            "r34_vs_dx12_sync_384",
            f"r34 Step 7a Sync 1x_384 (fifo_wait2): Vulkan off vs Vulkan auto vs DX12 Sync ({n_blocks} blocks)",
            mirrored_schedule([
                ("r34_s_vk_off", "sync", "vulkan", "1x_384",
                 ["--vk-dx12-input", "off", "--no-vk-sync-overlap", "--vk-present-mode", "fifo_wait2"], False),
                ("r34_s_vk_auto", "sync", "vulkan", "1x_384",
                 ["--vk-dx12-input", "auto", "--vk-dx12-readback", "copy", "--no-vk-sync-overlap", "--vk-present-mode", "fifo_wait2"], False),
                ("r34_s_dx12", "sync", "dx12", "1x_384", [], False),
            ], blocks=n_blocks),
        ))

    if "r33_dx12in_async" in want:
        plan.append((
            "r33_dx12in_async_640",
            f"r33 Step 3 Async 1x_640 (fifo_wait2): Pure Vulkan vs --vk-dx12-input auto vs on ({n_blocks} blocks)",
            mirrored_schedule([
                ("r33_a_vk_off", "async", "vulkan", "1x_640",
                 ["--vk-dx12-input", "off", "--vk-present-mode", "fifo_wait2", "--no-thermal-relative-caps"], False),
                ("r33_a_vk_auto", "async", "vulkan", "1x_640",
                 ["--vk-dx12-input", "auto", "--vk-dx12-readback", "copy", "--vk-present-mode", "fifo_wait2", "--no-thermal-relative-caps"], False),
                ("r33_a_vk_on", "async", "vulkan", "1x_640",
                 ["--vk-dx12-input", "on", "--vk-dx12-readback", "copy", "--vk-present-mode", "fifo_wait2", "--no-thermal-relative-caps"], False),
            ], blocks=n_blocks),
        ))

    if "r33_dx12in_sync" in want:
        plan.append((
            "r33_dx12in_sync_384",
            f"r33 Step 3 Sync 1x_384 (fifo_wait2): Pure Vulkan vs --vk-dx12-input auto vs on ({n_blocks} blocks)",
            mirrored_schedule([
                ("r33_s_vk_off", "sync", "vulkan", "1x_384",
                 ["--vk-dx12-input", "off", "--no-vk-sync-overlap", "--vk-present-mode", "fifo_wait2"], False),
                ("r33_s_vk_auto", "sync", "vulkan", "1x_384",
                 ["--vk-dx12-input", "auto", "--vk-dx12-readback", "copy", "--no-vk-sync-overlap", "--vk-present-mode", "fifo_wait2"], False),
                ("r33_s_vk_on", "sync", "vulkan", "1x_384",
                 ["--vk-dx12-input", "on", "--vk-dx12-readback", "copy", "--no-vk-sync-overlap", "--vk-present-mode", "fifo_wait2"], False),
            ], blocks=n_blocks),
        ))

    if "r33_wsi_async" in want:
        plan.append((
            "r33_wsi_async_640",
            f"r33 Step 4 Async 1x_640 Present Modes: fifo_latest vs fifo vs fifo_wait2 ({n_blocks} blocks)",
            mirrored_schedule([
                ("r33_wa_flr", "async", "vulkan", "1x_640",
                 ["--vk-dx12-input", "off", "--vk-present-mode", "fifo_latest", "--no-thermal-relative-caps"], False),
                ("r33_wa_fifo", "async", "vulkan", "1x_640",
                 ["--vk-dx12-input", "off", "--vk-present-mode", "fifo", "--no-thermal-relative-caps"], False),
                ("r33_wa_wait2", "async", "vulkan", "1x_640",
                 ["--vk-dx12-input", "off", "--vk-present-mode", "fifo_wait2", "--no-thermal-relative-caps"], False),
            ], blocks=n_blocks),
        ))

    if "r33_wsi_sync" in want:
        plan.append((
            "r33_wsi_sync_384",
            f"r33 Step 4 Sync 1x_384 Present Modes: fifo_latest vs fifo vs fifo_wait2 ({n_blocks} blocks)",
            mirrored_schedule([
                ("r33_ws_flr", "sync", "vulkan", "1x_384",
                 ["--vk-dx12-input", "off", "--no-vk-sync-overlap", "--vk-present-mode", "fifo_latest"], False),
                ("r33_ws_fifo", "sync", "vulkan", "1x_384",
                 ["--vk-dx12-input", "off", "--no-vk-sync-overlap", "--vk-present-mode", "fifo"], False),
                ("r33_ws_wait2", "sync", "vulkan", "1x_384",
                 ["--vk-dx12-input", "off", "--no-vk-sync-overlap", "--vk-present-mode", "fifo_wait2"], False),
            ], blocks=n_blocks),
        ))

    if "r33_sync_overlap" in want:
        plan.append((
            "r33_sync_overlap_320_384",
            f"r33 Step 5 Vulkan Sync Overlap (2x_320_384) under fifo_wait2 & fifo_latest ({n_blocks} blocks)",
            mirrored_schedule([
                ("r33_so_w2_off", "sync", "vulkan", args.step5_preset,
                 ["--vk-dx12-input", "off", "--no-vk-sync-overlap", "--vk-present-mode", "fifo_wait2"], False),
                ("r33_so_w2_on", "sync", "vulkan", args.step5_preset,
                 ["--vk-dx12-input", "off", "--vk-sync-overlap", "--vk-present-mode", "fifo_wait2"], False),
                ("r33_so_flr_on", "sync", "vulkan", args.step5_preset,
                 ["--vk-dx12-input", "off", "--vk-sync-overlap", "--vk-present-mode", "fifo_latest"], False),
            ], blocks=n_blocks),
        ))

    if "r33_foveate_retest" in want:
        plan.append((
            "r33_foveate_vk_512_640",
            f"r33 Step 7 Vulkan Async 2x_512_640 Foveation off vs balanced (fifo_wait2, {n_blocks} blocks)",
            mirrored_schedule([
                ("r33_fv_off", "async", "vulkan", "2x_512_640",
                 ["--vk-dx12-input", "off", "--vk-present-mode", "fifo_wait2", "--no-thermal-relative-caps", "--foveate", "off"], False),
                ("r33_fv_bal", "async", "vulkan", "2x_512_640",
                 ["--vk-dx12-input", "off", "--vk-present-mode", "fifo_wait2", "--no-thermal-relative-caps", "--foveate", "balanced"], True),
            ], blocks=n_blocks),
        ))

    if "step1" in want:
        plan.append((
            "step1a_dx12_fov",
            "Step 1a/d: DX12 Async 2x_512_640 Foveation off vs balanced (cap OFF, ABBA)",
            mirrored_schedule([
                ("s1_dx12_fov_off", "async", "dx12", "2x_512_640",
                 ["--no-framewarp", "--no-thermal-relative-caps", "--foveate", "off"], False),
                ("s1_dx12_fov_bal", "async", "dx12", "2x_512_640",
                 ["--no-framewarp", "--no-thermal-relative-caps", "--foveate", "balanced"], True),
            ]),
        ))
        plan.append((
            "step1a_vk_fov",
            "Step 1a/d: Pure Vulkan Async 2x_512_640 Foveation off vs balanced (cap OFF, ABBA)",
            mirrored_schedule([
                ("s1_vk_fov_off", "async", "vulkan", "2x_512_640",
                 ["--vk-dx12-input", "off", "--no-thermal-relative-caps", "--foveate", "off"], False),
                ("s1_vk_fov_bal", "async", "vulkan", "2x_512_640",
                 ["--vk-dx12-input", "off", "--no-thermal-relative-caps", "--foveate", "balanced"], True),
            ]),
        ))
        plan.append((
            "step1b_dx12_cap",
            "Step 1a/c: DX12 Async 2x_512_640 (balanced) Thermal Relative Cap OFF vs ON (ABBA)",
            mirrored_schedule([
                ("s1_dx12_cap_off", "async", "dx12", "2x_512_640",
                 ["--no-framewarp", "--foveate", "balanced", "--no-thermal-relative-caps"], True),
                ("s1_dx12_cap_on", "async", "dx12", "2x_512_640",
                 ["--no-framewarp", "--foveate", "balanced", "--thermal-relative-caps"], True),
            ]),
        ))
        plan.append((
            "step1b_vk_cap",
            "Step 1a/c: Pure Vulkan Async 2x_512_640 (balanced) Thermal Relative Cap OFF vs ON (ABBA)",
            mirrored_schedule([
                ("s1_vk_cap_off", "async", "vulkan", "2x_512_640",
                 ["--vk-dx12-input", "off", "--foveate", "balanced", "--no-thermal-relative-caps"], True),
                ("s1_vk_cap_on", "async", "vulkan", "2x_512_640",
                 ["--vk-dx12-input", "off", "--foveate", "balanced", "--thermal-relative-caps"], True),
            ]),
        ))

    if "step1_60fps" in want:
        plan.append((
            "step1c_60fps_cap_dx12",
            "Step 1a/c (60 FPS Hot): DX12 Async 1x_640 Thermal Relative Cap OFF vs ON (ABBA)",
            mirrored_schedule([
                ("s1_60_dx12_cap_off", "async", "dx12", "1x_640",
                 ["--no-framewarp", "--no-thermal-relative-caps"], False),
                ("s1_60_dx12_cap_on", "async", "dx12", "1x_640",
                 ["--no-framewarp", "--thermal-relative-caps"], False),
            ]),
        ))
        plan.append((
            "step1c_60fps_cap_vk",
            "Step 1a/c (60 FPS Hot): Pure Vulkan Async 1x_640 Thermal Relative Cap OFF vs ON (ABBA)",
            mirrored_schedule([
                ("s1_60_vk_cap_off", "async", "vulkan", "1x_640",
                 ["--vk-dx12-input", "off", "--no-thermal-relative-caps"], False),
                ("s1_60_vk_cap_on", "async", "vulkan", "1x_640",
                 ["--vk-dx12-input", "off", "--thermal-relative-caps"], False),
            ]),
        ))

    if "step4" in want:
        rb = args.dx12_readback
        async_specs = [
            ("s4_async_vk_pure", "async", "vulkan", "1x_640",
             ["--vk-dx12-input", "off", "--no-thermal-relative-caps"], False),
            ("s4_async_vk_dx12in", "async", "vulkan", "1x_640",
             ["--vk-dx12-input", args.vk_dx12_input_arm, "--vk-dx12-readback", rb,
              "--no-thermal-relative-caps"], False),
            ("s4_async_dx12_ref", "async", "dx12", "1x_640",
             ["--no-framewarp", "--no-thermal-relative-caps"], False),
        ]
        if args.include_direct and rb != "direct":
            async_specs.insert(2, (
                "s4_async_vk_dx12dir", "async", "vulkan", "1x_640",
                ["--vk-dx12-input", args.vk_dx12_input_arm, "--vk-dx12-readback", "direct",
                 "--no-thermal-relative-caps"], False,
            ))
        plan.append((
            "step4_async_640",
            f"Step 4A: Async 1x_640 Pure Vulkan vs Vulkan+DX12-Input({args.vk_dx12_input_arm}/{rb}) vs DX12 Overlap",
            mirrored_schedule(async_specs),
        ))

        sync_specs = [
            ("s4_sync_vk_pure", "sync", "vulkan", "1x_384",
             ["--vk-dx12-input", "off", "--no-vk-sync-overlap"], False),
            ("s4_sync_vk_dx12in", "sync", "vulkan", "1x_384",
             ["--vk-dx12-input", args.vk_dx12_input_arm, "--vk-dx12-readback", rb,
              "--no-vk-sync-overlap"], False),
            ("s4_sync_dx12_ref", "sync", "dx12", "1x_384", [], False),
        ]
        if args.include_direct and rb != "direct":
            sync_specs.insert(2, (
                "s4_sync_vk_dx12dir", "sync", "vulkan", "1x_384",
                ["--vk-dx12-input", args.vk_dx12_input_arm, "--vk-dx12-readback", "direct",
                 "--no-vk-sync-overlap"], False,
            ))
        plan.append((
            "step4_sync_384",
            f"Step 4B: Sync 1x_384 Pure Vulkan vs Vulkan+DX12-Input({args.vk_dx12_input_arm}/{rb}) vs DX12 Sync",
            mirrored_schedule(sync_specs),
        ))

    if "step5" in want:
        plan.append((
            "step5_vk_sync_overlap",
            f"Step 5: Pure Vulkan Sync ({args.step5_preset}) --no-vk-sync-overlap vs --vk-sync-overlap (ABBA)",
            mirrored_schedule([
                ("s5_vk_sync_off", "sync", "vulkan", args.step5_preset,
                 ["--vk-dx12-input", "off", "--no-vk-sync-overlap"], False),
                ("s5_vk_sync_on", "sync", "vulkan", args.step5_preset,
                 ["--vk-dx12-input", "off", "--vk-sync-overlap"], False),
            ]),
        ))

    if "vk_wsi" in want:
        plan.append((
            "vk_wsi_async_640",
            "Vulkan WSI Present Pacing (Async 1x_640): fifo_latest vs fifo vs fifo_wait2 vs fifo_wait1 vs VK+DX12(fifo) vs DX12",
            mirrored_schedule([
                ("wsi_a_vk_flr", "async", "vulkan", "1x_640",
                 ["--vk-dx12-input", "off", "--vk-present-mode", "fifo_latest"], False),
                ("wsi_a_vk_fifo", "async", "vulkan", "1x_640",
                 ["--vk-dx12-input", "off", "--vk-present-mode", "fifo"], False),
                ("wsi_a_vk_wait2", "async", "vulkan", "1x_640",
                 ["--vk-dx12-input", "off", "--vk-present-mode", "fifo_wait2"], False),
                ("wsi_a_vk_wait1", "async", "vulkan", "1x_640",
                 ["--vk-dx12-input", "off", "--vk-present-mode", "fifo_wait1"], False),
                ("wsi_a_vkdx_fifo", "async", "vulkan", "1x_640",
                 ["--vk-dx12-input", "on", "--vk-dx12-readback", "copy", "--vk-present-mode", "fifo"], False),
                ("wsi_a_dx12_ref", "async", "dx12", "1x_640",
                 ["--no-framewarp"], False),
            ]),
        ))

    if "vk_wsi_sync" in want:
        plan.append((
            "vk_wsi_sync_384",
            "Vulkan WSI Present Pacing (Sync 1x_384): fifo_latest vs fifo vs fifo_wait2 vs VK+DX12(fifo) vs DX12",
            mirrored_schedule([
                ("wsi_s_vk_flr", "sync", "vulkan", "1x_384",
                 ["--vk-dx12-input", "off", "--no-vk-sync-overlap", "--vk-present-mode", "fifo_latest"], False),
                ("wsi_s_vk_fifo", "sync", "vulkan", "1x_384",
                 ["--vk-dx12-input", "off", "--no-vk-sync-overlap", "--vk-present-mode", "fifo"], False),
                ("wsi_s_vk_wait2", "sync", "vulkan", "1x_384",
                 ["--vk-dx12-input", "off", "--no-vk-sync-overlap", "--vk-present-mode", "fifo_wait2"], False),
                ("wsi_s_vkdx_fifo", "sync", "vulkan", "1x_384",
                 ["--vk-dx12-input", "on", "--vk-dx12-readback", "copy", "--no-vk-sync-overlap", "--vk-present-mode", "fifo"], False),
                ("wsi_s_dx12_ref", "sync", "dx12", "1x_384", [], False),
            ]),
        ))

    return plan


def run_arm(
    overlay_exe: Path,
    env: dict[str, str],
    sampler: TelemetrySampler,
    work_dir: Path,
    hwnd: int,
    tag: str,
    group: str,
    mode: str,
    presentation: str,
    preset: str,
    extra_args: list[str],
    seconds: int,
    warmup_seconds: int,
    expect_foveated: bool,
    block_idx: int = 1,
    use_presentmon: bool = False,
    trace_lifecycle: bool = False,
    expect_heavy_load: bool = True,
    expect_auto_off: bool = False,
    allow_zero_fills: bool = False,
    camera_macro_cfg: cm.CameraMacroConfig | None = None,
) -> dict:
    if not ct.windll.user32.IsWindow(ct.c_void_p(hwnd)):
        raise RuntimeError(f"Target window HWND={hwnd} disappeared before {tag}")

    log_json = work_dir / f"{tag}.json"
    stderr_log = work_dir / f"{tag}.stderr.log"
    pm_csv = work_dir / f"{tag}.presentmon.csv"
    log_json.unlink(missing_ok=True)
    pm_csv.unlink(missing_ok=True)

    cmd = [
        str(overlay_exe),
        "--config", str(fc.bundle("b")),
        "--hwnd", str(hwnd),
        "--always-visible", "--no-prefs", "--hide-menu",
        "--threads", "8",
        f"--{mode}",
        "--presentation", presentation,
        "--capture", "wgc",
        "--preset", preset,
        "--no-share-cpu",
        "--no-auto-preset",
        "--warmup-seconds", str(warmup_seconds),
        "--session-seconds", str(seconds),
        "--session-log", str(log_json),
    ]
    if trace_lifecycle and "--trace-lifecycle" not in extra_args:
        cmd.append("--trace-lifecycle")
    if mode == "async":
        cmd.append("--local-motion")
    else:
        cmd.append("--sync-player")
    cmd.extend(extra_args)

    t0 = time.monotonic()
    pm_err: str | None = None
    macro_runner: cm.CameraMacroRunner | None = None
    macro_stats: dict | None = None
    if camera_macro_cfg and camera_macro_cfg.active():
        macro_runner = cm.CameraMacroRunner(hwnd, camera_macro_cfg)
        macro_runner.start()
        time.sleep(0.25)
    try:
        if use_presentmon:
            rc_code, pm_err = dc.launch_overlay_with_presentmon(
                cmd, cwd=ROOT, env=env, stderr_path=stderr_log, presentmon_csv=pm_csv,
                seconds=seconds + warmup_seconds, timeout=seconds + warmup_seconds + 90,
            )
        else:
            with stderr_log.open("wb") as errf:
                proc = subprocess.run(cmd, cwd=ROOT, env=env, stdout=subprocess.DEVNULL, stderr=errf,
                                      timeout=seconds + warmup_seconds + 90)
                rc_code = proc.returncode
    finally:
        if macro_runner is not None:
            macro_stats = macro_runner.stop()
    elapsed = time.monotonic() - t0
    if rc_code != 0:
        tail = stderr_log.read_text(encoding="utf-8", errors="ignore")[-1200:]
        raise RuntimeError(f"overlay exited {rc_code} on {tag}:\n{tail}")

    time.sleep(0.5)
    sess = json.loads(log_json.read_text(encoding="utf-8"))
    extracted, missing_keys = extract_session_metrics(
        sess, mode=mode, presentation=presentation, extra_args=extra_args,
    )
    dur = float(extracted["duration_s"])
    presents = int(extracted["presents_ok"])

    rails: dict[str, float] = {}
    win = sess.get("wall_window_epoch_ms")
    if win and len(win) == 2:
        wp = window_power(sampler.snapshot_samples(), win)
        rails = {k: round(float(v["mean_w"]), 2) for k, v in wp.items()
                 if isinstance(v, dict) and "mean_w" in v}

    row = {
        "tag": tag,
        "group": group,
        "block": block_idx,
        "mode": mode,
        "presentation": presentation,
        "cli_flags": list(extra_args),
        "camera_macro": macro_stats,
        "wall_s": round(elapsed, 2),
        "soc_w": rails.get("SOC"),
        "gpu_w": rails.get("GPU"),
        "npu_w": rails.get("NPU"),
        **extracted,
    }
    if not row["preset"]:
        row["preset"] = preset

    pjoin = (sess.get("present_join") or {}).get("rows")
    ssplit = (sess.get("frame_stage_split") or {}).get("rows")
    if pjoin:
        row["wait_gap_correlation"] = dc.analyze_wait_gap_correlation(pjoin)

    pm_summary: dict | None = None
    if use_presentmon:
        qwin = sess.get("qpc_window")
        qfreq = sess.get("qpc_frequency")
        if pm_err:
            pm_summary = {"status": "unavailable", "reason": pm_err}
        elif qwin and len(qwin) == 2 and qfreq:
            pm_summary = dc.parse_presentmon_csv(
                pm_csv,
                qpc_window=(int(qwin[0]), int(qwin[1])),
                qpc_frequency=int(qfreq),
                expected_duration_s=dur,
                expected_real_presents=presents,
                submitted_fills=int(row["fills_presented"]),
                present_join_rows=pjoin,
                stage_split_rows=ssplit,
            )
        else:
            pm_summary = {"status": "unavailable", "reason": "Session JSON missing qpc_window/qpc_frequency"}

    exp_dx12_in = _flag_value(extra_args, "--vk-dx12-input", "auto" if presentation == "vulkan" else "")
    # Under r36+ shipped defaults, Tier-2 single-submit legitimately takes priority over DX12 input at >=42 FPS.
    tier2_superseded_dx12 = (
        mode == "async"
        and presentation == "vulkan"
        and exp_dx12_in == "auto"
        and _flag_value(extra_args, "--vk-tier2-gate", "auto") != "block"
        and float(row.get("vk_tier2_pct") or 0.0) >= 50.0
    )
    exp_dx12_auto_on = (presentation == "vulkan") and (exp_dx12_in == "auto") and bool(expect_heavy_load) and not tier2_superseded_dx12
    exp_dx12_auto_off = (presentation == "vulkan") and (exp_dx12_in == "auto") and bool(expect_auto_off)
    exp_vk_pm = _flag_value(extra_args, "--vk-present-mode", "") if presentation == "vulkan" else ""
    exp_sync_ov = ("--vk-sync-overlap" in extra_args) and (mode == "sync") and (float(row.get("game_fps") or 0.0) >= 35.0)
    exp_fills = ("--vk-framewarp" in extra_args) and (mode == "async") and not allow_zero_fills

    validity = dc.evaluate_run_validity(
        expected_presentation=presentation,
        dx12_frames=row["dx12_frames"],
        vk_frames=row["vk_frames"],
        cpu_frames=row["cpu_frames"],
        dx12_failed=row["dx12_failed"],
        vk_failed=row["vk_failed"],
        vk_faults=row["vk_faults"],
        occluded=row["occluded"],
        expect_foveated=expect_foveated,
        foveation_enabled=row["foveation_enabled"],
        preset=row["preset"],
        foveated_preset=row["foveated_preset"],
        foveation_single=row.get("foveation_single") or "",
        expect_fills=exp_fills,
        fills_presented=row["fills_presented"],
        expect_dx12_input=exp_dx12_in,
        vk_dx12_submits=int(row["vk_dx12_submits"] or 0),
        expect_dx12_auto_on=exp_dx12_auto_on,
        vk_dx12_auto_on=int(row["vk_dx12_auto_on"] or 0),
        expect_dx12_auto_off=exp_dx12_auto_off,
        vk_dx12_auto_off=int(row["vk_dx12_auto_off"] or 0),
        expect_sync_overlap=exp_sync_ov,
        sync_overlapped_frames=int(row["sync_overlapped"] or 0),
        expect_vk_present_mode=exp_vk_pm,
        actual_vk_present_mode=row["vk_actual_present_mode"] or "",
        missing_keys=missing_keys,
        require_power=True,
        soc_w=row["soc_w"],
        require_presentmon=use_presentmon,
        pm_summary=pm_summary,
    )
    if macro_stats:
        if "focused_pct" in macro_stats and macro_stats["focused_pct"] is not None:
            _focused_pct = float(macro_stats["focused_pct"])
        else:
            _tt = int(macro_stats.get("ticks_total") or 0)
            _tp = int(macro_stats.get("ticks_paused_unfocused") or 0)
            _focused_pct = (100.0 * max(0, _tt - _tp) / _tt) if _tt > 0 else 0.0
        if _focused_pct < 90.0:
            validity["inconclusive"].append(
                f"CAMERA_MACRO_UNFOCUSED(focused={_focused_pct:.1f}%,active={macro_stats.get('active_pct')}%,paused={macro_stats.get('ticks_paused_unfocused')})"
            )
            if validity["status"] == "VALID":
                validity["status"] = "INCONCLUSIVE"
    row["validity"] = validity
    row["issues"] = list(validity["failures"]) + list(validity["inconclusive"])
    if pm_summary is not None:
        row["presentmon"] = pm_summary
        if pm_summary.get("stage_split"):
            row["stage_split"] = pm_summary["stage_split"]
    row.update(dc.enrich_energy_and_display_age(row, pm_summary))

    def _fmt(v, spec: str = "", suffix: str = "") -> str:
        if v is None:
            return "n/a"
        return (f"{v:{spec}}" if spec else str(v)) + suffix

    status = validity["status"] if validity["status"] == "VALID" else f"{validity['status']}:{','.join(row['issues'])}"
    pm_str = ""
    if pm_summary and pm_summary.get("status") == "measured":
        pm_str = (
            f" | PM disp={_fmt(pm_summary.get('displayed_fps'))}fps "
            f"drop={_fmt(pm_summary.get('superseded_dropped'))} "
            f"cAge95={_fmt(row.get('confirmed_age_p95_ms'), '', 'ms')} "
            f"pic={_fmt(row.get('picture_delay_mean_ms'), '.1f')}/{_fmt(row.get('picture_delay_p95_ms'), '.1f')}ms"
            f"(s2p={_fmt(row.get('source_to_pickup_mean_ms'), '+.1f')}) "
            f"J/disp={_fmt(row.get('joules_per_confirmed_display'))}"
        )
    cam_str = ""
    if macro_stats:
        cam_str = f" | cam={macro_stats['mode']}({macro_stats['active_pct']:.0f}%,dx={macro_stats['dx']})"
    mme_str = ""
    if row.get("mme_enabled") and row.get("mme_bad_moving_pct") is not None:
        mme_str = (
            f" | mme_all={_fmt(row.get('mme_bad_pct'), '.1f', '%')} "
            f"mov={row['mme_bad_moving_pct']:.1f}% stl={_fmt(row.get('mme_bad_still_pct'), '.1f', '%')} "
            f"gu={_fmt(row.get('mme_gave_up_pct'), '.1f', '%')}"
        )
    print(
        f"  [{status}] {tag:<22} | fresh {row['fresh_s']:5.2f}/s | age50/95 {row['age_p50_ms']:5.1f}/{row['age_p95_ms']:5.1f}ms "
        f"| gap95/99 {row['gap_p95_ms']:5.1f}/{_fmt(row.get('gap_p99_ms'), '.1f')}ms(>1.5x={_fmt(row.get('long_gap_share_pct'), '.1f', '%')}) "
        f"| game {row['game_fps']:5.1f} (gate {_fmt(row.get('vk_gate_fps_p50'), '.1f')}) "
        f"| T={_fmt(row.get('vk_tier0_pct'), '.0f')}/{_fmt(row.get('vk_tier1_pct'), '.0f')}/{_fmt(row.get('vk_tier2_pct'), '.0f')}% ss={_fmt(row.get('vk_single_submit_pct'), '.0f', '%')} "
        f"| SoC {_fmt(row['soc_w'], '', 'W')} GPU {_fmt(row['gpu_w'], '', 'W')} NPU {_fmt(row['npu_w'], '', 'W')} "
        f"| pm={row['vk_actual_present_mode'] or 'n/a'} pace={row['pace_wait_placement']}({_fmt(row['pace_wait_p50_ms'])}/{_fmt(row['pace_wait_p95_ms'], '', 'ms')}) "
        f"dxIn={_fmt(row['vk_dx12_submits'])}(share={_fmt(row['dx12_active_share_pct'], '.1f', '%')},"
        f"late={_fmt(row['dx12_late_draw_rate_pct'], '.1f', '%')},"
        f"bo={_fmt(row['dx12_service_backoffs'])},rp={_fmt(row['dx12_service_reprobes'])},"
        f"svc={_fmt(row['vk_dx12_service_p50_ms'])}/{_fmt(row['vk_dx12_service_p95_ms'], '', 'ms')},"
        f"w={_fmt(row['dx12_wait_p95_ms'])}/{_fmt(row['dx12_wait_max_ms'], '', 'ms')},"
        f"on/off={_fmt(row['vk_dx12_auto_on'])}/{_fmt(row['vk_dx12_auto_off'])}) "
        f"acq95={_fmt(row['acquire_p95_ms'], '', 'ms')} ov={_fmt(row['sync_overlapped'])} "
        f"pick50/95={_fmt(row['npu_pickup_p50_ms'])}/{_fmt(row['npu_pickup_p95_ms'], '', 'ms')}{mme_str}{cam_str}{pm_str}",
        flush=True,
    )
    return row


def summarize_group(rows: list[dict]) -> dict:
    def med_spread(key: str) -> dict | None:
        vals = [float(r[key]) for r in rows if r.get(key) is not None]
        if not vals:
            return None
        return {
            "med": round(statistics.median(vals), 2),
            "min": round(min(vals), 2),
            "max": round(max(vals), 2),
            "spread": round(max(vals) - min(vals), 2),
            "n": len(vals),
        }

    placements = sorted({str(r.get("pace_wait_placement") or "n/a") for r in rows})
    return {
        "group": rows[0]["group"],
        "fresh_s": med_spread("fresh_s"),
        "age_p50_ms": med_spread("age_p50_ms"),
        "age_p95_ms": med_spread("age_p95_ms"),
        "gap_p95_ms": med_spread("gap_p95_ms"),
        "gap_p99_ms": med_spread("gap_p99_ms"),
        "long_gap_share_pct": med_spread("long_gap_share_pct"),
        "game_fps": med_spread("game_fps"),
        "vk_gate_fps_p50": med_spread("vk_gate_fps_p50"),
        "vk_tier0_pct": med_spread("vk_tier0_pct"),
        "vk_tier1_pct": med_spread("vk_tier1_pct"),
        "vk_tier2_pct": med_spread("vk_tier2_pct"),
        "vk_single_submit_pct": med_spread("vk_single_submit_pct"),
        "pace_before_active_pct": med_spread("pace_before_active_pct"),
        "pace_wait_p50_ms": med_spread("pace_wait_p50_ms"),
        "pace_wait_p95_ms": med_spread("pace_wait_p95_ms"),
        "pace_wait_placement": placements[0] if len(placements) == 1 else ",".join(placements),
        "npu_pickup_p50_ms": med_spread("npu_pickup_p50_ms"),
        "npu_pickup_p95_ms": med_spread("npu_pickup_p95_ms"),
        "dx12_active_share_pct": med_spread("dx12_active_share_pct"),
        "dx12_late_draw_rate_pct": med_spread("dx12_late_draw_rate_pct"),
        "dx12_service_backoffs": med_spread("dx12_service_backoffs"),
        "dx12_service_reprobes": med_spread("dx12_service_reprobes"),
        "vk_flow_shed_pct": med_spread("vk_flow_shed_pct"),
        "vk_flow_shed_switches": med_spread("vk_flow_shed_switches"),
        "vk_stage_flow_p95_ms": med_spread("vk_stage_flow_p95_ms"),
        "vk_stage_recon_p95_ms": med_spread("vk_stage_recon_p95_ms"),
        "vk_stage_recon_over10_pct": med_spread("vk_stage_recon_over10_pct"),
        "mme_bad_pct": med_spread("mme_bad_pct"),
        "mme_bad_moving_pct": med_spread("mme_bad_moving_pct"),
        "mme_bad_still_pct": med_spread("mme_bad_still_pct"),
        "mme_gave_up_pct": med_spread("mme_gave_up_pct"),
        "mme_by_age": {
            bucket: {
                "bad_moving_pct": round(statistics.median(mvs), 2) if mvs else None,
                "bad_still_pct": round(statistics.median(sts), 2) if sts else None,
                "frames_med": round(statistics.median(frs), 1) if frs else None,
            }
            for bucket in ("lt_40ms", "40_80ms", "80_120ms", "ge_120ms")
            for mvs in [[float(r["mme_by_age"][bucket]["bad_moving_pct"]) for r in rows if isinstance(r.get("mme_by_age"), dict) and isinstance(r["mme_by_age"].get(bucket), dict) and r["mme_by_age"][bucket].get("bad_moving_pct") is not None]]
            for sts in [[float(r["mme_by_age"][bucket]["bad_still_pct"]) for r in rows if isinstance(r.get("mme_by_age"), dict) and isinstance(r["mme_by_age"].get(bucket), dict) and r["mme_by_age"][bucket].get("bad_still_pct") is not None]]
            for frs in [[float(r["mme_by_age"][bucket]["frames"]) for r in rows if isinstance(r.get("mme_by_age"), dict) and isinstance(r["mme_by_age"].get(bucket), dict) and r["mme_by_age"][bucket].get("frames") is not None]]
            if frs
        } or None,
        "vk_dx12_adaptive_wait_ms_last": med_spread("vk_dx12_adaptive_wait_ms_last"),
        "soc_w": med_spread("soc_w"),
        "gpu_w": med_spread("gpu_w"),
        "npu_w": med_spread("npu_w"),
        "issues": sum(len(r["issues"]) for r in rows),
    }


def fmt_ms_cell(d: dict | None) -> str:
    if not d:
        return "n/a"
    return f"{d['med']:.2f} ({d['min']:.2f}..{d['max']:.2f})"


def print_phase_summary(phase_id: str, desc: str, phase_rows: list[dict]) -> dict[str, dict]:
    by_group: dict[str, list[dict]] = {}
    for r in phase_rows:
        by_group.setdefault(r["group"], []).append(r)
    summaries = {g: summarize_group(rs) for g, rs in by_group.items()}
    print(f"\n  Summary [{phase_id}] — {desc}", flush=True)
    print(
        f"  {'Group':<20} | {'fresh/s':<17} | {'age50/95 ms':<14} | {'gap95/99 (>1.5x%)':<21} | {'game / gate FPS':<18} "
        f"| {'T0/T1/T2% (ss%)':<19} | {'pick50/95 ms':<13} | {'pace50/95 ms (where)':<26} | {'dx12% / late% / bo / rp':<24} | {'SoC/GPU/NPU W'}",
        flush=True,
    )
    for g, s in summaries.items():
        sw = f"{s['soc_w']['med']:.1f}/{s['gpu_w']['med']:.1f}/{s['npu_w']['med']:.1f}" if (s["soc_w"] and s["gpu_w"] and s["npu_w"]) else "n/a"
        a50_95 = f"{s['age_p50_ms']['med']:.1f}/{s['age_p95_ms']['med']:.1f}" if (s["age_p50_ms"] and s["age_p95_ms"]) else "n/a"
        g95 = f"{s['gap_p95_ms']['med']:.1f}" if s["gap_p95_ms"] else "n/a"
        g99 = f"{s['gap_p99_ms']['med']:.1f}" if s.get("gap_p99_ms") else "n/a"
        lgs = f"{s['long_gap_share_pct']['med']:.1f}%" if s.get("long_gap_share_pct") else "n/a"
        gap_col = f"{g95}/{g99} ({lgs})"
        gfps = f"{s['game_fps']['med']:.1f}" if s["game_fps"] else "n/a"
        gate_fps = f"{s['vk_gate_fps_p50']['med']:.1f}" if s.get("vk_gate_fps_p50") else "n/a"
        fps_col = f"{gfps} / {gate_fps}"
        t_col = (
            f"{s['vk_tier0_pct']['med']:.0f}/{s['vk_tier1_pct']['med']:.0f}/{s['vk_tier2_pct']['med']:.0f}% "
            f"({s['vk_single_submit_pct']['med']:.0f}%)"
            if (s.get("vk_tier0_pct") and s.get("vk_single_submit_pct"))
            else (
                f"{s['vk_tier0_pct']['med']:.0f}/{s['vk_tier1_pct']['med']:.0f}/{s['vk_tier2_pct']['med']:.0f}% (n/a)"
                if s.get("vk_tier0_pct") else "n/a"
            )
        )
        pk = f"{s['npu_pickup_p50_ms']['med']:.1f}/{s['npu_pickup_p95_ms']['med']:.1f}" if (s["npu_pickup_p50_ms"] and s["npu_pickup_p95_ms"]) else "n/a"
        pw = (
            f"{s['pace_wait_p50_ms']['med']:.2f}/{s['pace_wait_p95_ms']['med']:.2f} ({s['pace_wait_placement']})"
            if (s["pace_wait_p50_ms"] and s["pace_wait_p95_ms"])
            else f"n/a ({s['pace_wait_placement']})"
        )
        sh = f"{s['dx12_active_share_pct']['med']:.1f}%" if s["dx12_active_share_pct"] else "n/a"
        lt = f"{s['dx12_late_draw_rate_pct']['med']:.1f}%" if s["dx12_late_draw_rate_pct"] else "n/a"
        bo = f"{s['dx12_service_backoffs']['med']:.0f}" if s["dx12_service_backoffs"] else "n/a"
        rp = f"{s['dx12_service_reprobes']['med']:.0f}" if s["dx12_service_reprobes"] else "n/a"
        print(
            f"  {g:<20} | {fmt_ms_cell(s['fresh_s']):<17} | {a50_95:<14} "
            f"| {gap_col:<21} | {fps_col:<18} | {t_col:<19} "
            f"| {pk:<13} | {pw:<26} | {f'{sh}/{lt}/{bo}/{rp}':<24} | {sw}",
            flush=True,
        )
        extras: list[str] = []
        if s.get("mme_bad_pct") or s.get("mme_bad_moving_pct"):
            ba = f"{s['mme_bad_pct']['med']:.2f}%" if s.get("mme_bad_pct") else "n/a"
            bm = f"{s['mme_bad_moving_pct']['med']:.2f}%" if s.get("mme_bad_moving_pct") else "n/a"
            bs_s = f"{s['mme_bad_still_pct']['med']:.2f}%" if s.get("mme_bad_still_pct") else "n/a"
            gu = f"{s['mme_gave_up_pct']['med']:.2f}%" if s.get("mme_gave_up_pct") else "n/a"
            extras.append(f"MME badAll={ba} badMov={bm} badStl={bs_s} gaveUp={gu}")
        dx_rows = [r for r in by_group[g] if r.get("dx12_draw_gpu_p50_ms") is not None]
        if dx_rows:
            dw50 = statistics.median(r["dx12_draw_wait_p50_ms"] for r in dx_rows)
            dw95 = statistics.median(r["dx12_draw_wait_p95_ms"] for r in dx_rows)
            dg50 = statistics.median(r["dx12_draw_gpu_p50_ms"] for r in dx_rows)
            dg95 = statistics.median(r["dx12_draw_gpu_p95_ms"] for r in dx_rows)
            do10 = statistics.median(r["dx12_draw_over10_pct"] for r in dx_rows)
            step_str = ""
            if dx_rows[0].get("dx12_draw_step_p50_ms") is not None:
                ds50 = statistics.median(r["dx12_draw_step_p50_ms"] for r in dx_rows if r.get("dx12_draw_step_p50_ms") is not None)
                df50 = statistics.median(r["dx12_draw_flow_p50_ms"] for r in dx_rows if r.get("dx12_draw_flow_p50_ms") is not None)
                dr50 = statistics.median(r["dx12_draw_recon_p50_ms"] for r in dx_rows if r.get("dx12_draw_recon_p50_ms") is not None)
                step_str = f" (step={ds50:.3f} flow={df50:.3f} recon={dr50:.3f}ms)"
            extras.append(f"DX12_DRAW wait={dw50:.2f}/{dw95:.2f}ms gpu={dg50:.2f}/{dg95:.2f}ms{step_str} >10ms={do10:.2f}%")
        dxf_rows = [r for r in by_group[g] if r.get("dx12_inline_step_draws") is not None and r["presentation"] == "dx12"]
        if dxf_rows:
            inl_med = statistics.median(r["dx12_inline_step_draws"] for r in dxf_rows)
            rg_med = statistics.median(r["dx12_router_graphics"] for r in dxf_rows if r.get("dx12_router_graphics") is not None) if any(r.get("dx12_router_graphics") is not None for r in dxf_rows) else 0
            rc_med = statistics.median(r["dx12_router_compute"] for r in dxf_rows if r.get("dx12_router_compute") is not None) if any(r.get("dx12_router_compute") is not None for r in dxf_rows) else 0
            rr_med = statistics.median(r["dx12_router_rejected"] for r in dxf_rows if r.get("dx12_router_rejected") is not None) if any(r.get("dx12_router_rejected") is not None for r in dxf_rows) else 0
            rs_med = statistics.median(r["dx12_router_slow"] for r in dxf_rows if r.get("dx12_router_slow") is not None) if any(r.get("dx12_router_slow") is not None for r in dxf_rows) else 0
            extras.append(f"DX12_FLOW inline={inl_med:.0f} router(gfx={rg_med:.0f},cmp={rc_med:.0f},rej={rr_med:.0f},slow={rs_med:.0f})")
        vk_stg_rows = [r for r in by_group[g] if r.get("vk_stage_recon_over10_pct") is not None]
        if vk_stg_rows:
            vr50 = statistics.median(r["vk_stage_recon_p50_ms"] for r in vk_stg_rows)
            vr95 = statistics.median(r["vk_stage_recon_p95_ms"] for r in vk_stg_rows)
            vro10 = statistics.median(r["vk_stage_recon_over10_pct"] for r in vk_stg_rows)
            vd50 = statistics.median(r["vk_stage_draw_p50_ms"] for r in vk_stg_rows)
            vd95 = statistics.median(r["vk_stage_draw_p95_ms"] for r in vk_stg_rows)
            extras.append(f"VK_DRAW draw={vd50:.2f}/{vd95:.2f}ms recon={vr50:.2f}/{vr95:.2f}ms >10ms={vro10:.2f}%")
        la_rows = [r for r in by_group[g] if r.get("late_apex_hit_feasible_pct") is not None]
        if la_rows:
            ho = statistics.median(r["late_apex_hit_oracle_pct"] for r in la_rows)
            hf = statistics.median(r["late_apex_hit_feasible_pct"] for r in la_rows)
            ow = statistics.median(r["late_apex_own_frame_pct"] for r in la_rows)
            pr = statistics.median(r["late_apex_recon_preempted_pct"] for r in la_rows)
            un_vals = [r["late_apex_unused_inf_pct"] for r in la_rows if r.get("late_apex_unused_inf_pct") is not None]
            un = statistics.median(un_vals) if un_vals else 0.0
            extras.append(f"LATE_APEX_SHADOW hit(orc/feas)={ho:.1f}/{hf:.1f}% own={ow:.1f}% unused={un:.1f}% preempt={pr:.1f}%")
        ld_rows = [r for r in by_group[g] if r.get("vk_late_apex_mode") == "deferred"]
        if ld_rows:
            lh = statistics.median(r["vk_late_apex_hits"] for r in ld_rows if r.get("vk_late_apex_hits") is not None)
            lo = statistics.median(r["vk_late_apex_own_catches"] for r in ld_rows if r.get("vk_late_apex_own_catches") is not None)
            lr_vals = [r["vk_late_apex_hit_rate_pct"] for r in ld_rows if r.get("vk_late_apex_hit_rate_pct") is not None]
            lr = statistics.median(lr_vals) if lr_vals else 0.0
            extras.append(f"VK_LATE_APEX_DEF hits={lh:.0f} ({lr:.1f}%) own={lo:.0f}")
        cr_rows = [r for r in by_group[g] if r.get("vk_corr_ring_uploads") is not None]
        if cr_rows:
            cu = statistics.median(r["vk_corr_ring_uploads"] for r in cr_rows)
            cr = statistics.median(r["vk_corr_ring_reused"] for r in cr_rows)
            cs = statistics.median(r["vk_corr_ring_saved_mb"] for r in cr_rows)
            extras.append(f"CORR_RING up={cu:.0f} reuse={cr:.0f} saved={cs:.1f}MiB")
        ssb_rows = [r["sync_stage_breakdown"] for r in by_group[g] if isinstance(r.get("sync_stage_breakdown"), dict)]
        if ssb_rows:
            def _smed(k: str, pct: str) -> float:
                vals = [d[k][pct] for d in ssb_rows if isinstance(d.get(k), dict) and d[k].get(pct) is not None]
                return statistics.median(vals) if vals else 0.0
            extras.append(
                f"SYNC_STG(p50/p95 ms) cap={_smed('capture_ms','p50'):.1f}/{_smed('capture_ms','p95'):.1f} "
                f"prx={_smed('proxy_ms','p50'):.1f}/{_smed('proxy_ms','p95'):.1f} "
                f"npu={_smed('npu_ms','p50'):.1f}/{_smed('npu_ms','p95'):.1f} "
                f"drw={_smed('draw_ms','p50'):.1f}/{_smed('draw_ms','p95'):.1f} "
                f"prs={_smed('present_ms','p50'):.1f}/{_smed('present_ms','p95'):.1f} "
                f"(pwait={_smed('present_wait_ms','p50'):.1f}/{_smed('present_wait_ms','p95'):.1f})"
            )
        if extras:
            print(f"    -> {' | '.join(extras)}", flush=True)
    return summaries


def evaluate_verdicts(all_summaries: dict[str, dict[str, dict]]) -> list[str]:
    verdicts: list[str] = []

    for pid, off_k, on_k, label in (
        ("step1b_dx12_cap", "s1_dx12_cap_off", "s1_dx12_cap_on", "Step 1b DX12 2x_512_640 cap"),
        ("step1b_vk_cap", "s1_vk_cap_off", "s1_vk_cap_on", "Step 1b Vulkan 2x_512_640 cap"),
        ("step1c_60fps_cap_dx12", "s1_60_dx12_cap_off", "s1_60_dx12_cap_on", "Step 1c DX12 1x_640 60FPS cap"),
        ("step1c_60fps_cap_vk", "s1_60_vk_cap_off", "s1_60_vk_cap_on", "Step 1c Vulkan 1x_640 60FPS cap"),
    ):
        sm = all_summaries.get(pid)
        if sm and off_k in sm and on_k in sm and sm[off_k]["soc_w"] and sm[on_k]["soc_w"]:
            saved_w = sm[off_k]["soc_w"]["med"] - sm[on_k]["soc_w"]["med"]
            hot = sm[off_k]["soc_w"]["med"] >= 48.0
            verdict = "KEEP default ON" if (hot and saved_w >= 2.0) else "REVERT default to OFF (keep flag)"
            verdicts.append(
                f"{label}: SoC {sm[off_k]['soc_w']['med']:.2f}W -> {sm[on_k]['soc_w']['med']:.2f}W "
                f"(saved {saved_w:+.2f}W, hot={hot}) => {verdict}"
            )

    a4 = all_summaries.get("step4_async_640")
    s4 = all_summaries.get("step4_sync_384")
    if a4 and s4 and "s4_async_vk_pure" in a4 and "s4_async_vk_dx12in" in a4 and "s4_sync_vk_dx12in" in s4:
        a_pure = a4["s4_async_vk_pure"]
        a_dx = a4["s4_async_vk_dx12in"]
        s_dx = s4["s4_sync_vk_dx12in"]
        age_drop = a_pure["age_p95_ms"]["med"] - a_dx["age_p95_ms"]["med"]
        sync_age95 = s_dx["age_p95_ms"]["med"]
        fps_drop_pct = 100.0 * (a_pure["game_fps"]["med"] - a_dx["game_fps"]["med"]) / max(1e-6, a_pure["game_fps"]["med"])
        faults = a_dx["issues"] + s_dx["issues"]
        ok = (age_drop >= 15.0) and (sync_age95 <= 40.0) and (fps_drop_pct <= 1.0) and (faults == 0)
        verdicts.append(
            f"Step 4 (--vk-dx12-input): Async age95 drop={age_drop:+.1f}ms (need >=15.0), "
            f"Sync age95={sync_age95:.1f}ms (need <=40.0), game FPS drop={fps_drop_pct:+.2f}% (need <=1.0%), "
            f"issues={faults} => {'KEEP' if ok else 'DROP (leave unmerged / opt-in rejected)'}"
        )

    s5 = all_summaries.get("step5_vk_sync_overlap")
    if s5 and "s5_vk_sync_off" in s5 and "s5_vk_sync_on" in s5:
        off5, on5 = s5["s5_vk_sync_off"], s5["s5_vk_sync_on"]
        df = on5["fresh_s"]["med"] - off5["fresh_s"]["med"]
        da = on5["age_p95_ms"]["med"] - off5["age_p95_ms"]["med"]
        reg = (df < -0.5) or (da > 2.0) or (on5["issues"] > 0)
        verdicts.append(
            f"Step 5 (Clair Obscur Vulkan Sync Overlap): fresh {off5['fresh_s']['med']:.2f}->{on5['fresh_s']['med']:.2f}/s "
            f"({df:+.2f}/s), age95 {off5['age_p95_ms']['med']:.1f}->{on5['age_p95_ms']['med']:.1f}ms ({da:+.1f}ms), "
            f"issues={on5['issues']} => {'NO REGRESSION (PASS)' if not reg else 'REGRESSION DETECTED'}"
        )

    return verdicts


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--title", default="Clair Obscur", help="Primary heavy-3D game window title substring")
    ap.add_argument("--hot-60fps-title", default="", help="Optional 60 FPS Hot game title for Step 1c (1x_640 cap)")
    ap.add_argument("--phases", nargs="+", default=["all"],
                    choices=["all", "r35_all", "r35_7a_async", "r35_7b_auto_long", "r35_7c_sync",
                             "r35_7d_pace_before", "r35_7d_pace_fw",
                             "r36_all", "r36_kcd2_gap", "r36_clair_cliff", "r36_dx12_fov_area",
                             "r36_step3_tier2", "r36_step3_tier2_clair", "r36_step4_isolate", "r36_step5_kcd2_2x2",
                             "r37_kcd2_diag", "r37_step7_final",
                             "r37_step2_flow", "r37_step2_optA", "r37_step2_clair", "r37_step3_pickup",
                             "r37_step4_pace", "r37_step5_framewarp", "r37_step6_dx12_fov",
                             "r37_step7a_async", "r37_step7b_long", "r37_step7c_sync",
                             "r38_record_clips", "r38_step2_motion", "r38_step2_orbit", "r38_step2_var",
                             "r38_step3a_inline", "r38_step4_draws", "r38_step4_still", "r38_step4_orbit",
                             "r38_step5_sync", "r38_step6_fw", "r38_step6_light",
                             "r38_final", "r38_step7a_motion", "r38_step7b_orbit", "r38_step7c_still", "r38_step7d_sync",
                             "r38_dx12_catchup", "r38_dx12_motion", "r38_dx12_orbit", "r38_dx12_sync",
                             "r38_dx12_node1", "r38_dx12_n1_motion", "r38_dx12_n1_orbit",
                             "r41_all", "r41_shadow", "r41_late_apex", "r41_late_apex_fov", "r41_late_apex_mme", "r41_late_apex_mme_fov",
                             "r42_all", "r42_step1_uni", "r42_step1_fov", "r42_step4_uni", "r42_step4_fov", "r42_step5a_pure_vk", "r42_step5b_dx12_8x8",
                             "r43_step2a_shadow", "r43_step2b_sweep_uni", "r43_step2b_sweep_fov", "r43_step2c_marker",
                             "r43_step4_uni", "r43_step4_fov",
                             "step1", "step1_60fps", "step4", "step5", "vk_wsi", "vk_wsi_sync",
                             "aa_async", "aa_sync", "r33_dx12in_async", "r33_dx12in_sync",
                             "r34_vs_dx12_async", "r34_vs_dx12_sync",
                             "r33_wsi_async", "r33_wsi_sync", "r33_sync_overlap", "r33_foveate_retest"],
                    help="Phases to run (default: all)")
    ap.add_argument("--eval-motion-match", type=int, default=0,
                    help="r37 Step 1: Pass --eval-motion-match <stride> to EVERY arm in r37 phases (0 = off)")
    ap.add_argument("--step2-winner", choices=["gpu_steps_nocatchup", "cpu_steps_nocatchup"],
                    default="gpu_steps_nocatchup",
                    help="r37 Step 2 Clair Obscur candidate arm against shed (default: gpu_steps_nocatchup)")
    ap.add_argument("--r37-long-seconds", type=int, default=90,
                    help="Measured seconds per arm for r37 long phases (r37_step4_pace, r37_step7b_long; trimmed default: 90s)")
    ap.add_argument("--r37-step4-blocks", type=int, default=4,
                    help="Interleaved paired blocks for r37_step4_pace (default: 4)")
    ap.add_argument("--r37-7b-blocks", type=int, default=6,
                    help="Interleaved paired blocks for r37_step7b_long (default: 6)")
    ap.add_argument("--r38-7c-seconds", type=int, default=60,
                    help="Measured seconds per arm for r38_step7c_still (trimmed default: 60s)")
    ap.add_argument("--r38-clip-seconds", type=int, default=20,
                    help="Recording seconds per clip for r38_record_clips (default: 20s)")
    ap.add_argument("--r38-catchup-radius", type=int, default=4,
                    help="Catch-up radius for r38 Step 2 / Step 7a candidate arm (2, 4, or 6; default: 4)")
    ap.add_argument("--r38-catchup-time-scale", action=argparse.BooleanOptionalAction, default=False,
                    help="Enable --vk-catchup-time-scale on Step 3A / Step 7a candidate arm (default: False; unscaled r4 won Clair Obscur replay)")
    ap.add_argument("--r38-catchup-scale-max", type=float, default=2.5,
                    help="Upper clamp on catch-up time-scale ratio for r38 Step 2 / Step 7a (default: 2.5)")
    ap.add_argument("--camera-macro", choices=["off", "orbit", "sweep", "var_speed"], default="off",
                    help="Foreground-guarded rotating idle-camera macro during each arm (default: off)")
    ap.add_argument("--camera-macro-dx", type=int, default=6,
                    help="Relative horizontal mouse pixels per macro tick (default: 6)")
    ap.add_argument("--camera-macro-hz", type=float, default=60.0,
                    help="Camera macro tick rate in Hz (default: 60)")
    ap.add_argument("--camera-macro-sweep-half-s", type=float, default=2.5,
                    help="Half-cycle seconds for --camera-macro sweep (default: 2.5)")
    ap.add_argument("--aa-summary", type=Path, default=None,
                    help="Optional prior same-scene summary.json containing A/A noise floors keyed by (mode, preset)")
    ap.add_argument("--light-load", action="store_true",
                    help="Disable expect_dx12_auto_on heavy-load activation check for auto arms")
    ap.add_argument("--expect-auto-off", action="store_true",
                    help="Require vk_dx12_auto_off > 0 on auto arms (load-removal validation)")
    ap.add_argument("--blocks", type=int, default=6,
                    help="Number of interleaved paired blocks for standard phases (default: 6)")
    ap.add_argument("--long-blocks", type=int, default=4,
                    help="Number of interleaved paired blocks for r35_7b_auto_long (default: 4)")
    ap.add_argument("--long-arm-seconds", type=int, default=150,
                    help="Measured seconds per arm for r35_7b_auto_long (default: 150s, covers >=2 backoff re-probes)")
    ap.add_argument("--seconds", type=int, default=30, help="Measured seconds per arm (minimum 30 per spec)")
    ap.add_argument("--warmup-seconds", type=int, default=3, help="Overlay internal warmup seconds per arm")
    ap.add_argument("--prewarm-seconds", type=int, default=15, help="Initial SoC thermal soak before first arm")
    ap.add_argument("--vk-dx12-input-arm", choices=["on", "auto"], default="on",
                    help="Mode for Step 4 Vulkan+DX12-Input arm (default: on)")
    ap.add_argument("--dx12-readback", choices=["copy", "direct"], default="copy",
                    help="Readback path for Step 4 DX12 compute producer (default: copy)")
    ap.add_argument("--include-direct", action="store_true",
                    help="Also include a DirectCpuVisible arm alongside CopyReadback in Step 4")
    ap.add_argument("--step5-preset", default="2x_320_384",
                    help="Preset for Step 5 Clair Obscur Vulkan Sync Overlap check (default: 2x_320_384)")
    ap.add_argument("--out-dir", type=Path, default=ROOT / "results" / "probes" / "r32_live_ac")
    ap.add_argument("--presentmon", action=argparse.BooleanOptionalAction, default=True,
                    help="Attach PresentMon display confirmation to each overlay arm (default: on if installed)")
    ap.add_argument("--trace-lifecycle", action="store_true",
                    help="Enable --trace-lifecycle per-stage critical-path breakdown on each arm")
    ap.add_argument("--dry-run", action="store_true", help="Print full mirrored schedule and exit without launching")
    args = ap.parse_args()

    plan = build_plan(args)
    git_info = get_git_commit_info()
    cam_cfg = cm.CameraMacroConfig(
        mode=args.camera_macro,
        dx=args.camera_macro_dx,
        hz=args.camera_macro_hz,
        sweep_half_s=args.camera_macro_sweep_half_s,
    )
    def _phase_arm_seconds(pid: str) -> int:
        if pid == "r35_7b_auto_long_640":
            return args.long_arm_seconds
        if pid in ("r37_step4_pace_640", "r37_step7b_long_640"):
            return args.r37_long_seconds
        if pid == "r38_step7c_still_640":
            return args.r38_7c_seconds
        if pid == "r38_record_clips_640":
            return args.r38_clip_seconds
        return args.seconds

    def _arm_camera_cfg(pid: str, grp: str) -> cm.CameraMacroConfig:
        if pid == "r38_record_clips_640":
            m = "var_speed" if "var_speed" in grp else ("sweep" if "sweep" in grp else "orbit")
            return cm.CameraMacroConfig(mode=m, dx=args.camera_macro_dx, hz=args.camera_macro_hz,
                                        sweep_half_s=args.camera_macro_sweep_half_s)
        if args.camera_macro != "off":
            return cam_cfg
        if pid in ("r38_step2_orbit_640", "r38_step3a_inline_640", "r38_step4_draws_orbit_640", "r38_step7b_orbit_640", "r38_dx12_orbit_640", "r38_dx12_n1_orbit_640", "r41_shadow_640", "r41_late_apex_640", "r41_late_apex_fov512", "r42_step1_uni_640", "r42_step1_fov_512", "r42_step4_uni_640", "r42_step4_fov_512", "r42_step5a_pure_vk", "r43_step2a_shadow", "r43_step2b_sweep_uni", "r43_step2b_sweep_fov", "r43_step2c_marker", "r43_step4_uni", "r43_step4_fov"):
            return cm.CameraMacroConfig(mode="orbit", dx=args.camera_macro_dx, hz=args.camera_macro_hz,
                                        sweep_half_s=args.camera_macro_sweep_half_s)
        if pid in ("r38_step2_var_640", "r38_step7a_motion_640", "r38_dx12_motion_640", "r38_dx12_n1_motion_640", "r41_late_apex_mme640", "r41_late_apex_mme_fov512", "r42_step5b_dx12_8x8"):
            return cm.CameraMacroConfig(mode="var_speed", dx=args.camera_macro_dx, hz=args.camera_macro_hz,
                                        sweep_half_s=args.camera_macro_sweep_half_s)
        return cam_cfg

    if args.dry_run:
        total_arms = sum(len(arms) for _, _, arms in plan)
        est_s = args.prewarm_seconds
        for pid, _, arms in plan:
            arm_s = _phase_arm_seconds(pid)
            est_s += len(arms) * (arm_s + args.warmup_seconds + 3)
        est_min = est_s / 60.0
        cam_note = f" | camera_macro={cam_cfg.mode}(dx={cam_cfg.dx},hz={cam_cfg.hz:.0f})" if cam_cfg.active() else ""
        print(f"=== DRY RUN: {len(plan)} phases, {total_arms} arms, ~{est_min:.1f} min | commit={git_info['short']} dirty={git_info['dirty']}{cam_note} ===")
        for pid, desc, sched in plan:
            arm_s = _phase_arm_seconds(pid)
            print(f"\n[{pid}] ({arm_s}s/arm) {desc}")
            for tag, grp, mode, pres, preset, extra, exp_fov, blk in sched:
                print(f"  - b{blk} {tag:<22} | {mode:5s} {pres:6s} {preset:<10s} {' '.join(extra)}")
        return 0

    k32 = ct.windll.kernel32
    k32.SetThreadExecutionState(0x80000003)  # ES_CONTINUOUS | ES_SYSTEM_REQUIRED | ES_DISPLAY_REQUIRED

    ac, pct = check_ac_power()
    print(f"=== HexEn vk-r32-hardening Live AC Suite | AC={ac} Battery={pct}% ===", flush=True)
    if ac != 1:
        print("WARNING: System is NOT on AC power! Results will be battery-throttled.", flush=True)

    overlay_exe = ruo.EXE_PATH
    if not overlay_exe.is_file():
        overlay_exe = ruo.build_overlay()
    env = fc.sdk_htp_environment(fc.resolve_runtime_sdk()[0])

    use_pm = bool(args.presentmon and dc.presentmon_available())
    print(f"PresentMon display confirmation: {'ACTIVE' if use_pm else 'OFF/UNAVAILABLE'}", flush=True)
    args.out_dir.mkdir(parents=True, exist_ok=True)
    sampler = TelemetrySampler(interval_s=0.5, native_exe=overlay_exe)
    sampler.start()
    sampler.wait_for_first_sample(timeout_s=6.0)

    all_arms: list[dict] = []
    all_summaries: dict[str, dict[str, dict]] = {}
    aa_noise_by_key: dict[tuple[str, str], dict] = {}
    if args.aa_summary and args.aa_summary.is_file():
        aa_noise_by_key.update(load_aa_noise_map(args.aa_summary))
    try:
        need_primary = any(not pid.startswith("step1c_60fps") for pid, _, _ in plan)
        primary_hwnd = 0
        primary_title = ""
        if need_primary:
            primary_hwnd, pid_p, pw, ph, primary_title = find_game_window(args.title)
            print(f"Primary game: {primary_title!r} (HWND={primary_hwnd}, PID={pid_p}, {pw}x{ph})", flush=True)
            try:
                ct.windll.user32.SwitchToThisWindow(wt.HWND(primary_hwnd), True)
                time.sleep(0.8)
            except Exception:
                pass
            if args.prewarm_seconds > 0:
                print(f"Pre-warming SoC for {args.prewarm_seconds}s on {primary_title!r}...", flush=True)
                run_arm(
                    overlay_exe, env, sampler, args.out_dir, primary_hwnd,
                    "prewarm", "prewarm", "async", "dx12", "1x_640",
                    ["--no-framewarp", "--no-thermal-relative-caps"],
                    args.prewarm_seconds, 2, False,
                )

        hot60_hwnd = 0
        if any(pid.startswith("step1c_60fps") for pid, _, _ in plan):
            hot60_title = args.hot_60fps_title or args.title
            hot60_hwnd, pid6, w6, h6, t6 = find_game_window(hot60_title)
            print(f"60 FPS Hot game: {t6!r} (HWND={hot60_hwnd}, PID={pid6}, {w6}x{h6})", flush=True)

        for pid, desc, sched in plan:
            beep(880, 140)
            print(f"\n=== [{pid}] {desc} ===", flush=True)
            hwnd = hot60_hwnd if pid.startswith("step1c_60fps") else primary_hwnd
            try:
                ct.windll.user32.SwitchToThisWindow(wt.HWND(hwnd), True)
                time.sleep(0.5)
            except Exception:
                pass
            phase_rows: list[dict] = []
            phase_arm_s = _phase_arm_seconds(pid)
            if pid == "r38_record_clips_640":
                (args.out_dir / "clips").mkdir(parents=True, exist_ok=True)
            for tag, grp, mode, pres, preset, extra, exp_fov, blk in sched:
                arm_cam = _arm_camera_cfg(pid, grp)
                row = run_arm(
                    overlay_exe, env, sampler, args.out_dir, hwnd,
                    tag, grp, mode, pres, preset, extra,
                    phase_arm_s, args.warmup_seconds, exp_fov,
                    block_idx=blk, use_presentmon=use_pm, trace_lifecycle=args.trace_lifecycle,
                    expect_heavy_load=(not args.light_load and pid != "r38_step6_light_640"),
                    expect_auto_off=args.expect_auto_off,
                    allow_zero_fills=(pid in ("r37_step5_framewarp_640", "r38_step6_fw_640")),
                    camera_macro_cfg=arm_cam,
                )
                row["phase"] = pid
                row["git_commit"] = git_info["commit"]
                phase_rows.append(row)
                all_arms.append(row)
            if pid == "r38_record_clips_640":
                replay_exe = ROOT / "results" / "tests" / "motion_replay" / "motion_replay.exe"
                replay_src = ROOT / "tests" / "motion_replay.cpp"
                if (not replay_exe.is_file()) or (replay_src.stat().st_mtime > replay_exe.stat().st_mtime):
                    replay_exe.parent.mkdir(parents=True, exist_ok=True)
                    subprocess.run([
                        str(ruo.COMPILER), "-std=c++17", "-O3", "-ffp-contract=off", "-static",
                        "-march=armv8.6-a+fp16+dotprod+i8mm", "-Inative",
                        "tests/motion_replay.cpp", "-o", str(replay_exe),
                    ], cwd=ROOT, check=True, timeout=120)
                clip_dir = args.out_dir / "clips"
                for cname in ("orbit.hxmclip", "sweep.hxmclip", "var_speed.hxmclip"):
                    cp = clip_dir / cname
                    if cp.is_file():
                        jout = clip_dir / f"replay_{cp.stem}.json"
                        print(f"\n  === Offline Motion Replay [{cname}] ===", flush=True)
                        subprocess.run([str(replay_exe), "--clip", str(cp), "--json-out", str(jout)], cwd=ROOT, check=False)
            all_summaries[pid] = print_phase_summary(pid, desc, phase_rows)
            by_grp: dict[str, list[dict]] = {}
            for pr in phase_rows:
                by_grp.setdefault(pr["group"], []).append(pr)
            gnames = list(by_grp.keys())
            if len(gnames) >= 2:
                base_g = gnames[0]
                pmode = phase_rows[0]["mode"]
                ppreset = phase_rows[0]["preset"]
                if pid.startswith("r33_aa_") or pid.startswith("r34_aa_"):
                    aa = bs.summarize_aa_noise(by_grp[base_g], by_grp[gnames[1]])
                    rec = bs.recommended_blocks_from_aa(aa, mode=pmode, min_blocks=args.blocks)
                    all_summaries[pid]["_aa_noise"] = aa
                    all_summaries[pid]["_aa_key"] = [pmode, ppreset]
                    all_summaries[pid]["_aa_block_sizing"] = rec
                    aa_noise_by_key[(pmode, ppreset)] = aa
                    print(f"\n  A/A Variance & Block Sizing [{pid} | {pmode}/{ppreset}]:", flush=True)
                    for mk in bs.PRIMARY_METRICS.get(pmode, ()):
                        if mk in aa and aa[mk]["n_pairs"] > 0:
                            rn = rec.get(mk, {}).get("recommended_blocks", "n/a")
                            lim = aa[mk].get("allowed_loss")
                            lim_s = f"{lim:.2f}" if lim is not None else "n/a"
                            print(f"    {mk:<28}: sd={aa[mk]['diff_sd']:.2f} CI=[{aa[mk]['ci95_low']:+.2f}, {aa[mk]['ci95_high']:+.2f}] limit={lim_s} rec_blocks={rn}", flush=True)
                else:
                    matched_aa = resolve_aa_noise(aa_noise_by_key, pmode, ppreset)
                    comps = {}
                    for cand_g in gnames[1:]:
                        # Auto-require full 3-metric picture gate whenever either arm enabled motion scoring.
                        has_mme = any(
                            (r.get("mme_bad_pct") is not None) or (r.get("mme_bad_moving_pct") is not None)
                            for r in (by_grp[base_g] + by_grp[cand_g])
                        )
                        c = bs.paired_comparison(
                            by_grp[base_g], by_grp[cand_g],
                            mode=pmode, aa_noise=matched_aa,
                            require_picture=has_mme,
                            min_blocks=max(bs.PROMOTION_MIN_BLOCKS, int(args.blocks)),
                        )
                        c["aa_key"] = [pmode, ppreset]
                        comps[f"{cand_g}_vs_{base_g}"] = c
                        print("\n" + bs.format_comparison_table(base_g, cand_g, c), flush=True)
                    all_summaries[pid]["_paired"] = comps

            # Flush incremental summary after every phase so long unattended runs never lose completed phases.
            (args.out_dir / "summary.json").write_text(json.dumps({
                "git_commit": git_info["commit"],
                "git_short": git_info["short"],
                "git_dirty": git_info["dirty"],
                "ac_line": ac,
                "battery_pct": pct,
                "seconds_per_arm": args.seconds,
                "long_arm_seconds": args.long_arm_seconds,
                "warmup_seconds": args.warmup_seconds,
                "arms": all_arms,
                "summaries": all_summaries,
                "verdicts": evaluate_verdicts(all_summaries),
            }, indent=2), encoding="utf-8")

    finally:
        sampler.stop()
        k32.SetThreadExecutionState(0x80000000)

    verdicts = evaluate_verdicts(all_summaries)
    print("\n=== AUTOMATIC VERDICTS ===", flush=True)
    for v in verdicts:
        print(" ", v, flush=True)

    out = {
        "git_commit": git_info["commit"],
        "git_short": git_info["short"],
        "git_dirty": git_info["dirty"],
        "ac_line": ac,
        "battery_pct": pct,
        "seconds_per_arm": args.seconds,
        "long_arm_seconds": args.long_arm_seconds,
        "warmup_seconds": args.warmup_seconds,
        "arms": all_arms,
        "summaries": all_summaries,
        "verdicts": verdicts,
    }
    out_path = args.out_dir / "summary.json"
    out_path.write_text(json.dumps(out, indent=2), encoding="utf-8")
    print(f"\nSaved full results to {out_path}", flush=True)
    beep_done()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
