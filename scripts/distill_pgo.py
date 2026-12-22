"""Profile-guided QNN optimization: transform registry, liveness/profile join, observation store & CV ranker.

Integrates existing HexEn infrastructure (`distill.py`, `tune_npu_strips.py`, `v81_trace.py`,
`dragonfly_v81.py`, `dragonfly_study.py`) without altering installed `models/` bundles or Auto defaults.
"""
from __future__ import annotations

from copy import deepcopy
from dataclasses import asdict, dataclass
from datetime import datetime, timezone
import hashlib
import json
import math
from pathlib import Path
import random
from statistics import median
from typing import Any

import numpy as np

from scripts import distill as _distill
from scripts import dragonfly_v81 as df
from scripts import tune_npu_strips as q

ROOT = q.ROOT
SCHEMA_VERSION = 1
MANIFEST_SCHEMA = "hexen.qnn_plan_manifest.v1"

# Strict decision-time separation prevents postcompile leakage into Stage-1 precompile ranking.
PRECOMPILE_FEATURE_KEYS = (
    "nodes",
    "h_px",
    "w_px",
    "opt_level",
    "usable_vtcm_mib",
    "hvx_workers",
    "live_peak_mib",
    "pool_mib",
    "static_mib",
    "traffic_mib",
    "layout_mib",
    "hmx_gmac",
    "hvx_gops",
    "aligned_hmx_share",
    "risk_ops",
    "weight_reuse",
    "arithmetic_intensity",
    "ir_peak_colive_mib",
    "ir_arena_mib",
    "ir_double_buffer_mib",
    "ir_over_vtcm_mib",
    "ir_over_vtcm_op_fraction",
    "ir_fragmentation_pct",
    "ir_skip_total_mib",
    "ir_inplace_count",
    "rank5_transposes",
    "udma_stride_overflows",
    "duplicate_converts",
    "mean_strip_wave_eff",
    "dragonfly_composite_score",
    "predicted_ms",
    "critical_path_ms",
    "stage_count",
    "registered_ion_mib",
)

POSTCOMPILE_FEATURE_KEYS = (
    "compiled_spill_bytes",
    "binary_bytes",
    "compile_s",
    "profile_work_cycles",
    "profile_hvx_only_pct",
    "profile_qk_layout_tax_pct",
    "profile_l2norm_path_pct",
)


@dataclass(frozen=True)
class TransformSpec:
    """Declarative specification for one legal or historically rejected QNN rewrite."""

    name: str
    params_schema: dict[str, str]
    preconditions: tuple[str, ...]
    affected_blocks: tuple[str, ...]
    expected_savings: str
    possible_regressions: str
    bottlenecks: tuple[str, ...]
    inverse: dict[str, Any]
    historical_status: str = "active"  # active | historically_rejected | forbidden
    historical_note: str = ""
    plan_template: dict[str, Any] | None = None


TRANSFORMS: dict[str, TransformSpec] = {
    "kt_crd": TransformSpec(
        name="kt_crd",
        params_schema={},
        preconditions=(
            "MatMul(transpose_in1=True) fed by rank-4 Reshape-Transpose([0,2,1,3])-Reshape [1,W,64,32]",
            "No rank-5 Transpose introduced; output tensor encoding preserved",
        ),
        affected_blocks=("b00..b30", "b00..b70"),
        expected_savings="Replace rank-4/transpose K pack + transpose_in1=True MatMul with SpaceToDepth(CRD,8x8)",
        possible_regressions="Extra Slice/Reshape nodes on C>32 heads if compiler fails to fold",
        bottlenecks=("qk_layout_tax", "hvx_only"),
        inverse={},
        plan_template={"transforms": ["kt_crd"]},
    ),
    "s2d_qv_d2s": TransformSpec(
        name="s2d_qv_d2s",
        params_schema={},
        preconditions=("Single-head or per-head [1,8*nh,8*nw,32] Q/V window pack & unpack",),
        affected_blocks=("b00..b30", "b00..b70"),
        expected_savings="Replace Reshape+Transpose([0,2,1,3])+Reshape with native SpaceToDepth/DepthToSpace(DCR,8x8)",
        possible_regressions="May alter VTCM lifetime slightly if HTP unpacks Crouton eagerly",
        bottlenecks=("hvx_only", "qk_layout_tax"),
        inverse={},
        plan_template={"transforms": ["s2d_qv_d2s"]},
    ),
    "split_heads": TransformSpec(
        name="split_heads",
        params_schema={},
        preconditions=("Contiguous equal-encoding axis-3 StridedSlice head fans from one producer",),
        affected_blocks=("C>=64 Swin",),
        expected_savings="Collapse 2..32 head StridedSlice nodes into single QNN Split(axis=3)",
        possible_regressions="Minimal node-reduction risk; keep below O=3 node cliff",
        bottlenecks=("hvx_only", "node_count"),
        inverse={},
        plan_template={"transforms": ["split_heads"]},
    ),
    "vit_kt_fused": TransformSpec(
        name="vit_kt_fused",
        params_schema={},
        preconditions=("Global C=1024 ViT blocks with post-reshape L2Norm -> Transpose",),
        affected_blocks=("ViT C=1024",),
        expected_savings="Hoist L2Norm(axis=3) before rank-4 Transpose([0,2,3,1])",
        possible_regressions="No-op if stock bundle already uses fused layout",
        bottlenecks=("qk_layout_tax", "l2norm_occupancy"),
        inverse={},
        plan_template={"transforms": ["vit_kt_fused"]},
    ),
    "wave_strips": TransformSpec(
        name="wave_strips",
        params_schema={},
        preconditions=("b00 and outer decoder b30/b70 with <=384 windows per strip",),
        affected_blocks=("b00", "b30", "b70"),
        expected_savings="Balance strip window-batch counts across 8 HVX threads",
        possible_regressions="Finer strips add Concat/Slice overhead if baseline already wave-balanced",
        bottlenecks=("l2norm_occupancy", "hvx_only"),
        inverse={},
        plan_template={"transforms": ["wave_strips"]},
    ),
    "ffn_col": TransformSpec(
        name="ffn_col",
        params_schema={},
        preconditions=("Preset B pointwise C32 FFN with width/2 divisible by 32",),
        affected_blocks=("b00", "b30"),
        expected_savings="Split FFN along W so 128-ch U16 row stride fits <=65,535B 16-bit 2D-UDMA limit",
        possible_regressions="Adds horizontal Concat/Slice boundary nodes",
        bottlenecks=("udma_stride", "vtcm_spill", "ffn_spill"),
        inverse={},
        plan_template={"transforms": ["ffn_col"]},
    ),
    "conv_hoist": TransformSpec(
        name="conv_hoist",
        params_schema={},
        preconditions=("Pointwise Preset B FFN supporting early_skip and share_convert",),
        affected_blocks=("b00", "b30"),
        expected_savings="Shorten skip Convert lifetimes and share input conversions",
        possible_regressions="Can modestly change co-live register pressure",
        bottlenecks=("long_skip", "vtcm_spill"),
        inverse={},
        plan_template={"transforms": ["conv_hoist"]},
    ),
    "ffn_both24": TransformSpec(
        name="ffn_both24",
        params_schema={},
        preconditions=("Pointwise C32 FFN on b00 and decoder b30, height multiple of 24/8",),
        affected_blocks=("b00", "b30"),
        expected_savings="Tile 128-ch FFN expansion into 24-row bands to bound VTCM working set",
        possible_regressions="More Slice/Concat ops when baseline already spills cheaply under DLBC",
        bottlenecks=("vtcm_spill", "ffn_spill"),
        inverse={},
        plan_template={"transforms": ["ffn_both24"]},
    ),
    "ffn_tiles_dec24": TransformSpec(
        name="ffn_tiles_dec24",
        params_schema={"rows": "8|16|24|32"},
        preconditions=("b30 unmerged decoder C32 FFN",),
        affected_blocks=("b30",),
        expected_savings="Band decoder 32->128->32 FFN with resize merge",
        possible_regressions="Slightly higher op dispatch count",
        bottlenecks=("vtcm_spill", "ffn_spill"),
        inverse={},
        plan_template={"ffn": {"tiles": {"b30": 24}, "merge": True}},
    ),
    "win_in": TransformSpec(
        name="win_in",
        params_schema={},
        preconditions=("Internal U16 unpadded Swin block without _q0pad",),
        affected_blocks=("Preset A interior C64/C128",),
        expected_savings="Share window pack before Q/K/V 1x1 projections",
        possible_regressions="Can increase VTCM spill or break shifted padding if misapplied",
        bottlenecks=("qk_layout_tax", "hvx_only"),
        inverse={},
        plan_template={"transforms": ["win_in"]},
    ),
    "win_out": TransformSpec(
        name="win_out",
        params_schema={},
        preconditions=("Internal U16 Swin block with uniform head crops before _hcat",),
        affected_blocks=("Preset A interior C64/C128",),
        expected_savings="Fuse head unpack after concatenation",
        possible_regressions="Check spill against stock control",
        bottlenecks=("hvx_only",),
        inverse={},
        plan_template={"transforms": ["win_out"]},
    ),
    "windows_field": TransformSpec(
        name="windows_field",
        params_schema={"block": "b00|b30|b70"},
        preconditions=("Shared zero-bias C32 QKV Conv2d projections feeding L2Norm",),
        affected_blocks=("b00",),
        expected_savings="Share full-field window permutation before QKV",
        possible_regressions="Can regress P95 if large field spills or hits shifted edge diff",
        bottlenecks=("qk_layout_tax",),
        inverse={},
        plan_template={"windows": {"b00": "field"}},
    ),
    "norm_fold64": TransformSpec(
        name="norm_fold64",
        params_schema={"block": "b00|b30|b70"},
        preconditions=("Unexposed C32 L2Norm consumer with width divisible into 64-vec rows",),
        affected_blocks=("b00", "b30", "b70"),
        expected_savings="Align L2Norm working width for 8 HVX workers",
        possible_regressions="Extra trivial Reshape ops",
        bottlenecks=("l2norm_occupancy",),
        inverse={},
        plan_template={"norm": {"b00": "fold64"}},
    ),
    "partition_a640_o3edges": TransformSpec(
        name="partition_a640_o3edges",
        params_schema={"layout": "tune_light_4600_o3edges|tune_sides_4600_o3edges"},
        preconditions=("Partitioned Preset A 640x360 stages <=2500 boundary nodes at O=3 + core part3 at O=2",),
        affected_blocks=("part0..part6",),
        expected_savings="Zero VTCM spill (0.00 MiB) and ~78.7 ms vs ~122 ms monolith",
        possible_regressions="Inter-stage ION handoff latency if boundaries multiply unnecessarily",
        bottlenecks=("a640_boundary", "vtcm_spill"),
        inverse={},
        plan_template={"partition": "tune_light_4600_o3edges"},
    ),
    "kt_notrans5d": TransformSpec(
        name="kt_notrans5d",
        params_schema={},
        preconditions=("Requires changed_premise overriding historical rank-5 V81 HVX regression",),
        affected_blocks=("all attention",),
        expected_savings="Zero-node K transpose folding (historical attempt)",
        possible_regressions="-66% HVX gather fallback regression on V81",
        bottlenecks=("qk_layout_tax",),
        inverse={},
        historical_status="historically_rejected",
        historical_note="Rank-5 Transpose triggers scalar/gather HVX fallback on Hexagon V81.",
        plan_template={"transforms": ["kt_notrans5d"]},
    ),
    "c128_joint_pack": TransformSpec(
        name="c128_joint_pack",
        params_schema={},
        preconditions=("Requires changed_premise overriding historical C128/shifted parity/latency loss",),
        affected_blocks=("decoder shifted",),
        expected_savings="Joint encoder+decoder window packing",
        possible_regressions="Broke U16 exactness on shifted edges and slowed B512/B640/A512",
        bottlenecks=("qk_layout_tax",),
        inverse={},
        historical_status="historically_rejected",
        historical_note="Joint field/strip packing failed U16 exactness on shifted decoder blocks and regressed latency.",
        plan_template={"windows": {"b00": "field", "b30": "field"}},
    ),
    "a640_monolith_o3": TransformSpec(
        name="a640_monolith_o3",
        params_schema={},
        preconditions=("PROHIBITED on Hexagon V81: monolithic A640 must never compile with O=3",),
        affected_blocks=("g_640 monolith",),
        expected_savings="None",
        possible_regressions="V81 HTP O=3 VTCM sequencer compile cliff (>8000 nodes)",
        bottlenecks=(),
        inverse={},
        historical_status="forbidden",
        historical_note="Monolithic A640 at O=3 is permanently forbidden by deployment safety policy.",
        plan_template=None,
    ),
}


