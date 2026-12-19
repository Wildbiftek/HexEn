"""In-memory ARM64 NeuFlow timing on a generated, calibrated flow lab run."""

import argparse
import ctypes as c
import json
from pathlib import Path
import sys
from time import perf_counter

import numpy as np


def replay(home, arms):
    sys.path.insert(0, str(Path(__file__).resolve().parent))
    from flow_runtime import Trace, Renderer

    root = home.parent
    config = json.loads((home / "config.json").read_text())
    if config["model"] != "neu" or config["width"] != 384:
        raise ValueError("Expected a 384-wide NeuFlow benchmark")
    g = Trace(home)
    cases = json.loads((root / "cases.json").read_text())

    def session():
        lib = g.lib
        p = c.c_void_p
        lib.neu_open.argtypes = [c.c_wchar_p, p, p, c.c_int, c.c_int]
        lib.neu_open.restype = p
        lib.neu_pair.argtypes = [p, p, p, c.c_int, c.c_int, p, c.POINTER(c.c_double)]
        lib.neu_pair.restype = c.c_double
        lib.neu_close.argtypes = [p]
        lib.neu_close.restype = None
        renderer = Renderer(g, 384, 0)
        field = np.empty((256, 384, 5), np.float32)
        corr = c.c_double()
        try:
            for order, arm in enumerate(arms):
                net = lib.neu_open(
                    str(home), g.ctx, g.device, ("neon", "sme", "packed", "dual").index(arm), config["levels"]
                )
                if not net:
                    raise RuntimeError("Could not open native NeuFlow")
                data = []
                try:
                    for i, tag in enumerate(cases):
                        if tag == "calibrate" and i >= 2:
                            continue
                        a, b, t = [
                            np.fromfile(root / f"{i}-{j}.bgra", np.uint8).reshape(600, 960, 4)
                            for j in range(3)
                        ]
                        start = perf_counter()
                        htp = lib.neu_pair(
                            net, a.ctypes.data, b.ctypes.data, 960, 600, field.ctypes.data, c.byref(corr)
                        )
                        middle = perf_counter()
                        if not htp > 0:
                            raise RuntimeError("V81 call failed")
                        status = lib.flow_render(
                            renderer.handle,
                            None,
                            None,
                            None,
                            0,
                            a.ctypes.data,
                            b.ctypes.data,
                            field.ctypes.data,
                            renderer.out.ctypes.data,
                        )
                        end = perf_counter()
                        if status < 0 or not np.isfinite(field).all():
                            raise RuntimeError("Bad output")
                        if tag == "calibrate":
                            continue
                        ref = (
                            np.fromfile(home / f"float{i}.raw", "<f4").reshape(5, 256, 384).transpose(1, 2, 0)
                        )
                        mae = np.abs(renderer.out[:, :, :3].astype("f") - t[:, :, :3]).mean()
                        data.append(
                            dict(
                                tag=tag,
                                ms=(end - start) * 1000,
                                field_ms=(middle - start) * 1000,
                                htp_ms=htp,
                                corr_ms=corr.value,
                                mae=float(mae),
                                drift=float(abs(field[:, :, :4] - ref[:, :, :4]).mean()),
                            )
                        )
                finally:
                    lib.neu_close(net)
                (home / f"native-{order}-{arm}.json").write_text(json.dumps(data, indent=2))
                print(
                    arm,
                    {
                        key: round(float(np.median([r[key] for r in data])), 4)
                        for key in ("ms", "field_ms", "htp_ms", "corr_ms", "drift")
                    },
                    "RGB MAE",
                    round(float(np.mean([r["mae"] for r in data[:30]])), 4),
                    round(float(np.mean([r["mae"] for r in data[30:]])), 4) if len(data) > 30 else "-",
                    flush=True,
                )
        finally:
            renderer.close()

    g.session(root / "flow.dll", session)


if __name__ == "__main__":
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("home", type=Path)
    p.add_argument("arms", choices=("neon", "sme", "packed", "dual"), nargs="+")
    args = p.parse_args()
    replay(args.home.resolve(), args.arms)
