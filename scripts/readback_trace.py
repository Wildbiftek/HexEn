"""Summarize host-observed DXGI completions in timing-only HexEn logs."""
import argparse
import json
import math
import statistics
from pathlib import Path


def samples(session):
    stages = session["live_stages_ms"]
    ring = stages["ring"]
    if (session.get("readback_depth") != 1 or not session.get("readback_trace")
            or ring.get("trace_failures") or ring["fallback"] or ring["peak"] != 1):
        raise ValueError("Expected a successful single-slot trace")
    trace = stages["queue_trace"]
    for values in trace["rows"]:
        t = dict(zip(trace["columns"], values, strict=True))
        before = t["before_acquire"]
        if before == -1:  # first frame creates format-matched probe textures
            continue
        boundaries = [0, before, t["local"], t["touch"], t["full"], t["mapped"]]
        if (not isinstance(t["surface"], bool) or not all(math.isfinite(v) for v in boundaries)
                or boundaries != sorted(boundaries) or not 0 <= t["submitted"] <= before):
            raise ValueError("Invalid queue marker sequence")
        prior=t.get("prior_present",-1)
        upload=t.get("prior_upload",-1)
        cpu=t.get("prior_cpu",-1)
        interval=t.get("cpu_to_upload",-1)
        if not math.isfinite(cpu) or cpu>before or (cpu<0 and cpu!=-1):
            raise ValueError("Invalid previous CPU marker")
        if not math.isfinite(interval) or (interval<0 and interval!=-1) or (cpu<0)!=(interval<0):
            raise ValueError("Invalid CPU to upload interval")
        if not math.isfinite(upload) or upload>before or (upload<0 and upload!=-1):
            raise ValueError("Invalid previous upload marker")
        if not math.isfinite(prior) or prior>before or (prior<0 and prior!=-1):
            raise ValueError("Invalid previous presentation marker")
        yield {"surface": t["surface"], "callback_age": t["callback_age"], "acquire_lead": t["acquire_lead"],
               "prior_cpu": cpu, "cpu_to_upload": interval,
               "during_cpu": max(0,upload-cpu) if min(cpu,upload)>=0 else -1,
               "prior_present": prior, "prior_to_capture": t.get("prior_to_capture",-1),
               "prior_upload": upload, "upload_to_present": max(0,prior-upload) if min(prior,upload)>=0 else -1,
               "after_prior": before-prior if prior>=0 else -1,
               "submit": t["submitted"], "first_completion": before,
               "after_acquire": t["local"] - before,
               "touch": t["touch"] - t["local"], "full": t["full"] - t["touch"],
               "map": t["mapped"] - t["full"], "total": t["mapped"]}


def summarize(rows, threshold=45.0):
    """Calculate each duration before taking percentiles or selecting slow frames."""
    if not math.isfinite(threshold) or threshold <= 0:
        raise ValueError("Expected a positive slow-frame threshold")
    rows = list(rows)
    result = {}
    for surface, key in ((False, "control"), (True, "surface")):
        group = [r for r in rows if r["surface"] == surface]
        if len(group) < 5:
            raise ValueError(f"Too few {key} samples")
        slow = [r for r in group if r["total"] >= threshold]
        out = result[key] = {"samples": len(group), "slow": len(slow)}
        for name in group[0]:
            if name == "surface":
                continue
            values = [r[name] for r in group if r[name] >= 0]
            tail = [r[name] for r in slow if r[name] >= 0]
            if values:
                out[name] = {"n": len(values), "p50": statistics.median(values),
                             "p95": sorted(values)[math.ceil(.95*len(values))-1],
                             "slow_mean": statistics.mean(tail) if tail else None}
    return result


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("logs", nargs="+", type=Path)
    parser.add_argument("--slow-ms", type=float, default=45.)
    args = parser.parse_args()
    frames = [frame for p in args.logs for frame in samples(json.loads(p.read_text(encoding="utf8")))]
    print(json.dumps(summarize(frames, args.slow_ms), indent=2))