def sha256_obj(value: Any) -> str:
    return hashlib.sha256(json.dumps(value, sort_keys=True, separators=(",", ":"), allow_nan=False).encode()).hexdigest()


def canonical_plan(plan: dict | None, info: dict | None = None) -> dict[str, Any]:
    """Normalize a QNN graph plan deterministically and prune identity no-ops."""
    if not plan:
        return {}
    out: dict[str, Any] = {}
    strips = (info or {}).get("strips", {})
    for k in sorted(plan):
        v = plan[k]
        if v is None or v == {} or v == [] or v == "":
            continue
        if k in strips and q.partition(sum(strips[k]), v) == strips[k]:
            continue
        if k == "transforms":
            toks = [str(t) for t in v if str(t)]
            if toks:
                prio = {"wave_strips": 0, "ffn_col": 1, "conv_hoist": 2, "ffn_both24": 3, "split_heads": 4, "kt_crd": 5, "s2d_qv_d2s": 6}
                if len(toks) > 1:
                    toks = sorted(dict.fromkeys(toks), key=lambda t: (prio.get(t, 50), t))
                out["transforms"] = toks
        else:
            out[k] = deepcopy(v)
    return out


def plan_tokens(plan: dict[str, Any]) -> list[str]:
    """Extract logical transform names referenced by a plan for precondition/rejection audits."""
    tokens: list[str] = []
    if not plan:
        return tokens
    for tok in plan.get("transforms", []):
        tokens.append(str(tok))
    win = plan.get("windows") or {}
    if len(win) > 1:
        tokens.append("c128_joint_pack")
    elif win.get("b00") == "field":
        tokens.append("windows_field")
    elif win:
        tokens.extend(f"windows_{k}_{v}" for k, v in sorted(win.items()))
    for block in ("b00", "b30", "b70"):
        if block in plan:
            tokens.append("strip_rows")
    if "ffn" in plan:
        tokens.append("ffn_band")
    if "norm" in plan:
        tokens.append("norm_rewrite")
    if "partition" in plan:
        tokens.append(str(plan["partition"]))
    return tokens


def validate_plan_preconditions(
    plan: dict[str, Any],
    *,
    target: str,
    opt_level: int = 3,
    changed_premise: str = "",
) -> None:
    """Enforce V81 safety limits and historical-rejection guardrails before any compile."""
    if target == "a640" and opt_level >= 3 and not plan.get("partition"):
        raise ValueError("Forbidden: monolithic A640 with O=3 is prohibited; use partitioned edges + O=2 core")
    for tok in plan_tokens(plan):
        spec = TRANSFORMS.get(tok)
        if spec is None:
            continue
        if spec.historical_status == "forbidden":
            raise ValueError(f"Transform {tok} is permanently forbidden: {spec.historical_note}")
        if spec.historical_status == "historically_rejected" and not changed_premise.strip():
            raise ValueError(
                f"Transform {tok} is historically_rejected ({spec.historical_note}). "
                "Supply a non-empty changed_premise to retry."
            )
    if plan.get("changed_premise") and not str(plan["changed_premise"]).strip():
        raise ValueError("Empty changed_premise")


def plan_to_manifest(
    plan: dict[str, Any],
    target: str,
    *,
    reason: str = "",
    bottleneck: str = "",
    source_sha256: str = "",
    changed_premise: str = "",
    analyzer: str = "python_pgo",
    target_arch: str = "v81",
) -> dict[str, Any]:
    """Emit a deterministic replayable plan manifest compatible with optional Mojo/MAX analysis."""
    clean = canonical_plan(plan)
    spec_list = []
    for tok in plan_tokens(clean):
        tspec = TRANSFORMS.get(tok)
        spec_list.append(
            asdict(tspec)
            if tspec is not None
            else {"name": tok, "historical_status": "active", "affected_blocks": []}
        )
    manifest = {
        "schema": MANIFEST_SCHEMA,
        "schema_version": SCHEMA_VERSION,
        "target": target,
        "target_arch": target_arch,
        "analyzer": analyzer,
        "plan": clean,
        "plan_id": sha256_obj({"target": target, "plan": clean}),
        "transforms": spec_list,
        "reason": reason,
        "bottleneck": bottleneck,
        "source_sha256": source_sha256,
        "changed_premise": changed_premise,
    }
    return manifest


