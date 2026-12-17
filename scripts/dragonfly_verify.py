"""Validate a private B640 partition against the installed five-grid Preset B ladder."""
import argparse
from pathlib import Path

from scripts import dragonfly_study as study, gap_validate as v, gap_playback
from scripts.fidelity_control import q

MODE = "b640-wide"


def check_playback(stats):
    reasons = []
    for name, r in stats.items():
        if "640" not in name:
            continue
        if r["wins"] < 3 or r["reduction_pct"] < 1:
            reasons.append(name+" inconsistent or below 1%")
        if r["trial"]["qnn"]["p95"] > r["control"]["qnn"]["p95"]:
            reasons.append(name+" p95 regression")
    q.require({n for n in stats if "640" in n} == {"1x_640","2x_384_640","2x_512_640"},
              "Missing affected presets")
    return reasons


def verify(data,exe,*,tail_check=False,mode=MODE):
    c = study.control
    base = c.bundle("b")
    trial = v.locate(mode)
    parts = v.match(base,trial)
    expected = ["part0","part1","part2"] if mode==MODE else ["part0","part1"]
    q.require(mode in (MODE, "b640-exit") and parts == expected and
              q.read(trial/"unified_manifest.json")["preset"]=="preset-b",
              "Unexpected B640 ladder")
    src = base/"graphs/g_640"
    q.require(c.graph_key(src)==q.read(trial/"contract.json")["meta"]["base"]==
              c.graph_key(study.cliff.control("b640-o3")/"graphs/g_640"), "Changed B640 control")
    for name in parts:
        q.require(q.read(trial/"compile.json")["compiled_htp"][name]["optimization_level"]==3,
                  "B640 requires O3")
    dataset = v.player.validate_split(data)
    frames = next(iter(data["validation"].values()))
    inputs = study.player_inputs_for_control("b640-o3",frames)
    key = c.key([dataset,c.fingerprint(base),c.fingerprint(trial),q.digest(exe),q.digest(v.player.binary()),
                 q.digest(v.replay.binary()),v.val.platform(),*[q.digest(Path(f)) for f in
                 (__file__,v.__file__,gap_playback.__file__)]])
    if tail_check:
        # A separate, longer sample for noisy p95 estimates. It cannot grant
        # verification or overwrite the original full-matrix decision.
        root = trial.parent/"tails"/key[:20]
        root.mkdir(parents=True, exist_ok=True)
        timing = v.paired(base,trial,parts,frames,root,run_count=128,rounds=10,player_inputs=inputs)
        q.save(root/"timing.json",dict(key=key,timing=timing))
        print("Diagnostic only",root.relative_to(c.ROOT),timing["stats"],timing["rejected"],flush=True)
        return not timing["rejected"]
    root = trial.parent/"checks"/key[:20]
    root.mkdir(parents=True,exist_ok=True)
    report = root/"results.json"
    result = dict(key=key,history={},renders={},verified=False)
    result["timing"] = v.paired(base,trial,parts,frames,root,run_count=32,rounds=6,player_inputs=inputs)
    q.save(report,result)
    reasons = list(result["timing"]["rejected"])
    for split in ("validation","final"):
        for w in (c.WIDTHS if split=="validation" else (640,)):
            check = v.val.assess("b",w,trial,data,dataset,split=split,crops=False)
            result["history"][f"{split}-{w}"] = check
            q.save(report,result)
            print(split,w,check["tier"],check["frames"],flush=True)
            q.require(check["tier"]=="byte-matched","History mismatch")
        for scene,seq in data[split].items():
            a,b = [v.batch(d,seq,exe,c.tools()[1],root,split=="final") for d in (base,trial)]
            q.require(a.keys()==b.keys() and all(b[n]["hashes"]==r["hashes"] for n,r in a.items()),
                      "Player image mismatch")
            result["renders"][split+"-"+scene] = sum(len(r["hashes"]) for r in a.values())
            q.save(report,result)
    playback = gap_playback.measure(base,trial,exe,data,root,key)
    q.require(len(playback["stats"])==12, "Incomplete playback matrix")
    reasons.extend(check_playback(playback["stats"]))
    result.update(verified=not reasons,rejected=reasons,stats=playback["stats"])
    q.save(report,result)
    print("Results",report.relative_to(c.ROOT),"rejections",reasons,flush=True)
    return result["verified"]


if __name__=="__main__":
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--frames-list",type=Path,default=study.ROOT/"results/npu_main/unique.txt")
    ap.add_argument("--player",type=Path,help="Candidate ARM64 player built from this source")
    ap.add_argument("--tail-check",action="store_true",
                    help="Run only an independent 10 x 128 raw timing diagnostic")
    ap.add_argument("--mode",choices=(MODE,"b640-exit"),default=MODE)
    args = ap.parse_args()
    passed = verify(v.player.split(args.frames_list),args.player.resolve() if args.player else v.build_overlay(),
                    tail_check=args.tail_check,mode=args.mode)
    raise SystemExit(0 if passed else 1)
