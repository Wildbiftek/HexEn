"""Combine previously verified A384 D4, A448 and five-part A640 privately."""
import argparse
from pathlib import Path
import shutil
import tempfile

from scripts import fidelity_control as c, gap_combined, gap_playback
from scripts.fidelity_control import q
from scripts.gap_combined import v


def sources(d4):
    base, pair = gap_combined.locate()
    q.require(q.read(pair.parent / "verification.json")["verified"], "Check the A448/A640 pair first")
    decision = q.read(d4.parent / "verification.json")
    record = q.read(d4.parent / "ladder.json")
    q.require(decision["winner"] == "trial" and decision["locked"]["tier"] == "byte-matched"
              and decision["rotating"]["parity"] and record["parity"], "Unverified D4 ladder")
    # verify_preseta_ladder names the second arm after its attention mode.
    q.require(record["fingerprints"] == dict(control=c.fingerprint(base), stock=c.fingerprint(d4)),
              "D4 source or control changed")
    manifest = q.read(d4 / "unified_manifest.json")
    stock = q.read(base / "unified_manifest.json")
    slot, = [r for r in manifest["graphs"] if r["name"] == "g_384"]
    old, = [r for r in stock["graphs"] if r["name"] == "g_384"]
    old["nodes"] = slot["nodes"]
    q.require(stock == manifest and q.read(base / "session.json") == q.read(d4 / "session.json"),
              "D4 must preserve all encodings, grids, presets and compiler options")
    nodes, _ = q.load_graph(d4 / "graphs/g_384")
    q.require({"d4_publish", "d4_pool"} <= {n["name"] for n in nodes}, "Missing D4 rewrite")
    return base, pair, slot


def build(d4, *, verify_only=False):
    base, pair, slot = sources(d4)
    exe, env, lib = c.tools()
    cfg = q.read(pair / "session.json")
    inputs = {g["name"]: (d4 if g["name"] == "g_384" else pair) / "graphs" / g["name"]
              for g in cfg["graphs"]}
    graphs = {k: c.graph_key(path) for k, path in inputs.items()}
    token = c.key(["slipstream-v1", c.identity(exe, lib), c.fingerprint(pair), c.fingerprint(d4), graphs])
    root = c.HOME / "slipstream" / token[:20]
    root.mkdir(parents=True, exist_ok=True)
    dest = root / "bundle"
    meta = q.read(pair / "unified_manifest.json")
    target, = [r for r in meta["graphs"] if r["name"] == "g_384"]
    target.update(slot, schedule="D4")
    if not c.ready(dest, token):
        q.require(not verify_only, "No matching completed candidate. Check source hashes, SDK and compiler")
        q.require(not dest.exists(), "Unexpected existing bundle")
        with tempfile.TemporaryDirectory(dir=root) as tmp:
            stage = Path(tmp) / "candidate"
            for name, src in inputs.items():
                shutil.copytree(src, stage / "graphs" / name)
            for name in ["cpu_front_back_weights.bin", *(g["weights_file"] for g in meta["graphs"])]:
                shutil.copyfile(base / name, stage / name)
            q.save(stage / "session.json", cfg)
            q.save(stage / "unified_manifest.json", meta)
            print("Compiling", root.name, list(inputs), flush=True)
            try:
                receipt = c.compile_context(stage, cfg, exe, env)
            finally:
                if (stage / "compile.log").exists():
                    shutil.copyfile(stage / "compile.log", root / "compile.log")
            q.save(stage / "receipt.json", dict(key=token, session_sha=q.digest(stage / "session.json"), **receipt))
            stage.rename(dest)
    q.require(meta == q.read(dest / "unified_manifest.json") and cfg == q.read(dest / "session.json"),
              "Candidate metadata changed")
    q.require(all(c.graph_key(dest / "graphs" / k) == h for k, h in graphs.items()), "Graph changed")
    q.require(all(q.digest(base / name) == q.digest(dest / name)
                  for name in c.fingerprint(base) if name.endswith(".bin") and "/" not in name),
              "Front/back weights changed")
    return base, dest