def manifest_to_plan(manifest: dict[str, Any], *, target: str | None = None, opt_level: int = 3) -> tuple[dict[str, Any], dict[str, Any]]:
    """Validate and unpack a replayable plan manifest (from Python PGO or offline Mojo/MAX analyzer)."""
    if manifest.get("schema") != MANIFEST_SCHEMA or manifest.get("schema_version") != SCHEMA_VERSION:
        raise ValueError("Unsupported plan manifest schema")
    t_name = str(manifest.get("target") or "")
    if target is not None and t_name and t_name != target:
        raise ValueError(f"Manifest target {t_name} does not match requested {target}")
    eff_target = target or t_name
    plan = canonical_plan(manifest.get("plan") or {})
    premise = str(manifest.get("changed_premise") or "")
    if manifest.get("plan_id") and manifest["plan_id"] != sha256_obj({"target": eff_target, "plan": plan}):
        raise ValueError("Manifest plan_id digest mismatch")
    validate_plan_preconditions(plan, target=eff_target, opt_level=opt_level, changed_premise=premise)
    return plan, {
        "reason": manifest.get("reason", ""),
        "bottleneck": manifest.get("bottleneck", ""),
        "analyzer": manifest.get("analyzer", "unknown"),
        "target_arch": manifest.get("target_arch", "v81"),
        "changed_premise": premise,
    }


def extract_precompile_features(
    nodes: list[dict],
    tensors: list[list[str]],
    target_spec: df.V81TargetSpec | None = None,
    *,
    opt_level: int = 3,
    ion_registered_bytes: int | None = None,
    partition_stages: list[tuple[list[dict], list[list[str]], int]] | None = None,
) -> dict[str, Any]:
    """Compute precompile structural, liveness, alignment, and roofline features before QNN compile."""
    spec = target_spec or df.V81_TARGET
    prof = dict(_distill.PROFILES.get(f"v{spec.arch}", _distill.PROFILES["v81"]))
    prof["vtcm"] = spec.vtcm_bytes
    prof["reserve"] = spec.vtcm_reserve_bytes
    prof["hvx_threads"] = spec.hvx_workers
    est = _distill.estimate(nodes, tensors, prof)
    ir = df.build_tensor_lifetime_ir(nodes, tensors, target=spec)
    sc = df.score_schedule(nodes, tensors, opt_level=opt_level, target=spec)
    dag = df.predict_resource_dag_cost(nodes, tensors, opt_level=opt_level, stages=partition_stages, target=spec)

    in_t = next((t for t in tensors if t[1] == "1"), tensors[0])
    out_t = next((t for t in tensors if t[1] == "2"), tensors[-1])
    in_dims = list(map(int, in_t[7:-1]))
    out_dims = list(map(int, out_t[7:-1]))
    arena = ir["arena"]
    align_128_ok = all(_tensor_bytes_aligned(t, 128) for t in tensors if t[1] in ("1", "2"))
    crouton_2048_ok = True
    output_consumers = sum(1 for n in nodes if any(tensors[tid][1] == "2" for tid in n["outputs"]))
    strips = [len(map_node_inputs) for map_node_inputs in [[n for n in nodes if n["name"].endswith("_sc")]]]
    ffn_band_rows = len([n for n in nodes if "_tile" in n["name"] and n["type"] == "Concat"])
    hmx_total = sum(r["hmx"] for r in est["regions"].values())
    hvx_total = sum(r["hvx"] for r in est["regions"].values())
    aligned_hmx = sum(r["aligned_hmx"] for r in est["regions"].values())

    scalars = {
        "nodes": float(len(nodes)),
        "h_px": float(in_dims[1]) if len(in_dims) == 4 else 0.0,
        "w_px": float(in_dims[2]) if len(in_dims) == 4 else 0.0,
        "opt_level": float(opt_level),
        "usable_vtcm_mib": spec.usable_vtcm_bytes / (1024 * 1024),
        "hvx_workers": float(spec.hvx_workers),
        "live_peak_mib": est["peak"] / (1024 * 1024),
        "pool_mib": est["pool_bytes"] / (1024 * 1024),
        "static_mib": est["static_bytes"] / (1024 * 1024),
        "traffic_mib": est["traffic"] / (1024 * 1024),
        "layout_mib": est["layout"] / (1024 * 1024),
        "hmx_gmac": (hmx_total / 2.0) / 1e9,
        "hvx_gops": hvx_total / 1e9,
        "aligned_hmx_share": (aligned_hmx / hmx_total) if hmx_total > 0 else 1.0,
        "risk_ops": float(est["risk_ops"]),
        "weight_reuse": float(est["weight_reuse"]),
        "arithmetic_intensity": float(est["intensity"]),
        "ir_peak_colive_mib": float(sc["liveness"]["peak_colive_mib"]),
        "ir_arena_mib": float(arena["colored_arena_mib"]),
        "ir_double_buffer_mib": arena["double_buffer_bytes"] / (1024 * 1024),
        "ir_over_vtcm_mib": float(sc["liveness"]["over_vtcm_mib"]),
        "ir_over_vtcm_op_fraction": float(sc["liveness"]["over_vtcm_op_fraction"]),
        "ir_fragmentation_pct": float(arena["fragmentation_pct"]),
        "ir_skip_total_mib": float(ir["skip_total_mib"]),
        "ir_inplace_count": float(ir["inplace_candidate_count"]),
        "rank5_transposes": float(sc["rank5_transposes"]),
        "udma_stride_overflows": float(sc["udma_stride_overflows"]["count"]),
        "duplicate_converts": float(sc["duplicate_converts"]["count"]),
        "mean_strip_wave_eff": float(sc["attention"]["mean_batch_wave_eff"]),
        "dragonfly_composite_score": float(sc["composite_score"]),
        "predicted_ms": float(dag["predicted_ms"]),
        "critical_path_ms": float(dag["critical_path_ms"]),
        "stage_count": float(len(partition_stages) if partition_stages else 1),
        "registered_ion_mib": (
            float(ion_registered_bytes) / (1024 * 1024)
            if ion_registered_bytes is not None
            else (
                (df._tensor_bytes(in_t) + df._tensor_bytes(out_t)) / (1024 * 1024)
                if not partition_stages
                else float(dag.get("inter_stage_ion_mib", 0.0))
            )
        ),
    }

    return {
        "schema_version": SCHEMA_VERSION,
        "target_arch": f"v{spec.arch}",
        "scalars": scalars,
        "geometry": {
            "input_shape": in_dims,
            "output_shape": out_dims,
            "in_bits": int(in_t[2]),
            "out_bits": int(out_t[2]),
            "in_scale": float(in_t[4]),
            "in_zp": int(in_t[5]),
            "out_scale": float(out_t[4]),
            "out_zp": int(out_t[5]),
            "attention_sites": strips[0] if strips else 0,
            "ffn_band_sites": ffn_band_rows,
        },
        "alignment": {"align_128_ok": align_128_ok, "crouton_2048_ok": crouton_2048_ok},
        "stage_boundaries": len(partition_stages) if partition_stages else 1,
        "output_consumers": output_consumers,
        "uncertainty": {
            "compiled_spill_unobserved": True,
            "htp_fusion_unobserved": True,
            "dma_overlap_estimated": True,
            "note": "Export-order liveness and analytical bounds prior to QNN HTP graphFinalize.",
        },
    }


def _tensor_bytes_aligned(t: list[str], align: int) -> bool:
    try:
        return (df._tensor_bytes(t) % align) == 0
    except Exception:
        return False


def validate_trace_payload(timeline: dict[str, Any], report: dict[str, Any] | None = None) -> None:
    """Validate QHAS timeline integrity and reject malformed or contradictory records."""
    if not isinstance(timeline, dict) or "overall" not in timeline or "resource_union_cycles" not in timeline:
        raise ValueError("Malformed QHAS timeline: missing overall or resource_union_cycles")
    overall = timeline["overall"]
    ticks = overall.get("timeline_cycles")
    if not isinstance(ticks, (int, float)) or not math.isfinite(ticks) or ticks <= 0:
        raise ValueError(f"Invalid timeline_cycles: {ticks}")
    occ = timeline["resource_union_cycles"]
    if not isinstance(occ, dict) or not occ:
        raise ValueError("Missing resource_union_cycles spans")
    for k, v in occ.items():
        if not isinstance(v, (int, float)) or not math.isfinite(v) or v < 0:
            raise ValueError(f"Negative or non-finite resource span {k}={v}")
    if abs(sum(occ.values()) - ticks) > max(2.0, ticks * 0.001):
        raise ValueError("Inconsistent timeline union sum vs timeline_cycles")
    if report is not None:
        if report.get("key") and timeline.get("key") and report["key"] != timeline["key"]:
            raise ValueError("Mismatched report/timeline key")
        if report.get("usable") is False:
            raise ValueError("Profile report marked unusable")


