"""Read large QHAS exports without materializing multiple gigabytes of JSON."""
import argparse
from collections import Counter, defaultdict
import csv
import hashlib
import json
import math
import mmap
from pathlib import Path
import re

from scripts import v81_profile as profile
from scripts.fidelity_control import q


def rows(blob, field):
    # QHAS schema 1 stores each table under its own "data" array. Restrict the
    # scan to a named table and decode individual objects, including nested lists.
    match=re.search(rb'"'+re.escape(field.encode())+rb'"\s*:\s*\{\s*"data"\s*:\s*\[',blob)
    q.require(match is not None,"Missing QHAS table "+field)
    pos=match.end()
    decoder=json.JSONDecoder()
    buf=""
    i=0
    comma=False
    while True:
        if len(buf)-i<32768 and pos<len(blob):
            end=min(pos+2**20,len(blob))
            while end<len(blob) and blob[end]&192==128:
                end+=1
            buf=buf[i:]+blob[pos:end].decode()
            pos=end
            i=0
        while i<len(buf) and buf[i].isspace():
            i+=1
        q.require(i<len(buf),"Truncated QHAS table")
        if buf[i]=="]":
            return
        if comma:
            q.require(buf[i]==",","Invalid QHAS separator")
            i+=1
            comma=False
            continue
        try:
            item,i=decoder.raw_decode(buf,i)
        except json.JSONDecodeError:
            if pos>=len(blob) or len(buf)-i>16*2**20:
                raise
            end=min(pos+2**20,len(blob))
            while end<len(blob) and blob[end]&192==128:
                end+=1
            buf=buf[i:]+blob[pos:end].decode()
            pos=end
            i=0
            continue
        q.require(isinstance(item,dict),"Invalid QHAS row")
        yield item
        comma=True


def coverage(intervals):
    """Union simultaneous work in each resource class, then measure intersections."""
    points=defaultdict(Counter)
    for name,spans in intervals.items():
        for start,end in spans:
            q.require(start<=end,"Backwards interval")
            points[start][name]+=1
            points[end][name]-=1
    q.require(points,"No trace spans")
    running=Counter()
    result=Counter()
    prev=min(points)
    for point in sorted(points):
        delta=point-prev
        active=sorted(k for k,n in running.items() if n>0)
        result["+".join(active) or "idle"]+=delta
        running.update(points[point])
        prev=point
    return dict(result)


def normalization_overlap(items):
    """Count simultaneous HVX workers for one source label only while it executes."""
    intervals=defaultdict(list)
    for tid,start,end in items:
        intervals[str(tid)].append((start,end))
    counts=Counter()
    for group,ticks in coverage(intervals).items():
        if group!="idle" and ticks:
            counts[len(group.split("+"))]+=ticks
    total=sum(counts.values())
    q.require(total>0,"Empty normalization")
    return dict(instances=len(items),workers=len(intervals),busy_cycles=total,
                mean_active=sum(n*t for n,t in counts.items())/total,parallel_cycles=dict(counts))


def _classify_role(source, qnn_op_type):
    if source in ("Input", "Output"):
        return "input_output"
    if re.search(r"_(qr1|qt1|qr2)$", source):
        return "q_pack"
    if re.search(r"_(kr1|kt1|kr2|k[01]_(?:Reshape|Transpose))$", source):
        return "k_pack"
    if re.search(r"_(vr1|vt1|vr2)$", source):
        return "v_pack"
    if source.endswith("_sc"):
        return "qk_matmul"
    if source.endswith("_pr"):
        return "softmax"
    if source.endswith("_at"):
        return "pv_matmul"
    if re.search(r"_(u1|u2|u3|scat\d*|uc\d*)$", source):
        return "attn_unpack"
    if qnn_op_type == "L2Norm" or re.search(r"_(qn\d*|kn\d*)$", source):
        return "qk_norm"
    if qnn_op_type == "Convert" or re.search(r"_(xin|xsk|yin|y16|w2u16|proju16|atr16|skc)$", source):
        return "convert_skip"
    if qnn_op_type == "Conv2d" or re.search(r"_(w1|w2|w23|act|proj|q_c|k_c|v_c|skhd|prhd)", source):
        return "ffn_conv"
    return "other"


