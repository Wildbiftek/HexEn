"""Observe per-process Windows GPU nodes on isolated, offscreen test queues."""
import ctypes as ct
import json
import subprocess
import time
from scripts.preempt_lab import HOME, build_binaries, discover_vulkan_include


class Item(ct.Structure):
    _fields_ = [("instance", ct.c_wchar_p), ("status", ct.c_ulong), ("ticks", ct.c_longlong)]


def sample(pdh, query, counter, pid):
    if pdh.PdhCollectQueryData(query):
        raise RuntimeError("No GPU counters")
    size,count = ct.c_ulong(),ct.c_ulong()
    args = counter,0x400,ct.byref(size),ct.byref(count)
    pdh.PdhGetFormattedCounterArrayW(*args,None)
    buffer = ct.create_string_buffer(size.value)
    if pdh.PdhGetFormattedCounterArrayW(*args,buffer):
        return {}
    rows = ct.cast(buffer,ct.POINTER(Item))
    prefix=f"pid_{pid}_"
    return {rows[i].instance[len(prefix):]:rows[i].ticks for i in range(count.value)
            if rows[i].status in (0,1) and rows[i].instance.startswith(prefix)}


def main():
    folder=HOME/str(time.time_ns())
    folder.mkdir(parents=True)
    print(folder,flush=True)
    exe,_,vk=build_binaries(folder,discover_vulkan_include())
    if not vk:
        raise RuntimeError("Need Vulkan headers and glslang")
    pdh=ct.WinDLL("pdh")
    query,counter=ct.c_void_p(),ct.c_void_p()
    if pdh.PdhOpenQueryW(None,0,ct.byref(query)):
        raise RuntimeError("No PDH query")
    result={}
    try:
        if pdh.PdhAddEnglishCounterW(query,r"\GPU Engine(*)\Running Time",0,ct.byref(counter)):
            raise RuntimeError("No engine running time counter")
        for mode in ("dx12-gfx","dx12-compute","dx12-copy","vk-gfx","vk-async"):
            with subprocess.Popen([exe,"--mode",mode,"--seconds","4","--chunks","4","--depth","2"],
                                  stdout=subprocess.PIPE,creationflags=subprocess.CREATE_NO_WINDOW) as player:
                readings={}
                for i in range(10):
                    time.sleep(.36)
                    for key,t in sample(pdh,query,counter,player.pid).items():
                        readings.setdefault(key,[]).append(t)
                raw,_=player.communicate(timeout=30)
                if player.returncode:
                    raise RuntimeError(mode)
            stats=json.loads(raw.split(b"\n",1)[1])
            ms={k:round((v[-1]-v[0])/10000,2) for k,v in readings.items() if len(v)>=3 and v[-1]>v[0]}
            print(mode,ms,flush=True)
            result[mode]=dict(running_ms=ms,queue=stats.get("family"),samples=max(map(len,readings.values()),default=0))
        (folder/"engines.json").write_text(json.dumps(dict(installable=False,modes=result),indent=2))
        if not all(row["running_ms"] for row in result.values()):
            raise ValueError("Incomplete engine counters")
    finally:
        pdh.PdhCloseQuery(query)


if __name__=="__main__":
    main()