def verdict(stats, presets, spill):
    """Require the existing speed, consistency, p95 and allocation gates."""
    q.require(len(presets) == len(stats) == 12 and {p["id"] for p in presets} == set(stats),
              "Incomplete preset matrix")
    rejected = [f"{name}: spill" for name, (before, after) in spill.items() if after > before]
    for p in presets:
        pid = p["id"]
        row = stats[pid]
        if not {"g_384", "g_448", "g_640"}.intersection((p["pass1"], p.get("pass2"))):
            continue
        if row["wins"] < 3 or row["reduction_pct"] < 1:
            rejected.append(pid + ": no consistent 1% gain")
        if row["trial"]["qnn"]["p95"] > row["control"]["qnn"]["p95"]:
            rejected.append(pid + ": higher p95")
    return rejected


def verify(base, trial, listing):
    data = v.player.split(listing)
    dataset = v.player.validate_split(data)
    root = trial.parent
    exe = v.build_overlay()
    key = c.key([*gap_combined.artifacts(base, trial, exe, dataset), v.val.platform(), q.digest(Path(__file__))])
    meta = q.read(trial / "unified_manifest.json")
    stock = q.read(base / "compile.json")["compiled_htp"]
    physical = q.read(trial / "compile.json")["compiled_htp"]
    spill = {}
    for graph in meta["graphs"]:
        name = graph["name"]
        parts = graph.get("partition_graphs") or [name]
        spill[name] = [stock[name]["spill_fill_buffer_bytes"],
                       sum(physical[part]["spill_fill_buffer_bytes"] for part in parts)]
    q.require(set(spill) == {"g_" + str(w) for w in c.WIDTHS}, "Missing graph")
    report = dict(key=key, dataset=dataset, checks={}, renders={}, spill=spill, verified=False)
    q.save(root / "verification.json", report)
    env = c.tools()[1]
    for split in ("validation", "final"):
        for width in c.WIDTHS:
            check = v.val.assess("a", width, trial, data, dataset, split=split, crops=False)
            q.require(check["tier"] == "byte-matched", f"History changed at {width} on {split}")
            report["checks"][f"{width}-{split}"] = check
            print(width, split, check["tier"], flush=True)
        for scene, frames in data[split].items():
            renders = [v.batch(home, frames, exe, env, root) for home in (base, trial)]
            hashes = [{pid: job["hashes"] for pid, job in run.items()} for run in renders]
            q.require(hashes[0] == hashes[1] and len(hashes[0]) == 12, "Rendered image mismatch")
            report["renders"][split+"-"+scene] = hashes[0]
        q.save(root / "verification.json", report)
    result = gap_playback.measure(base, trial, exe, data, root, key)
    q.require(len(result["rounds"]) == 4, "Four paired rounds required")
    q.require(key == c.key([*gap_combined.artifacts(base, trial, exe, dataset), v.val.platform(), q.digest(Path(__file__))]),
              "Candidate or validator changed during comparison")
    report["stats"] = gap_playback.compare(result["rounds"])
    report["rejected"] = verdict(report["stats"], meta["presets"], spill)
    report["verified"] = not report["rejected"]
    q.save(root / "verification.json", report)
    print("Local only. Passed:", report["verified"], report["rejected"])
    q.require(report["verified"], "Keep the installed graphs")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--d4", type=Path, required=True)
    parser.add_argument("--frames-list", type=Path, help="Run full parity and timing checks after compilation")
    parser.add_argument("--verify-only", action="store_true", help="Refuse to compile on a cache miss")
    args = parser.parse_args()
    if args.verify_only and not args.frames_list:
        parser.error("--verify-only requires --frames-list")
    base, trial = build(args.d4.resolve(), verify_only=args.verify_only)
    print(trial.relative_to(c.ROOT), flush=True)
    if args.frames_list:
        verify(base, trial, args.frames_list)