def _classify_impl(htp_op, lane):
    if "ForceFormat_Crouton" in htp_op:
        return "force_crouton"
    if "ForceFormat_Flat" in htp_op:
        return "force_flat"
    if "Transpose" in htp_op:
        return "transpose_2d"
    if lane == "HMX":
        return "hmx_core"
    if lane == "HVX":
        return "hvx_prep"
    return "dma_other"


def _stall_breakdown(occupancy, ticks):
    hvx_only = sum(v for k, v in occupancy.items() if "HVX" in k and "HMX" not in k)
    hmx_only = sum(v for k, v in occupancy.items() if "HMX" in k and "HVX" not in k)
    hvx_hmx = sum(v for k, v in occupancy.items() if "HVX" in k and "HMX" in k)
    dma_only = occupancy.get("DMA", 0)
    idle = occupancy.get("idle", 0)
    return dict(
        HVX_only_pct=100 * hvx_only / ticks,
        HMX_only_pct=100 * hmx_only / ticks,
        HVX_HMX_overlap_pct=100 * hvx_hmx / ticks,
        DMA_only_pct=100 * dma_only / ticks,
        idle_pct=100 * idle / ticks,
    )


def width_proxy(dims):
    """Logical width heuristic, not a physical tile split counter."""
    return isinstance(dims,list) and len(dims)==4 and dims[2]>8 and dims[2]%32!=0