def join_profile_evidence(
    compile_info: dict[str, Any] | None = None,
    *,
    trace_folder: Path | None = None,
    bench_rounds: list[dict[str, Any]] | None = None,
) -> dict[str, Any]:
    """Join compile info, QHAS Optrace timeline, and benchmark rounds with unknown/non-additivity guards."""
    postcompile: dict[str, Any] = {
        "compiled_spill_bytes": compile_info.get("spill_bytes") if compile_info else None,
        "binary_bytes": compile_info.get("binary_bytes") if compile_info else None,
        "compile_s": compile_info.get("compile_s") if compile_info else None,
        "profile_work_cycles": None,
        "profile_hvx_only_pct": None,
        "profile_hmx_only_pct": None,
        "profile_hvx_hmx_overlap_pct": None,
        "profile_dma_only_pct": None,
        "profile_idle_pct": None,
        "profile_qk_layout_tax_pct": None,
        "profile_pv_layout_tax_pct": None,
        "profile_l2norm_path_pct": None,
        "profile_l2norm_mean_workers": None,
        "profile_softmax_path_pct": None,
        "profile_matmul_path_pct": None,
    }
    block_breakdown: dict[str, dict[str, Any]] = {}
    confidence = "unknown"
    profile_key = None

    if trace_folder is not None:
        tl_path = trace_folder / "timeline.json"
        rep_path = trace_folder / "report.json"
        if not tl_path.is_file():
            raise ValueError(f"Missing timeline.json in {trace_folder}")
        timeline = json.loads(tl_path.read_bytes())
        report = json.loads(rep_path.read_bytes()) if rep_path.is_file() else None
        validate_trace_payload(timeline, report)
        profile_key = timeline.get("key")
        overall = timeline["overall"]
        ticks = float(overall["timeline_cycles"])
        df_info = timeline.get("dragonfly") or {}
        stalls = df_info.get("stall_breakdown") or {}
        roles = df_info.get("crouton_roles") or {}
        norms = timeline.get("norms") or {}
        source_types = timeline.get("source_types") or []

        def _tax(role_names: tuple[str, ...]) -> float | None:
            if not roles:
                return None
            cyc = sum(
                roles.get(rn, {}).get(im, {}).get("path", 0)
                for rn in role_names
                for im in ("force_crouton", "force_flat", "transpose_2d")
            )
            return 100.0 * cyc / ticks

        def _op_pct(op_name: str) -> float | None:
            row = next((r for r in source_types if r.get("op") == op_name), None)
            if not row:
                return None
            v = row.get("percent_dominant_path_cycles_htp_0")
            return float(v) if v is not None else None

        mean_workers = None
        if norms:
            ws = [float(v["mean_active"]) for v in norms.values() if isinstance(v.get("mean_active"), (int, float))]
            if ws:
                mean_workers = sum(ws) / len(ws)
            for name, stat in norms.items():
                blk = name.split("_")[0]
                slot = block_breakdown.setdefault(blk, {"ops": [], "path_cycles": 0, "mean_workers": [], "confidence": "high"})
                slot["ops"].append(name)
                slot["path_cycles"] += int(stat.get("path") or 0)
                if stat.get("mean_active") is not None:
                    slot["mean_workers"].append(float(stat["mean_active"]))

        if report and isinstance(report.get("block_cycles"), dict):
            for blk, cyc in report["block_cycles"].items():
                slot = block_breakdown.setdefault(blk, {"ops": [], "path_cycles": 0, "mean_workers": [], "confidence": "medium"})
                slot["work_cycles"] = int(cyc)

        for blk, slot in block_breakdown.items():
            if slot["mean_workers"]:
                slot["mean_workers_avg"] = sum(slot["mean_workers"]) / len(slot["mean_workers"])
            del slot["mean_workers"]

        postcompile.update(
            profile_work_cycles=float(report["total_cycles"]) if report and report.get("total_cycles") is not None else float(ticks),
            profile_hvx_only_pct=stalls.get("HVX_only_pct"),
            profile_hmx_only_pct=stalls.get("HMX_only_pct"),
            profile_hvx_hmx_overlap_pct=stalls.get("HVX_HMX_overlap_pct"),
            profile_dma_only_pct=stalls.get("DMA_only_pct"),
            profile_idle_pct=stalls.get("idle_pct"),
            profile_qk_layout_tax_pct=_tax(("k_pack", "qk_matmul")),
            profile_pv_layout_tax_pct=_tax(("v_pack", "pv_matmul")),
            profile_l2norm_path_pct=_op_pct("L2Norm"),
            profile_l2norm_mean_workers=mean_workers,
            profile_softmax_path_pct=_op_pct("Softmax"),
            profile_matmul_path_pct=_op_pct("MatMul"),
        )
        if postcompile["compiled_spill_bytes"] is None and report:
            blob = (report.get("clean") or {}).get("blob") or {}
            if "spillFillBufferSize" in blob:
                postcompile["compiled_spill_bytes"] = int(blob["spillFillBufferSize"])
        confidence = "high" if df_info else "medium"

    bench_summary: dict[str, Any] = {}
    if bench_rounds:
        meds = [r["median_ms"] for r in bench_rounds if isinstance(r.get("median_ms"), (int, float))]
        p95s = [r["p95_ms"] for r in bench_rounds if isinstance(r.get("p95_ms"), (int, float))]
        soc_vals = [r["soc_mj"] for r in bench_rounds if isinstance(r.get("soc_mj"), (int, float)) and r["soc_mj"] > 0]
        npu_vals = [r["npu_mj"] for r in bench_rounds if isinstance(r.get("npu_mj"), (int, float)) and r["npu_mj"] > 0]
        bench_summary = {
            "rounds": len(bench_rounds),
            "median_ms": median(meds) if meds else None,
            "p95_ms": median(p95s) if p95s else None,
            "soc_mj": median(soc_vals) if len(soc_vals) == len(bench_rounds) and soc_vals else None,
            "npu_mj": median(npu_vals) if len(npu_vals) == len(bench_rounds) and npu_vals else None,
        }

    return {
        "schema_version": SCHEMA_VERSION,
        "profile_id": profile_key,
        "confidence": confidence,
        "metrics": postcompile,
        "block_breakdown": block_breakdown,
        "bench": bench_summary,
        "caveats": {
            "scheduled_intervals_not_instruction_throughput": True,
            "spill_allocation_not_dram_bytes_transferred": True,
            "independent_cut_timings_non_additive": True,
            "overlapping_counters_non_additive": True,
        },
    }


def _match_optrace_dir(profile_root: Path | None, target: str, preset: str | None = None) -> Path | None:
    """Locate the most recent matching usable Optrace folder for (target, preset)."""
    if not profile_root or not profile_root.is_dir():
        return None
    eff_preset = preset or (f"preset-{target[0]}" if target and target[0] in ("a", "b") else None)
    eff_graph = f"g_{target[1:]}" if target and target[1:].isdigit() else None
    candidates = []
    for tl in sorted(profile_root.rglob("timeline.json")):
        folder = tl.parent
        rep_p = folder / "report.json"
        if not rep_p.is_file():
            continue
        try:
            rep = json.loads(rep_p.read_bytes())
            tl_obj = json.loads(tl.read_bytes())
        except (OSError, ValueError):
            continue
        sess = (rep.get("identity") or {}).get("session") or {}
        if eff_preset and sess.get("preset") != eff_preset:
            continue
        if eff_graph and (rep.get("clean") or {}).get("name") != eff_graph:
            continue
        blob = (rep.get("clean") or {}).get("blob") or {}
        if not rep.get("usable") or not rep.get("trace"):
            continue
        # Prefer O=3 traces on all targets except A640 (which requires O=2 for monolith)
        want_opt = 2 if target == "a640" else 3
        score = (
            1 if blob.get("optimizationLevel") == want_opt else 0,
            1 if tl_obj.get("dragonfly") else 0,
            folder.stat().st_mtime,
        )
        candidates.append((score, folder))
    return max(candidates, key=lambda x: x[0])[1] if candidates else None


