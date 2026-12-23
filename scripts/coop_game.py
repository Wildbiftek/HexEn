"""Run the x64 synthetic ReShade game in an isolated fixture, never a game install."""
import argparse
import hashlib
import json
import time
from pathlib import Path
from scripts import async_duel as duel
from scripts.async_duel_report import summary, comparison_html, mirrored_results, dist

ROOT=duel.ROOT/"results"/"coop"
LAB=ROOT/"fixture"
SOURCE=LAB/"coop_window.exe"
POLICIES=("off","observe","limit","adaptive","align","local")
ROUTES={"off-three":"dx12-three","off-vk":"zero-compute","adaptive-vk":"zero-compute"}
TRIALS=(*POLICIES,*ROUTES,"local-eco","local-phase","align-eco","align-phase","adaptive-eco","adaptive-phase","off-eco",
        "local-cap5","local-idskip","local-uma","local-ring","local-host-grid","local-discard","local-host-grid-discard","local-slack","local-slipstream","local-p1-combo")


def check_lease(row,policy,max_cap=3.8):
    if row["policy"]!=POLICIES.index(policy) or row.get("faults"):
        raise ValueError("Wrong policy or queue fault")
    checks=row.get("checks",0)
    requested=row.get("requested_ms",0)
    elapsed=row.get("latch_ms",0)
    if (not 0<=row.get("hits",0)<=checks or not 0<=row.get("crossed",0)<=checks
            or not 0<=requested<=checks*max_cap+1e-6 or not elapsed>=0
            or (checks and (policy not in ("align","local") or not requested))
            or (not checks and (requested or elapsed)) or (policy=="local" and row.get("crossed"))):
        raise ValueError("Invalid correction alignment")
    if policy in ("off","local"):
        if any(row.get(k) for k in ("frames","groups","signals","waits","timeouts")):
            raise ValueError("Active control")
        return
    if row.get("frames",0)<20 or row.get("groups",0)<20:
        raise ValueError("Missing add-on observations")
    if not 0<=row["timeouts"]<=row["waits"]<=row["groups"] or not 0<=row["signals"]<=row["groups"]:
        raise ValueError("Invalid pacing counters")
    if (policy=="observe" and (row["signals"] or row["waits"])) or (policy=="limit" and not row["signals"]):
        raise ValueError("Wrong add-on behavior")