def aggregate(blob,graph):
    header=blob[:4096]
    match=re.search(rb'"model_id"\s*:\s*"([^"]+)"',header)
    q.require(match and match[1].decode()==graph,"Mismatched QHAS model")
    total,=rows(blob,"htp_overall_summary")
    resources=total["htp_resources"]["data"]
    lanes={row["tid"]:row["type"] for row in resources}
    op_types=list(rows(blob,"htp_op_types"))
    source_types=list(rows(blob,"qnn_op_types"))
    q.require(total["timeline_cycles"]>0 and op_types and source_types,"No compiled trace statistics")
    spans=defaultdict(list)
    groups=defaultdict(Counter)
    topology=Counter()
    norms=defaultdict(list)
    norm_shapes=defaultdict(Counter)
    norm_path=Counter()
    crouton_roles=defaultdict(lambda: defaultdict(Counter))
    hvx_pieces=defaultdict(lambda: dict(pieces=0,work=0,path=0,subrow_split=False,dims=Counter()))
    count=0
    width_work=0
    for r in rows(blob,"htp_op_instances"):
        count+=1
        lane=lanes[r["tid"]]
        start,length=r["start_cycle"],r["cycles"]
        if length:
            spans[lane].append((start,start+length))
        source,op=r["qnn_op"],r["htp_op"]
        # A source label is the reader's attribution, not an equivalence claim.
        if r["qnn_op_type"]=="L2Norm" and lane=="HVX" and "L2Norm" in op and length>0:
            norms[source].append((r["tid"],start,start+length))
            norm_path[source]+=r["num_dominant_path_cycles"]
            norm_shapes[source][str(r.get("dims"))]+=1
        role=_classify_role(source,r["qnn_op_type"])
        impl=_classify_impl(op,lane)
        bucket=crouton_roles[role][impl]
        bucket["instances"]+=1
        bucket["work"]+=length
        bucket["path"]+=r["num_dominant_path_cycles"]
        for field in ("vtcm_read","vtcm_write","dram_read","dram_write"):
            if field in r:
                bucket[field]+=r[field]
        if lane=="HVX" and length>0:
            wrec=hvx_pieces[(source,op)]
            wrec["pieces"]+=1
            wrec["work"]+=length
            wrec["path"]+=r["num_dominant_path_cycles"]
            dims=r.get("dims")
            if isinstance(dims,list) and len(dims)==4:
                wrec["dims"][str(dims)]+=1
                if width_proxy(dims):
                    wrec["subrow_split"]=True
                    width_work+=length
        k=(source,r["qnn_op_type"],op,lane)
        g=groups[k]
        g["instances"]+=1
        g["work"]+=length
        g["path"]+=r["num_dominant_path_cycles"]
        for field in ("dram_read","dram_write","vtcm_read","vtcm_write","fmt_change","ref_op"):
            if field in r:
                g[field]+=r[field]
        stable_source=re.sub(r"^(SystemService_\w+?)_[0-9a-fA-F]{6,}$",r"\1",source)
        signature=(stable_source,op,lane,r.get("dtype"),tuple(r.get("dims") or []),r.get("step_size"),
                   r.get("zero_offset"),len(r.get("input_nodes",[])))
        topology[signature]+=1
    q.require(count==total["htp_nodes"],"Incomplete operator list")
    intervals=coverage(spans)
    fingerprint=hashlib.sha256()
    for sig,n in sorted(topology.items(),key=lambda a:repr(a[0])):
        fingerprint.update(json.dumps([sig,n],separators=(",",":")).encode())
    stats={}
    for name,items in norms.items():
        active=normalization_overlap(items)
        stats[name]=dict(active,shapes=norm_shapes[name],path=norm_path[name])
    total_hvx_work=0
    weighted_wave=0.0
    subrow_work=0
    low_wave=[]
    for (source,op),wrec in hvx_pieces.items():
        pieces=wrec["pieces"]
        waves=math.ceil(pieces/8)
        eff=pieces/(8*waves)
        work=wrec["work"]
        total_hvx_work+=work
        weighted_wave+=eff*work
        if wrec["subrow_split"]:
            subrow_work+=work
        if eff<1.0:
            low_wave.append(dict(source=source,implementation=op,pieces=pieces,waves=waves,
                                 tail_lanes=pieces%8,wave_efficiency=eff,work=work,
                                 path=wrec["path"],subrow_split=wrec["subrow_split"],
                                 dims=dict(wrec["dims"])))
    low_wave.sort(key=lambda x:(-(1.0-x["wave_efficiency"])*x["work"],-x["work"]))
    roles_out={role:{impl:dict(vals) for impl,vals in impls.items()}
               for role,impls in sorted(crouton_roles.items())}
    dragonfly=dict(
        crouton_roles=roles_out,
        hvx_waves=dict(
            weighted_wave_efficiency=(weighted_wave/total_hvx_work) if total_hvx_work else 1.0,
            total_hvx_work_cycles=total_hvx_work,
            # Keep the original group-level flag for historical reports.
            width_proxy_work_pct=100*width_work/total_hvx_work if total_hvx_work else None,
            subrow_split_work_cycles=subrow_work,
            subrow_split_work_pct=(100*subrow_work/total_hvx_work) if total_hvx_work else 0.0,
            worst_wave_ops=low_wave[:12],
        ),
        stall_breakdown=_stall_breakdown(intervals,total["timeline_cycles"]),
    )
    summary=dict(overall=total,resource_union_cycles=intervals,types=op_types,norms=stats,
                 source_types=source_types,group_signature=fingerprint.hexdigest(),
                 dragonfly=dragonfly)
    return summary,groups


def summarize(folder):
    report=q.read(folder/"report.json")
    q.require(report["trace"] and report["usable"],"Need paired trace and positive counters")
    source="optrace/decoded_qnn_htp_analysis_summary.json"
    path=folder/source
    q.require(q.digest(path)==report["files"][source],"Changed QHAS artifact")
    with path.open("rb") as f,mmap.mmap(f.fileno(),0,access=mmap.ACCESS_READ) as raw:
        summary,groups=aggregate(raw,report["clean"]["name"])
    summary["key"]=report["key"]
    q.save(folder/"timeline.json",summary)
    with (folder/"attribution.csv").open("w",newline="",encoding="utf8") as f:
        writer=csv.writer(f)
        metrics=("instances","work","path","dram_read","dram_write","vtcm_read","vtcm_write","fmt_change","ref_op")
        writer.writerow(["source","type","implementation","lane",*metrics])
        for names,values in sorted(groups.items()):
            writer.writerow([*names,*[values.get(m) for m in metrics]])
    return summary