class ObservationStore:
    """Versioned append-friendly observation store with distinct artifact, profile & cohort IDs."""

    def __init__(self, root: Path):
        self.root = Path(root)
        self.root.mkdir(parents=True, exist_ok=True)
        self.log_path = self.root / "observations.jsonl"
        self.index_path = self.root / "index.json"
        self._records: dict[str, dict[str, Any]] = {}
        self._load()

    def _load(self) -> None:
        if not self.log_path.is_file():
            return
        for line in self.log_path.read_text(encoding="utf-8").splitlines():
            line = line.strip()
            if not line:
                continue
            try:
                rec = json.loads(line)
            except ValueError:
                continue
            if rec.get("schema_version") == SCHEMA_VERSION and rec.get("observation_id"):
                self._records[rec["observation_id"]] = rec

    def _flush_index(self) -> None:
        summary = {
            "schema_version": SCHEMA_VERSION,
            "updated_utc": datetime.now(timezone.utc).isoformat(),
            "count": len(self._records),
            "targets": sorted({r.get("target", "") for r in self._records.values() if r.get("target")}),
            "provenances": sorted({r.get("provenance", "") for r in self._records.values() if r.get("provenance")}),
        }
        tmp = self.index_path.with_suffix(".tmp")
        tmp.write_text(json.dumps(summary, indent=2, allow_nan=False) + "\n", encoding="utf-8")
        tmp.replace(self.index_path)

    def append(self, obs: dict[str, Any]) -> dict[str, Any]:
        rec = dict(obs)
        rec.setdefault("schema_version", SCHEMA_VERSION)
        rec.setdefault("recorded_utc", datetime.now(timezone.utc).isoformat())
        if "observation_id" not in rec:
            rec["observation_id"] = sha256_obj({
                "plan_id": rec.get("plan_id"),
                "artifact_id": rec.get("artifact_id"),
                "profile_id": rec.get("profile_id"),
                "cohort_id": rec.get("cohort_id"),
                "target": rec.get("target"),
                "provenance": rec.get("provenance"),
            })
        existing = self._records.get(rec["observation_id"])
        if existing == rec:
            return rec
        self._records[rec["observation_id"]] = rec
        # Rewrite compacted unique jsonl atomically so re-imports never duplicate lines
        tmp = self.log_path.with_suffix(".tmp")
        lines = [json.dumps(v, sort_keys=True, allow_nan=False) for v in self._records.values()]
        tmp.write_text(("\n".join(lines) + "\n") if lines else "", encoding="utf-8")
        tmp.replace(self.log_path)
        self._flush_index()
        return rec

    def records(self, *, target: str | None = None, target_arch: str | None = None) -> list[dict[str, Any]]:
        out = list(self._records.values())
        if target is not None:
            out = [r for r in out if r.get("target") == target]
        if target_arch is not None:
            out = [r for r in out if (r.get("target_arch") or "v81") == target_arch]
        return out

    def import_legacy(
        self,
        *,
        distill_root: Path | None = None,
        profile_root: Path | None = None,
    ) -> dict[str, int]:
        """Import historical `results/distill` and QHAS Optrace records with explicit provenance."""
        imported_distill = 0
        imported_profiles = 0
        if distill_root and distill_root.is_dir():
            for rp in sorted(distill_root.rglob("record.json")):
                if "runs" not in rp.parts:
                    continue
                try:
                    rec = json.loads(rp.read_bytes())
                except (OSError, ValueError):
                    continue
                spec = rec.get("spec") or {}
                if spec.get("backend") != "qnn":
                    continue
                target = str(spec.get("target") or "")
                plan = canonical_plan(spec.get("variant") or {})
                missing = []
                if rec.get("soc_mj") is None:
                    missing.append("soc_mj")
                if rec.get("npu_mj") is None:
                    missing.append("npu_mj")
                if not rec.get("cost"):
                    missing.append("precompile_features")
                obs = {
                    "observation_id": sha256_obj({"legacy_distill": rec.get("key"), "target": target}),
                    "provenance": "legacy_import",
                    "target": target,
                    "target_arch": "v81",
                    "bundle_id": spec.get("source"),
                    "cohort_id": sha256_obj({"cohort": spec.get("cohort"), "source": spec.get("source")}),
                    "plan_id": sha256_obj({"target": target, "plan": plan}),
                    "artifact_id": sha256_obj({"target": target, "source": spec.get("source"), "plan": plan}),
                    "profile_id": None,
                    "plan": plan,
                    "status": rec.get("status"),
                    "exact": rec.get("exact"),
                    "median_ms": rec.get("median_ms"),
                    "p95_ms": rec.get("p95_ms"),
                    "spill_bytes": rec.get("spill_bytes"),
                    "binary_bytes": rec.get("binary_bytes"),
                    "compile_s": rec.get("compile_s"),
                    "soc_mj": rec.get("soc_mj"),
                    "npu_mj": rec.get("npu_mj"),
                    "speedup_pct": rec.get("speedup_pct"),
                    "rejected": rec.get("rejected") or [],
                    "track": rec.get("track"),
                    "precompile": rec.get("cost") or {},
                    "incomplete_fields": missing,
                }
                self.append(obs)
                imported_distill += 1

        if profile_root and profile_root.is_dir():
            for tl in sorted(profile_root.rglob("timeline.json")):
                folder = tl.parent
                try:
                    joined = join_profile_evidence(trace_folder=folder)
                    rep = json.loads((folder / "report.json").read_bytes())
                except (OSError, ValueError):
                    continue
                sess = (rep.get("identity") or {}).get("session") or {}
                preset = str(sess.get("preset") or "")
                gname = str((rep.get("clean") or {}).get("name") or "")
                target = (preset[-1] + gname[2:]) if preset in ("preset-a", "preset-b") and gname.startswith("g_") else ""
                obs = {
                    "observation_id": sha256_obj({"legacy_profile": joined["profile_id"], "graph": gname}),
                    "provenance": "legacy_profile_import",
                    "target": target,
                    "target_arch": "v81",
                    "bundle_id": (rep.get("identity") or {}).get("source"),
                    "cohort_id": None,
                    "plan_id": None,
                    "artifact_id": (rep.get("identity") or {}).get("binary"),
                    "profile_id": joined["profile_id"],
                    "plan": {},
                    "status": "profile_only",
                    "profile": joined,
                    "incomplete_fields": ["median_ms", "soc_mj", "precompile_features"],
                }
                self.append(obs)
                imported_profiles += 1
        return {"distill_records": imported_distill, "profile_records": imported_profiles}


def _apply_plan_safe(
    nodes: list[dict],
    tensors: list[list[str]],
    plan: dict[str, Any],
    src: Path,
    *,
    target: str = "generic",
    opt_level: int = 3,
    target_spec: df.V81TargetSpec = df.V81_TARGET,
    changed_premise: str = "",
) -> tuple[list[dict], list[list[str]], dict[str, Any]] | None:
    """Apply plan + lint on a cloned graph; returns None if preconditions/rewrite/lint fail."""
    ns, ts = deepcopy(nodes), deepcopy(tensors)
    try:
        validate_plan_preconditions(
            plan,
            target=target,
            opt_level=opt_level,
            changed_premise=changed_premise,
        )
        q.apply_plan(ns, ts, plan, src)
        lint = df.lint_graph(ns, ts, opt_level=opt_level, target=target_spec)
        if not lint["ok"]:
            return None
        return ns, ts, lint
    except Exception:
        return None


def prior_rejections(target, arch, records):
    """Defer exact repeats only. Explicit seeds and a new premise remain available."""
    reasons = {}
    # Preserve measured r20 losses on fresh installations without a local store.
    # A later successful paired trial or a changed premise can reopen the plan.
    if arch == "v81":
        for transform, targets in (("kt_crd", ("b384", "b512", "b640", "a512")),
                                   ("s2d_qv_d2s", ("b384", "b512"))):
            if target in targets:
                reasons[sha256_obj({"transforms": [transform]})] = "r20 V81 paired regression"
    # Measured singleton trials from the B512/B640 tables in docs/DRAGONFLY_V81_STUDY.md.
    if arch == "v81" and target in ("b512", "b640"):
        for name in ("ffn_col", "conv_hoist", "wave_strips"):
            reasons[sha256_obj({"transforms": [name]})] = "V81 Dragonfly O=3 singleton"
    for row in records:
        paired = row.get("paired") or {}
        if (row.get("target") != target or row.get("target_arch") != arch
                or row.get("provenance") != "pgo_run" or row.get("is_aa_control")
                or not row.get("plan") or paired.get("pairs", 0) < 4):
            continue
        key = sha256_obj(canonical_plan(row["plan"]))
        if row.get("status") == "screened":
            reasons.pop(key, None)
        elif (row.get("status") == "rejected" and row.get("exact") is True
              and paired.get("median_pct", 0) <= 0):
            reasons[key] = "paired PGO regression"
    return reasons


