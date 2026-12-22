"""Validate diagnostic-only Qualcomm motion counters. Never read image data."""
SHADOW_MODES={"shadow-window":"dense","shadow-window-check":"fixtures","shadow":"coarse","shadow8":"dense","shadow-tile":"tile","shadow-check":"fixtures",
              "half-shadow":"dense","adaptive-shadow":"dense","shadow-audit":"audit"}

FIELDS=("frames","blocks","valid","unique","proposed","correct","native","supported",
        "agree","extra","conflict","missed","static","audited","confirmed","added","changed","cache_errors")


def shadow_stats(session, mode):
    expected={None:0,"coarse":1,"dense":2,"tile":3,"fixtures":4,"audit":5}[SHADOW_MODES.get(mode)]
    if session.get("vk_window",False)!=mode.startswith("shadow-window"):
        raise ValueError("Wrong Qualcomm search path")
    rows=session["hybrid"].get("shadow",[])
    if session.get("vk_shadow",0)!=expected:
        raise ValueError("Wrong shadow route")
    if not expected:
        if any(any(row) for row in rows):
            raise ValueError("Shadow active on control")
        return
    if len(rows)!=8 and not (expected!=4 and len(rows)==7):
        raise ValueError("Missing shadow diagnostics")
    # The initial game trial predates the dense confidence and HPM counters.
    # Accept those logs only on paths which did not need the missing fields.
    results=[]
    for i,row in enumerate(rows):
        if len(row)==13 and expected not in (3,5):
            row=[*row,0,0,0,0,0]
        if len(row)==17 and expected!=3:
            row=[*row,0]
        if len(row)!=len(FIELDS) or any(type(x)!=int or x<0 for x in row):
            raise ValueError("Malformed motion counters")
        if bool(i)!=(expected==4):
            if any(row):
                raise ValueError("Unexpected fixture data")
            continue
        (frames,blocks,valid,unique,proposed,correct,native,supported,agree,extra,conflict,
         missed,static,checked,confirmed,added,changed,cache_errors)=row
        if not (frames and blocks>=valid>0 and valid>=unique>=proposed>=supported==agree+extra+conflict
                and valid>=native==agree+conflict+missed and valid>=static and valid>=correct and not cache_errors
                and checked==(supported if expected in (3,5) else 0)
                and checked>=confirmed>=added+changed and added<=extra and changed<=conflict
                and confirmed-added-changed<=agree):
            raise ValueError(f"Inconsistent shadow counters {i} {row}")
        if i and (correct<valid*.99 or (i in (1,2,3,6,7) and correct!=valid)
                  or (i==1 and proposed!=valid) or (i in (2,3,4) and proposed)):
            raise ValueError(f"Motion fixture {i} failed {row}")
        results.append(dict(zip(FIELDS,row)))
    if sum(row["frames"] for row in results)!=session["hybrid"]["gpu_refinements"]:
        raise ValueError("Missing or duplicated shadow results")
    return results if expected==4 else results[0]