def norm_counters(summary,report):
    """Prefer measured L2 implementation path cycles when a matched trace exists."""
    q.require(summary["key"]==report["key"] and report["usable"] and report["trace"],
              "Expected a matching Optrace profile")
    return dict(usable=True,site_cycles={n:v["path"] or None for n,v in summary["norms"].items()})


def norm_changes(before, after):
    """Align by source label, leaving missing attribution unknown."""
    def delta(left, right, key):
        if left is None or right is None:
            return None
        return right[key] - left[key]

    changes = []
    for name in sorted(before.keys() | after.keys()):
        left, right = before.get(name), after.get(name)
        status = ("new label" if left is None else "missing label" if right is None else
                  "changed pieces" if left["shapes"] != right["shapes"] else "same pieces")
        changes.append(dict(source=name, status=status,
                            path_delta=delta(left, right, "path"),
                            busy_delta=delta(left, right, "busy_cycles"),
                            worker_delta=delta(left, right, "mean_active"),
                            instance_delta=delta(left, right, "instances")))
    return sorted(changes, key=lambda row: -abs(row["path_delta"] or 0))


def trace_report(paths,output,labels=None,*,overlap_by_key=None):
    """Generate a local comparison. Multiple implementations can correspond to each source op."""
    import html
    import os
    q.require(not labels or len(labels)==len(paths),"Supply one label per run")
    metrics=[]
    dragonfly_runs=[]
    table=[]
    concurrency=[]
    shapes=[]
    for index,p in enumerate(paths):
        summary=q.read(p/"timeline.json")
        report=q.read(p/"report.json")
        q.require(summary["key"]==report["key"],"Stale timeline")
        total=summary["overall"]
        occupancy=summary["resource_union_cycles"]
        ticks=total["timeline_cycles"]
        q.require(abs(sum(occupancy.values())-ticks)<=1,"Inconsistent timeline span")
        dims=report["clean"]["inputs"][0]["info"]["dimensions"]
        label=f"{index+1} · {dims[2]} × {dims[1]} O{report['clean']['blob']['optimizationLevel']}"
        if labels:
            label+=f" · {labels[index]}"
        concurrency.append(summary["norms"])
        shapes.append(dims)
        df=summary.get("dragonfly") or {}
        stalls=df.get("stall_breakdown") or _stall_breakdown(occupancy,ticks)
        roles=df.get("crouton_roles") or {}
        waves=df.get("hvx_waves") or {}
        if overlap_by_key is not None:
            audit=overlap_by_key[summary["key"]]
            q.require(audit["timeline"]==ticks and audit["binary"]==report["identity"]["binary"],
                      "Unmatched overlap report")
            waves=dict(waves,width_proxy_work_pct=audit["width_proxy_pct"])
        def _tax(role_names):
            return sum(roles.get(rn,{}).get(im,{}).get("path",0)
                       for rn in role_names for im in ("force_crouton","force_flat","transpose_2d"))
        data=dict(label=label,graph=report["clean"]["name"],timeline=ticks,
                  spill_MiB=report["clean"]["blob"]["spillFillBufferSize"]/2**20,
                  read_MiB=total["total_dram_read"]/2**20,write_MiB=total["total_dram_write"]/2**20,
                  idle_pct=stalls["idle_pct"],
                  HVX_mean_pct=sum(s["utilization"] for s in total["htp_resources"]["data"] if s["type"]=="HVX")/
                            sum(s["type"]=="HVX" for s in total["htp_resources"]["data"]),
                  HVX_only_pct=stalls["HVX_only_pct"],
                  HMX_only_pct=stalls["HMX_only_pct"],
                  HVX_HMX_overlap_pct=stalls["HVX_HMX_overlap_pct"],
                  HMX_pct=sum(100*v/ticks for k,v in occupancy.items() if "HMX" in k),
                  DMA_pct=sum(100*v/ticks for k,v in occupancy.items() if "DMA" in k),
                  DMA_only_pct=stalls["DMA_only_pct"],
                  wave_eff_pct=100*waves.get("weighted_wave_efficiency",1.0),
                  subrow_split_pct=waves.get("subrow_split_work_pct"),
                  width_proxy_pct=waves.get("width_proxy_work_pct"),
                  qk_layout_tax_pct=100*_tax(("k_pack","qk_matmul"))/ticks,
                  pv_layout_tax_pct=100*_tax(("v_pack","pv_matmul"))/ticks,
                  file=os.path.relpath(p/"optrace/decoded_qnn_htp_analysis_summary.html",output.parent).replace(os.sep,"/"))
        for typ in ("L2Norm","MatMul","Transpose"):
            row=next((r for r in summary["source_types"] if r["op"]==typ),None)
            data[typ+"_path_pct"]=None if not row else row["percent_dominant_path_cycles_htp_0"]
        if overlap_by_key is not None:
            for field in ("HVX_during_HMX","HVX_outside_HMX","eight_during_HMX_pct"):
                data[field]=audit[field]
        metrics.append(data)
        dragonfly_runs.append(dict(
            label=label,
            ticks=ticks,
            stalls=stalls,
            roles=roles,
            waves=waves,
            qk_tax=data["qk_layout_tax_pct"],
            pv_tax=data["pv_layout_tax_pct"],
        ))
        with (p/"attribution.csv").open(encoding="utf8") as f:
            for row in csv.DictReader(f):
                table.append([index,row["source"],row["implementation"],row["lane"],
                              *[int(row[k]) if row[k] else None for k in
                                ("instances","work","path","dram_read","dram_write")]])
    output.parent.mkdir(parents=True,exist_ok=True)
    q.save(output.with_suffix(".json"),metrics)
    with output.with_suffix(".csv").open("w",newline="",encoding="utf8") as f:
        writer=csv.DictWriter(f,fieldnames=list(metrics[0]))
        writer.writeheader()
        writer.writerows(metrics)
    def text(s):
        return html.escape(str(s))
    def number(x):
        if x is None: return "—"
        return f"{x:,.2f}" if isinstance(x,float) else text(x)
    rows_html=[]
    for k in metrics[0]:
        if k in ("label","file","graph"): continue
        rows_html.append("<tr><th>"+text(k.replace("_"," ").replace("pct","%"))+"</th>"+
                         "".join("<td>"+number(d[k])+"</td>" for d in metrics)+"</tr>")
    links="".join(f'<th><a href="{text(d["file"])}">{text(d["label"])}</a></th>' for d in metrics)
    def worker_table():
        names=sorted(set().union(*concurrency))
        rows=[]
        for name in names:
            cells=[]
            for run in concurrency:
                stat=run.get(name)
                if not stat:
                    cells.append("<td>—</td>")
                    continue
                active=stat["mean_active"]
                detail=", ".join(f"{n} × {shape}" for shape,n in sorted(stat["shapes"].items()))
                cells.append(f'<td title="{text(detail)}"><meter min="0" max="8" value="{active}"></meter> '
                             f'{active:.2f} / {stat["busy_cycles"]/1e6:.2f} / {stat["instances"]}</td>')
            rows.append("<tr><th>"+text(name)+"</th>"+"".join(cells)+"</tr>")
        return "".join(rows)
    def change_table():
        sections = []
        records = []
        for i, right in enumerate(concurrency[1:], 1):
            # Prefer a same-shape control. Across a height sweep use the preceding grid.
            j = next((k for k in range(i) if shapes[k] == shapes[i]), i - 1)
            rows = norm_changes(concurrency[j], right)
            records.extend(dict(before=j+1, after=i+1, **r) for r in rows)
            top = "".join("<tr><th>"+text(r["source"])+"</th><td>"+text(r["status"])+
                          f'</td><td>{r["worker_delta"]:+.2f}</td><td>{r["busy_delta"]/1e6:+.2f}</td>'
                          f'<td>{r["path_delta"]/1e6:+.2f}</td></tr>'
                          for r in rows[:6] if r["path_delta"] is not None)
            sections.append(f'<h3>{text(metrics[j]["label"])} → {text(metrics[i]["label"])}</h3>'
                            '<section><table><tr><th>Source</th><th>Compiled shapes</th><th>Workers</th>'
                            '<th>Busy Mcycles</th><th>Path Mcycles</th></tr>'+top+'</table></section>')
        if not records:
            return ""
        path = output.with_suffix(".norm.csv")
        with path.open("w",newline="",encoding="utf8") as f:
            writer=csv.DictWriter(f,fieldnames=list(records[0]))
            writer.writeheader()
            writer.writerows(records)
        return ('<h2>Largest Q/K path changes</h2><p>Later minus earlier, ranked by absolute change. '
                'Different grids also change the workload. Missing labels have no delta. '
                f'<a href="{text(path.name)}">All normalization deltas (CSV)</a></p>'+"".join(sections))
    def dragonfly_table():
        def role_impl_pct(run, role_names, impl_name):
            cyc=sum(run["roles"].get(rn,{}).get(impl_name,{}).get("path",0) for rn in role_names)
            return 100.0*cyc/max(run["ticks"],1)
        specs=[
            ("Q·Kᵀ layout share %", lambda r: r["qk_tax"]),
            ("P·V layout share %", lambda r: r["pv_tax"]),
            ("Q·Kᵀ Transpose.2D path %", lambda r: role_impl_pct(r,("k_pack","qk_matmul"),"transpose_2d")),
            ("P·V ForceFormat_Flat path %", lambda r: role_impl_pct(r,("v_pack","pv_matmul"),"force_flat")),
            ("P·V ForceFormat_Crouton path %", lambda r: role_impl_pct(r,("v_pack","pv_matmul"),"force_crouton")),
            ("HVX-only time %", lambda r: r["stalls"]["HVX_only_pct"]),
            ("HMX-only time %", lambda r: r["stalls"]["HMX_only_pct"]),
            ("HVX+HMX overlap %", lambda r: r["stalls"]["HVX_HMX_overlap_pct"]),
            ("DMA-only time %", lambda r: r["stalls"]["DMA_only_pct"]),
            ("8-HVX wave efficiency %", lambda r: 100.0*r["waves"].get("weighted_wave_efficiency",1.0)),
            ("Width proxy, grouped work %", lambda r: r["waves"].get("subrow_split_work_pct",0.0)),
            ("Width proxy, individual work %", lambda r: r["waves"].get("width_proxy_work_pct")),
        ]
        rows=[]
        for title,fn in specs:
            rows.append("<tr><th>"+text(title)+"</th>"+"".join("<td>"+number(fn(r))+"</td>" for r in dragonfly_runs)+"</tr>")
        return ('<h2>Dragonfly V81 hardware breakdown</h2>'
                '<p>Separates Q·Kᵀ vs P·V Crouton/Flat/Transpose.2D dominant-path shares, HVX/HMX/DMA execution overlap, '
                'and 8-HVX wave packing efficiency from the decoded QHAS timeline.</p>'
                '<section><table><tr><th>Hardware Metric</th>'+links+'</tr>'+"".join(rows)+'</table></section>')
    options="".join(f'<option value="{i}">{text(d["label"])}</option>' for i,d in enumerate(metrics))
    table.sort(key=lambda r:-(r[6] or 0))
    payload=json.dumps(table,separators=(",",":")).replace("<","\\u003c")
    output.write_text("""<!doctype html><html lang="en"><meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1"><title>HexEn · V81 execution</title>
<style>body{background:#0c141f;color:#dce8ef;max-width:1160px;margin:4% auto;padding:0 4%;font:16px/1.45 system-ui}
h1,h2{letter-spacing:-.035em}small,a{color:#70ebd3}p{max-width:84ch;color:#adc1d2}
table{border-collapse:collapse;width:100%;font:14px/1.35 Consolas,monospace;font-variant-numeric:tabular-nums}
th,td{text-align:right;padding:.48em;border-bottom:1px solid #253343}
th:first-child,td:first-child{text-align:left}tr:hover{background:#1d3145}
input,select{font:inherit;margin:5px;padding:.4em;background:#1d3145;color:white;border:1px solid #526b82}
section{overflow:auto}small{letter-spacing:.16em}#count{color:#eebe71}</style>
<small>HEXEN &nbsp; / &nbsp; SIGNED V81 &nbsp; / &nbsp; PRIVATE</small><h1>Compiled graph comparison</h1>
<p>One traced inference per graph. Column links open the Qualcomm analysis. Timeline units are cycles.
Spill is reserved capacity. Memory volumes are attributed by the reader and can include repeated transfers.
HVX is the mean worker utilization. DMA only counts time with no simultaneous HVX or HMX.</p>
<section><table><tr><th>Metric</th>"""+links+"</tr>"+"".join(rows_html)+"""</table></section>
"""+dragonfly_table()+change_table()+"""
<details><summary>Q/K normalization · simultaneous HVX workers</summary>
<p>Each cell shows mean active workers while executing / million busy cycles / compiled pieces.
Hover for compiled tensor shapes. Multiple labels may be active together. A dash means no matching records.</p>
<section><table><tr><th>Source</th>"""+links+"</tr>"+worker_table()+"""</table></section></details>
<h2>Where the work went</h2>
<p>Rows are grouped by source label, compiled implementation and lane, ordered by dominant path cycles.
Total work can overlap. Use clean replay to decide latency. A source name does not imply a one-to-one mapping.</p>
<label>Graph <select id="graph"><option value="">All</option>"""+options+"""</select></label>
<label>Filter <input id="search" placeholder="b70_kn0, L2Norm, @Fill"></label> <span id="count"></span>
<section><table><thead><tr><th>Graph</th><th>Source</th><th>Implementation</th><th>Lane</th><th>Count</th>
<th>Work</th><th>Path</th><th>Read B</th><th>Write B</th></tr></thead><tbody id="body"></tbody></table></section>
<script>const data="""+payload+""";
const byId=id=>document.getElementById(id);
function show(){
 const g=byId('graph').value,s=byId('search').value.toLowerCase();
 const rows=data.filter(r=>(!g||Number(g)===r[0])&&r.slice(1,4).join(' ').toLowerCase().includes(s));
 byId('count').textContent='Showing '+Math.min(rows.length,150)+' of '+rows.length;
 const b=byId('body'); b.replaceChildren();
 for(const row of rows.slice(0,150)){const tr=b.insertRow();row.forEach((v,i)=>{
 tr.insertCell().textContent=i===0?v+1:(v==null?'—':v.toLocaleString());});}
}
byId('graph').onchange=byId('search').oninput=show;show();</script></html>""",encoding="utf8")


def main():
    ap=argparse.ArgumentParser(description=__doc__)
    ap.add_argument("folder",type=Path,nargs="+",help="A run directory or the parent holding index.json")
    ap.add_argument("--html",type=Path,help="Optional private HTML, CSV and JSON comparison under results")
    ap.add_argument("--labels",nargs="+",help="Optional schedule names in run order")
    args=ap.parse_args()
    q.require(not args.labels or len(args.labels)==len(args.folder),"Supply one label per run")
    paths=[]
    for path in args.folder:
        if (path/"index.json").is_file():
            path=path/q.read(path/"index.json")["folder"]
        q.require(path.resolve().is_relative_to(profile.HOME.resolve()),"Expected a private profile run")
        paths.append(path)
        x=summarize(path)
        print(path.name,x["overall"]["htp_nodes"],x["resource_union_cycles"],flush=True)

    if args.html:
        q.require(args.html.suffix==".html" and args.html.resolve().is_relative_to(profile.HOME.resolve()),"Use a private .html path")
        trace_report(paths,args.html,args.labels)


if __name__=="__main__":
    main()