def propose_candidates(
    target: str,
    src: Path,
    info: dict[str, Any],
    *,
    profile_evidence: dict[str, Any] | None = None,
    store: ObservationStore | None = None,
    budget: int = 6,
    history: list[dict[str, Any]] | None = None,
    beam_width: int = 2,
    explore_frac: float = 0.25,
    rng_seed: int = 3108,
    use_ranker: bool = False,
    retry_failed: bool = False,
    changed_premise: str = "",
    target_spec: df.V81TargetSpec = df.V81_TARGET,
    seen_ids: set[str] | None = None,
) -> dict[str, Any]:
    """Generate deduplicated, legal, bottleneck-driven candidate plans with explanations."""
    opt = 2 if target == "a640" else 3
    nodes, tensors = q.load_graph(src)
    base_features = extract_precompile_features(nodes, tensors, target_spec=target_spec, opt_level=opt)
    base_scalars = base_features["scalars"]
    decoder = q.TARGETS[target][2]
    width = int(target[1:])
    seen = set(seen_ids or ())
    seen.add(sha256_obj({}))

    # Record failed artifact plans unless explicitly retrying
    failed_plans: set[str] = set()
    if store is not None and not retry_failed:
        for r in store.records(target=target, target_arch=f"v{target_spec.arch}"):
            if r.get("status") == "failed" and r.get("plan_id"):
                failed_plans.add(r["plan_id"])

    pm = (profile_evidence or {}).get("metrics") or {}
    proposals: list[dict[str, Any]] = []
    arch = f"v{target_spec.arch}"
    prior = prior_rejections(target, arch, store.records() if store else []) if not changed_premise.strip() else {}
    deferred = []

    def _add(plan: dict[str, Any], bottleneck: str, reason: str, kind: str = "profile_rule") -> None:
        cp = canonical_plan(plan, info)
        if not cp:
            return
        try:
            validate_plan_preconditions(cp, target=target, opt_level=opt, changed_premise=changed_premise)
        except ValueError:
            return
        pid = sha256_obj({"target": target, "plan": cp})
        c_key = sha256_obj(cp)
        if c_key in seen or pid in failed_plans:
            return
        if c_key in prior:
            seen.add(c_key)
            deferred.append(dict(plan=cp, reason=prior[c_key]))
            return
        checked = _apply_plan_safe(nodes, tensors, cp, src, target=target, opt_level=opt, target_spec=target_spec, changed_premise=changed_premise)
        if checked is None:
            return
        seen.add(c_key)
        new_ns, new_ts, lint = checked
        feats = extract_precompile_features(new_ns, new_ts, target_spec=target_spec, opt_level=opt)
        proposals.append({
            "plan": cp,
            "plan_id": pid,
            "kind": kind,
            "bottleneck": bottleneck,
            "reason": reason,
            "features": feats,
            "lint": {"warn_count": lint["warn_count"], "score": lint["score"]["composite_score"]},
        })

    # Rule-based profile-guided proposals
    qk_tax = pm.get("profile_qk_layout_tax_pct")
    hvx_only = pm.get("profile_hvx_only_pct")
    l2_workers = pm.get("profile_l2norm_mean_workers")
    l2_pct = pm.get("profile_l2norm_path_pct")
    spill_b = pm.get("compiled_spill_bytes")
    spill_mib = (spill_b / (1024 * 1024)) if isinstance(spill_b, (int, float)) else None

    if qk_tax is not None and qk_tax >= 3.0:
        _add(
            {"transforms": ["kt_crd"]},
            "qk_layout_tax",
            f"Optrace Q*K^T layout conversion share is {qk_tax:.2f}% -> rank-4 SpaceToDepth(CRD,8x8) K-pack.",
        )
    else:
        _add(
            {"transforms": ["kt_crd"]},
            "qk_layout_tax_precompile",
            f"Precompile score shows {base_scalars['layout_mib']:.1f} MiB layout traffic -> rank-4 SpaceToDepth K-pack.",
        )

    if base_scalars["udma_stride_overflows"] > 0 or (spill_mib is not None and spill_mib >= 8.0):
        _add(
            {"transforms": ["ffn_col"]},
            "udma_stride_and_spill",
            f"Detected {int(base_scalars['udma_stride_overflows'])} 16-bit 2D-UDMA stride overflows "
            + (f"and {spill_mib:.2f} MiB spill -> 32-aligned FFN column split." if spill_mib is not None else "-> FFN column split."),
        )

    if hvx_only is not None and hvx_only >= 60.0:
        _add(
            {"transforms": ["s2d_qv_d2s"]},
            "hvx_only",
            f"Optrace HVX-only stall share is {hvx_only:.2f}% -> SpaceToDepth/DepthToSpace Q/V window pack.",
        )
    else:
        _add(
            {"transforms": ["s2d_qv_d2s"]},
            "hvx_only_precompile",
            f"Precompile estimates {base_scalars['hvx_gops']:.3f} Gops HVX work -> DCR SpaceToDepth Q/V pack.",
        )

    if (l2_workers is not None and l2_workers < 7.0) or base_scalars["mean_strip_wave_eff"] < 0.92:
        _add(
            {"transforms": ["wave_strips"]},
            "l2norm_occupancy",
            (
                f"Mean L2Norm active workers={l2_workers:.2f}/8"
                if l2_workers is not None
                else f"Strip wave efficiency={base_scalars['mean_strip_wave_eff']:.3f}"
            )
            + " -> 8-HVX wave-balanced row strips.",
        )

    if target.startswith("a") or base_scalars["nodes"] > 5500:
        _add(
            {"transforms": ["split_heads"]},
            "node_count_and_slice_fan",
            f"Graph has {int(base_scalars['nodes'])} nodes -> collapse contiguous axis-3 head StridedSlices into Split.",
        )
    else:
        _add(
            {"transforms": ["split_heads"]},
            "head_slice_overhead",
            "Collapse contiguous head StridedSlices into single Split(axis=3) op.",
        )

    if base_scalars["ir_skip_total_mib"] > 0.5:
        _add(
            {"transforms": ["conv_hoist"]},
            "long_skip",
            f"Long skip conversions total {base_scalars['ir_skip_total_mib']:.2f} MiB -> hoist early_skip + share_convert.",
        )

    if target.startswith("a"):
        _add({"transforms": ["win_in"]}, "a_u16_window_pack", "Share U16 window pack across Q/K/V 1x1 projections.")
        _add({"transforms": ["win_out"]}, "a_u16_window_unpack", "Share U16 inverse window pack after head concat.")

    # Dependency-aware 2-transform compositions grounded in top bottlenecks
    if (qk_tax or 0.0) >= 3.0 or (hvx_only or 0.0) >= 60.0:
        _add(
            {"transforms": ["kt_crd", "s2d_qv_d2s"]},
            "qk_and_hvx_combined",
            "Combine CRD K-pack and DCR Q/V pack to eliminate attention Transpose nodes together.",
            kind="combination",
        )
    _add(
        {"transforms": ["wave_strips", "kt_crd"]},
        "qk_and_wave_combined",
        "Combine 8-HVX wave-balanced boundary strips with CRD K-pack.",
        kind="combination",
    )
    if target.startswith("b") and base_scalars["udma_stride_overflows"] > 0:
        _add(
            {"transforms": ["ffn_col", "conv_hoist"]},
            "ffn_udma_and_skip_combined",
            "Combine FFN 32-aligned column split with skip Convert hoisting.",
            kind="combination",
        )

    # Beam neighbors + bounded exploration quota
    if history:
        for r in _distill.beam(history, beam_width):
            p = r["spec"]["variant"]
            if "rows" in r:
                heights = {k: max(v) for k, v in r["rows"].items()}
                for nplan in _distill.neighbors(p, decoder, heights, width):
                    _add(nplan, "beam_neighbor", "Measured exact beam neighbor exploration.", kind="beam")

    for enc_mode in ("field", "strip"):
        _add(
            {"windows": {"b00": enc_mode}},
            "exploration_window_layout",
            f"Exploration candidate: shared encoder window layout '{enc_mode}'.",
            kind="explore",
        )
    if l2_pct is not None and l2_pct >= 2.0:
        _add(
            {"norm": {"b00": "fold64"}},
            "exploration_l2norm_fold",
            f"Exploration candidate: L2Norm path is {l2_pct:.2f}% -> fold64 row packing.",
            kind="explore",
        )
    _add({"transforms": ["ffn_both24"]}, "exploration_ffn_band", "Exploration candidate: 24-row encoder+decoder FFN tiling.", kind="explore")

    # Optional learned Stage-1 ranker (ONLY reorders proposals; never qualifies winners; falls back automatically)
    ranker_info: dict[str, Any] = {"active": False, "fallback_reason": "disabled"}
    if use_ranker and store is not None and proposals:
        ranker = PairedRanker()
        recs = store.records(target_arch=f"v{target_spec.arch}")
        fit_rep = ranker.fit_and_validate(recs, target_arch=f"v{target_spec.arch}", target=target)
        ranker_info = fit_rep
        if fit_rep.get("accepted"):
            for item in proposals:
                pred = ranker.predict(item["features"]["scalars"], stage=1)
                item["ranker_pred"] = pred
        else:
            ranker_info["active"] = False

    # Sort deterministically by heuristic or accepted ranker, keeping bounded exploration quota
    def _sort_key(item: dict[str, Any]) -> tuple:
        sc = item["features"]["scalars"]["dragonfly_composite_score"]
        if ranker_info.get("accepted") and "ranker_pred" in item:
            p_feas = item["ranker_pred"]["feasible_prob"]
            log_lat = item["ranker_pred"]["log_latency_ratio"]
            return (0 if p_feas >= 0.5 else 1, log_lat, sc, item["plan_id"])
        # Default: rule + bottleneck candidates before pure exploration, ordered by predicted improvement
        kind_prio = 0 if item["kind"] == "profile_rule" else (1 if item["kind"] == "combination" else (2 if item["kind"] == "beam" else 3))
        return (kind_prio, item["features"]["scalars"]["predicted_ms"], sc, item["plan_id"])

    proposals.sort(key=_sort_key)

    # Mix top ranked proposals with bounded seeded exploration quota
    n_explore = min(len([p for p in proposals if p["kind"] == "explore"]), max(0, int(round(budget * explore_frac))))
    non_explore = [p for p in proposals if p["kind"] != "explore"]
    explore_pool = [p for p in proposals if p["kind"] == "explore"]
    if len(explore_pool) > 1:
        rng = random.Random(rng_seed)
        rng.shuffle(explore_pool)
    selected = non_explore[: max(1, budget - n_explore)] + explore_pool[:n_explore]
    if len(selected) < budget:
        leftovers = [p for p in proposals if p not in selected]
        selected.extend(leftovers[: budget - len(selected)])
    selected = selected[:budget]

    manifests = [
        plan_to_manifest(
            p["plan"],
            target,
            reason=p["reason"],
            bottleneck=p["bottleneck"],
            changed_premise=changed_premise,
            target_arch=f"v{target_spec.arch}",
        )
        for p in selected
    ]
    return {
        "target": target,
        "target_arch": f"v{target_spec.arch}",
        "opt_level": opt,
        "baseline_features": base_features,
        "profile_id": (profile_evidence or {}).get("profile_id"),
        "profile_confidence": (profile_evidence or {}).get("confidence", "unknown"),
        "ranker": ranker_info,
        "deferred": deferred,
        "candidates": selected,
        "manifests": manifests,
    }


