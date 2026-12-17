"""Diagnostic-only confirmation for a previously compiled two-stage A512 context."""
import argparse
from pathlib import Path
import re

from scripts import pace_qk as study, fidelity_player as player
from scripts.fidelity_control import q, key, graph_key, ready


def confirm(build_key,data):
    q.require(re.fullmatch("[0-9a-f]{20}",build_key),"Expected private build key")
    base,src=study.decoder_study.source(288)
    trial=study.HOME/"288/exit"/build_key
    contract=q.read(trial/"contract.json")
    meta=contract["meta"]
    q.require(ready(trial,key(meta)) and meta["arm"]=="exit" and meta["source"]==graph_key(src)
              and [s["last"] for s in contract["stages"].values()]==["b69_end","b70_end"],
              "Invalid exit candidate")
    cfg=q.read(trial/"session.json")
    q.require([g["name"] for g in cfg["graphs"]]==["part0","part1"] and
              all(g["graph_options"]==dict(dlbc=True,opt_level=3) for g in cfg["graphs"]),
              "Expected two O3 graphs")
    player.validate_split(data)
    homes={"stock":base,"exit":trial}
    inputs=[p for scene in data["validation"].values() for p in scene][:4]
    q.require(len(inputs)==4,"Need four input frames")
    result=study.gap_replay.compare_contexts(288,homes,inputs,128,8,study.HOME/"confirmation")
    scores=study.dragonfly_study.score_tournament(result,homes,"stock")
    home=study.HOME/"confirmation"/result["key"][:20]
    q.save(home/"comparison.json",scores)
    print("Confirmation",home.name,scores["exit"],flush=True)
    return scores["exit"]["decision"]=="diagnostic pass only"


if __name__=="__main__":
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("key")
    parser.add_argument("--frames-list",type=Path,default=study.g.c.ROOT/"results/npu_main/unique.txt")
    args=parser.parse_args()
    raise SystemExit(0 if confirm(args.key,player.split(args.frames_list)) else 1)