def report(folder):
    plan=json.loads((folder/"plan.json").read_bytes())
    power=json.loads((folder/"power.json").read_bytes())
    runs={}
    for i in range(1 if plan["once"] else 2):
        for policy in plan["policies"]:
            mode=ROUTES.get(policy,"dx12")
            path=folder/policy/f"{i}-{mode}.json"
            session=json.loads(path.read_bytes())
            stats=session["cooperative"]
            max_cap = 5.0 if "-cap5" in policy else 3.8
            check_lease(stats,policy.split("-")[0],max_cap=max_cap)
            if policy.endswith("-eco") and (session["config"]["rpc_polling_us"]!=250
                                            or session["config"]["use_preset_polling"]):
                raise ValueError("Unexpected polling settings")
            game=json.loads(path.with_suffix(".source.txt").read_bytes())
            hz=session["qpc_frequency"]
            if (game["hz"]!=hz or game["groups"]!=plan["calls"] or game["loops"]!=plan["loops"]
                    or session["config"]["preset"]!=plan["preset"]):
                raise ValueError("Producer or player changed")
            if game.get("plain",False)!=plan.get("plain",False):
                raise ValueError("Unexpected ReShade state")
            if stats["policy"] not in (0,5) and abs(stats["groups"]/stats["frames"]-plan["calls"])>.1:
                raise ValueError("Unexpected submission count per frame")
            r=summary(path,power,producer_ticks=game["ticks"])
            begin=session["qpc_window"][0]+(r["first_ms"]-session["wall_window_epoch_ms"][0])*hz/1000
            end=begin+r["seconds"]*hz
            ticks=game["ticks"]
            if not ticks[0]<=begin<end<=ticks[-1] or any(b<=a for a,b in zip(ticks,ticks[1:])):
                raise ValueError("Producer clock mismatch")
            times=[t for t in ticks if begin<=t<end]
            r["render_hz"]=len(times)/r["seconds"]
            r["render_gap"]=dist([(b-a)*1000/hz for a,b in zip(times,times[1:])])
            r["cooperative"]=stats
            handoff=session["async_handoff"]
            published=handoff["fresh_effects_published"]
            consumed=handoff["fresh_effects_consumed"]
            if not 0<=consumed<=published or not published:
                raise ValueError("Invalid worker handoff")
            r["consumed_pct"]=100*consumed/published
            key=f"{i}-{policy}"
            runs[key]=r
            print(key,"producer / source / fresh / W / mJ / age95 / gap95",
                  *(round(v,2) if v is not None else "-" for v in
                    (r["render_hz"],r["source_hz"],r["timed_fresh"]/r["seconds"],r["watts"]["SOC"],
                     r["timed_mj"],r["ms"].get("timed_fresh_age",{}).get("p95"),
                     r["ms"].get("display_gap",{}).get("p95"))),stats,flush=True)
    (folder/"summary.json").write_text(json.dumps(dict(installable=False,plan=plan,
        runs=runs,mirrored=mirrored_results(runs)),indent=2),encoding="utf8")
    (folder/"comparison.html").write_text(comparison_html(runs),encoding="utf8")


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument("--policies",nargs="+",choices=TRIALS,default=list(POLICIES))
    p.add_argument("--plain",action="store_true",help="Run off/local with no ReShade runtime loaded")
    p.add_argument("--once",action="store_true")
    p.add_argument("--calls",type=int,choices=(1,2,4,8,16,32),default=8)
    p.add_argument("--loops",type=int,choices=range(1,601),metavar="N",default=230)
    p.add_argument("--seconds",type=int,choices=range(10,61),metavar="S",default=15)
    p.add_argument("--report",type=Path)
    args=p.parse_args()
    if args.report:
        return report(args.report)
    if len(set(args.policies))!=len(args.policies):
        p.error("Duplicate policy")
    if args.plain and any(k.split("-")[0] not in ("local","off") for k in args.policies):
        p.error("Plain DX12 tests allow only off and local modes")
    args.preset="2x_320_384"
    out=ROOT/str(time.time_ns())
    out.mkdir(parents=True)
    def hashes():
        files={SOURCE.name:SOURCE}
        if not args.plain:
            files.update({name:LAB/name for name in ("ReShade64.dll","HexEn.addon64")})
        for policy in args.policies:
            mode=ROUTES.get(policy,"dx12")
            files[mode]=duel.executable(mode)
        return {name:hashlib.sha256(f.read_bytes()).hexdigest() for name,f in files.items()}
    binaries=hashes()
    from scripts.build_coop_addon import RUNTIME_SHA
    if not args.plain and (binaries["ReShade64.dll"]!=RUNTIME_SHA or {f.name for f in LAB.glob("*.addon*")}!={"HexEn.addon64"}):
        raise ValueError("Use the dedicated 6.9.1 lab with only HexEn.addon64")
    (out/"plan.json").write_text(json.dumps(dict(vars(args),hashes=binaries)),encoding="utf8")
    print(out.relative_to(duel.ROOT),flush=True)
    args.graphics=args.pid=None
    args.resize=args.verify=False
    duel.build_client(present_mode=True)
    env=duel.fc.sdk_htp_environment(duel.fc.resolve_runtime_sdk()[0])
    with duel.fc.device(),duel.power_samples(out,True) as power:
        for i in range(1 if args.once else 2):
            for policy in args.policies[::-1 if i else 1]:
                if hashes()!=binaries:
                    raise RuntimeError("Binary changed")
                mode=ROUTES.get(policy,"dx12")
                path=out/policy/f"{i}-{mode}.json"
                path.parent.mkdir(exist_ok=True)
                args.addon=policy
                duel.run(SOURCE,env,path,args,mode,power)
                stats=json.loads(path.read_bytes())["cooperative"]
                print(policy,stats,flush=True)
                max_cap = 5.0 if "-cap5" in policy else 3.8
                check_lease(stats,policy.split("-")[0],max_cap=max_cap)
    report(out)


if __name__=="__main__":
    main()