class PairedRanker:
    """Optional Ridge paired-ratio ranker + feasibility filter with strict leak-free Stage-1 gating."""

    def __init__(self, l2_alpha: float = 4.0):
        self.l2_alpha = float(l2_alpha)
        self.mean: np.ndarray | None = None
        self.std: np.ndarray | None = None
        self.mean_lat: np.ndarray | None = None
        self.std_lat: np.ndarray | None = None
        self.mean_feas: np.ndarray | None = None
        self.std_feas: np.ndarray | None = None
        self.mean_energy: np.ndarray | None = None
        self.std_energy: np.ndarray | None = None
        self.w_lat: np.ndarray | None = None
        self.w_energy: np.ndarray | None = None
        self.w_feas: np.ndarray | None = None
        self.accepted = False
        self.feature_keys = list(PRECOMPILE_FEATURE_KEYS)

    @staticmethod
    def _vectorize(scalars: dict[str, Any], keys: list[str], *, stage: int) -> np.ndarray:
        if stage == 1:
            leaked = set(scalars).intersection(POSTCOMPILE_FEATURE_KEYS)
            if leaked:
                raise ValueError(f"Postcompile leakage forbidden in Stage-1 ranker features: {sorted(leaked)}")
        elif stage != 2:
            raise ValueError("Ranker stage must be 1 or 2")
        return np.array([float(scalars.get(k, 0.0) or 0.0) for k in keys], dtype=np.float64)

    def _fit_ridge(self, X: np.ndarray, y: np.ndarray) -> tuple[np.ndarray, np.ndarray, np.ndarray]:
        mu = X.mean(axis=0)
        sd = X.std(axis=0)
        sd[sd < 1e-9] = 1.0
        Xs = (X - mu) / sd
        Xa = np.column_stack([Xs, np.ones(len(Xs))])
        reg = self.l2_alpha * np.eye(Xa.shape[1])
        reg[-1, -1] = 0.0
        w = np.linalg.solve(Xa.T @ Xa + reg, Xa.T @ y)
        return mu, sd, w

    @staticmethod
    def _eval_ridge(x: np.ndarray, mu: np.ndarray, sd: np.ndarray, w: np.ndarray) -> float:
        xs = (x - mu) / sd
        return float(xs @ w[:-1] + w[-1])

    def fit_and_validate(
        self,
        records: list[dict[str, Any]],
        *,
        target_arch: str = "v81",
        target: str | None = None,
        stage: int = 1,
        feature_keys: list[str] | None = None,
    ) -> dict[str, Any]:
        keys = list(feature_keys or (PRECOMPILE_FEATURE_KEYS + (POSTCOMPILE_FEATURE_KEYS if stage == 2 else ())))
        self.feature_keys = keys
        self.accepted = False

        # Build cohort stock baselines so pairs remain apples-to-apples
        stock_by_cohort: dict[tuple[str, str], dict[str, Any]] = {}
        for r in records:
            if (r.get("target_arch") or "v81") != target_arch:
                continue
            # An A/A arm has the same empty plan as stock. It measures noise
            # and must never replace the denominator of latency or energy.
            if r.get("is_aa_control"):
                continue
            if canonical_plan(r.get("plan") or {}) == {} and r.get("status") in ("control", "screened", "rejected") and r.get("median_ms"):
                cid = str(r.get("cohort_id") or r.get("bundle_id") or "")
                stock_by_cohort[(str(r.get("target") or ""), cid)] = r

        xs, ys_lat, ys_feas, has_lat_list, heur_scores, groups = [], [], [], [], [], []
        energy_x, energy_y = [], []
        target_seen = False

        for r in records:
            if (r.get("target_arch") or "v81") != target_arch:
                continue
            rt = str(r.get("target") or "")
            plan = canonical_plan(r.get("plan") or {})
            if not plan:
                continue
            pre = (r.get("precompile") or {})
            scalars = pre.get("scalars") if isinstance(pre.get("scalars"), dict) else pre
            if not isinstance(scalars, dict) or not scalars:
                continue
            # Filter to valid decision-time keys; reject postcompile fields at Stage 1
            feat_map = {k: scalars.get(k, 0.0) for k in keys if k in scalars or k in PRECOMPILE_FEATURE_KEYS}
            if stage == 1:
                leaked = set(scalars).intersection(POSTCOMPILE_FEATURE_KEYS)
                if leaked:
                    continue
            cid = str(r.get("cohort_id") or r.get("bundle_id") or "")
            base = stock_by_cohort.get((rt, cid))
            if base is None:
                continue
            med = r.get("median_ms")
            b_med = base.get("median_ms")
            # Never train failures as fast or missing latencies as 0; train latency Ridge strictly on valid timed runs.
            status = r.get("status")
            if status == "failed" or not (isinstance(med, (int, float)) and med > 0 and isinstance(b_med, (int, float)) and b_med > 0):
                if status in ("failed", "rejected") and not (r.get("exact") is True):
                    x_vec = self._vectorize(feat_map, keys, stage=stage)
                    xs.append(x_vec)
                    ys_lat.append(0.0)
                    has_lat_list.append(False)
                    ys_feas.append(0.0)
                    heur_scores.append(float(scalars.get("dragonfly_composite_score", 0.0)))
                    groups.append(f"{rt}:{cid}")
                continue

            x_vec = self._vectorize(feat_map, keys, stage=stage)
            if target and rt == target:
                target_seen = True
            log_lat = math.log(float(med) / float(b_med))
            b_spill = base.get("spill_bytes")
            r_spill = r.get("spill_bytes")
            feas = 1.0 if (r.get("exact") is True and (r_spill is None or b_spill is None or r_spill <= b_spill)) else 0.0

            xs.append(x_vec)
            ys_lat.append(log_lat)
            has_lat_list.append(True)
            ys_feas.append(feas)
            heur_scores.append(float(scalars.get("dragonfly_composite_score", 0.0)))
            groups.append(f"{rt}:{cid}")

            # Energy model: strictly exclude missing SOC measurements (never substitute 0!)
            r_soc = r.get("soc_mj")
            b_soc = base.get("soc_mj")
            if isinstance(r_soc, (int, float)) and r_soc > 0 and isinstance(b_soc, (int, float)) and b_soc > 0:
                energy_x.append(x_vec)
                energy_y.append(math.log(float(r_soc) / float(b_soc)))

        unique_groups = sorted(set(groups))
        has_lat = np.array(has_lat_list, dtype=bool)
        if len(xs) < 8 or int(has_lat.sum()) < 8 or len(unique_groups) < 2 or (target and not target_seen):
            reason = (
                "unfamiliar_target"
                if (target and not target_seen)
                else f"insufficient_data (samples={len(xs)}, timed={int(has_lat.sum())}, groups={len(unique_groups)})"
            )
            return {"active": True, "accepted": False, "fallback_reason": reason, "samples": len(xs), "groups": len(unique_groups)}

        X = np.vstack(xs)
        y_lat_arr = np.array(ys_lat, dtype=np.float64)
        y_feas_arr = np.array(ys_feas, dtype=np.float64)
        h_arr = np.array(heur_scores, dtype=np.float64)
        g_arr = np.array(groups)

        # Group-held-out CV comparing top-2 recall & Spearman vs analytical heuristic on timed runs only
        pred_cv, heur_cv, true_cv, group_best_gain_model, group_best_gain_heur = [], [], [], [], []
        top_k_hits_model, top_k_hits_heur, top_k_den = 0, 0, 0

        for grp in unique_groups:
            val_m = (g_arr == grp) & has_lat
            tr_m = (g_arr != grp) & has_lat
            if tr_m.sum() < 4 or val_m.sum() < 2:
                continue
            mu, sd, wl = self._fit_ridge(X[tr_m], y_lat_arr[tr_m])
            preds = np.array([self._eval_ridge(xv, mu, sd, wl) for xv in X[val_m]])
            y_v = y_lat_arr[val_m]
            f_v = y_feas_arr[val_m]
            h_v = h_arr[val_m]

            pred_cv.extend(preds.tolist())
            heur_cv.extend(h_v.tolist())
            true_cv.extend(y_v.tolist())

            feas_idx = [i for i in range(len(y_v)) if f_v[i] > 0.5]
            if len(feas_idx) >= 2:
                best_true_i = min(feas_idx, key=lambda i: y_v[i])
                k = min(2, len(preds))
                top_m = set(sorted(range(len(preds)), key=lambda i: preds[i])[:k])
                top_h = set(sorted(range(len(h_v)), key=lambda i: h_v[i])[:k])
                top_k_den += 1
                top_k_hits_model += int(best_true_i in top_m)
                top_k_hits_heur += int(best_true_i in top_h)
                pick_m = sorted(range(len(preds)), key=lambda i: preds[i])[0]
                pick_h = sorted(range(len(h_v)), key=lambda i: h_v[i])[0]
                # Positive means faster than the paired stock, not log latency.
                group_best_gain_model.append(float(-np.expm1(y_v[pick_m])))
                group_best_gain_heur.append(float(-np.expm1(y_v[pick_h])))

        if len(pred_cv) < 4:
            return {"active": True, "accepted": False, "fallback_reason": "insufficient_cv_folds", "samples": len(xs), "groups": len(unique_groups)}

        sp_model = df.spearman_rank_corr(pred_cv, true_cv)
        sp_heur = df.spearman_rank_corr(heur_cv, true_cv)
        rec_model = (top_k_hits_model / top_k_den) if top_k_den else 0.0
        rec_heur = (top_k_hits_heur / top_k_den) if top_k_den else 0.0
        best_gain_m = round(sum(group_best_gain_model) / len(group_best_gain_model), 5) if group_best_gain_model else None
        best_gain_h = round(sum(group_best_gain_heur) / len(group_best_gain_heur), 5) if group_best_gain_heur else None

        accepted = (sp_model > sp_heur + 0.02 and sp_model > 0.15) or (rec_model > rec_heur and sp_model >= sp_heur - 0.05)
        # Correlation alone must not excuse worse actual top picks.
        if best_gain_m is not None and best_gain_m < best_gain_h:
            accepted = False
        if not accepted:
            return {
                "active": True,
                "accepted": False,
                "fallback_reason": "weak_cv_vs_heuristic",
                "samples": len(xs),
                "timed_samples": int(has_lat.sum()),
                "groups": len(unique_groups),
                "cv_spearman_model": round(sp_model, 4),
                "cv_spearman_heuristic": round(sp_heur, 4),
                "cv_top2_recall_model": round(rec_model, 4),
                "cv_top2_recall_heuristic": round(rec_heur, 4),
                "cv_best_gain_model": best_gain_m,
                "cv_best_gain_heuristic": best_gain_h,
            }

        self.mean_lat, self.std_lat, self.w_lat = self._fit_ridge(X[has_lat], y_lat_arr[has_lat])
        self.mean, self.std = self.mean_lat, self.std_lat
        self.mean_feas, self.std_feas, self.w_feas = self._fit_ridge(X, y_feas_arr)
        if len(energy_x) >= 6:
            self.mean_energy, self.std_energy, self.w_energy = self._fit_ridge(np.vstack(energy_x), np.array(energy_y, dtype=np.float64))
        else:
            self.mean_energy = self.std_energy = self.w_energy = None
        self.accepted = True
        return {
            "active": True,
            "accepted": True,
            "samples": len(xs),
            "timed_samples": int(has_lat.sum()),
            "energy_samples": len(energy_x),
            "groups": len(unique_groups),
            "cv_spearman_model": round(sp_model, 4),
            "cv_spearman_heuristic": round(sp_heur, 4),
            "cv_top2_recall_model": round(rec_model, 4),
            "cv_top2_recall_heuristic": round(rec_heur, 4),
            "cv_best_gain_model": best_gain_m,
            "cv_best_gain_heuristic": best_gain_h,
        }

    def predict(self, scalars: dict[str, Any], *, stage: int = 1) -> dict[str, Any]:
        if not self.accepted or self.mean_lat is None or self.std_lat is None or self.w_lat is None or self.mean_feas is None or self.std_feas is None or self.w_feas is None:
            raise RuntimeError("Ranker has not been fit and accepted")
        x = self._vectorize(scalars, self.feature_keys, stage=stage)
        lat_ratio = self._eval_ridge(x, self.mean_lat, self.std_lat, self.w_lat)
        feas_prob = max(0.0, min(1.0, self._eval_ridge(x, self.mean_feas, self.std_feas, self.w_feas)))
        e_ratio = (
            self._eval_ridge(x, self.mean_energy, self.std_energy, self.w_energy)
            if self.w_energy is not None and self.mean_energy is not None and self.std_energy is not None
            else None
        )
        return {
            "log_latency_ratio": round(lat_ratio, 5),
            "feasible_prob": round(feas_prob, 4),
            "log_energy_ratio": round(e_ratio, 5) if e_ratio is not None else None,
        }


def audit_a640_partitioned(bundle: Path, target_spec: df.V81TargetSpec = df.V81_TARGET) -> dict[str, Any]:
    """Verify installed partitioned A640 (never monolithic O=3): per-stage O=2/O=3, spill, and ION edges."""
    manifest = q.read(bundle / "unified_manifest.json")
    sess = q.read(bundle / "session.json")
    um_g = next((g for g in manifest.get("graphs", []) if g.get("name") == "g_640"), None)
    if um_g is None or not um_g.get("partition_graphs"):
        raise ValueError("Bundle does not have partitioned A640 (g_640)")
    parts = list(um_g["partition_graphs"])
    sess_by_name = {g["name"]: g for g in sess.get("graphs", [])}
    stage_dirs = [bundle / "graphs" / p for p in parts]
    ion_audit = df.audit_partition_ion_footprint(stage_dirs, target=target_spec)

    stages_for_dag = []
    stage_lints = {}
    for pn, pdir in zip(parts, stage_dirs):
        ns, ts = q.load_graph(pdir)
        s_opt = int((sess_by_name.get(pn, {}).get("graph_options") or sess.get("graph_options", {})).get("opt_level", 2))
        lint = df.lint_graph(ns, ts, opt_level=s_opt, is_monolith_a640=False, target=target_spec)
        if not lint["ok"]:
            raise ValueError(f"A640 partition stage {pn} failed lint at O={s_opt}: {lint['findings']}")
        stage_lints[pn] = {
            "opt_level": s_opt,
            "nodes": len(ns),
            "ok": lint["ok"],
            "score": lint["score"]["composite_score"],
            "over_vtcm_mib": lint["over_vtcm_mib"],
            "udma_overflows": lint["score"]["udma_stride_overflows"]["count"],
            "duplicate_converts": lint["score"]["duplicate_converts"]["count"],
        }
        stages_for_dag.append((ns, ts, s_opt))

    dag_cost = df.predict_resource_dag_cost([], [], stages=stages_for_dag, target=target_spec)
    return {
        "target": "a640",
        "bundle": bundle.name,
        "schedule": um_g.get("schedule"),
        "stage_count": len(parts),
        "partition_graphs": parts,
        "monolith_o3_forbidden": True,
        "ion_audit": {
            "slots": ion_audit["slots"],
            "allocated_ion_bytes": ion_audit["allocated_ion_bytes"],
            "peak_live_bytes": ion_audit["peak_live_bytes"],
            "logical_edge_bytes": ion_audit["logical_edge_bytes"],
            "reused_ion_slots": ion_audit["reused_ion_slots"],
        },
        "dag_cost": dag_cost,
        "stages": stage_lints,
    }
