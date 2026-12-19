"""Opt-in Windows WDDM node-zero clock sampling. Values are in Hz."""
from contextlib import contextmanager
import ctypes as ct
from ctypes import c_uint32 as U, c_uint64 as Q
import json
import threading


# Windows SDK d3dkmthk.h. Some drivers expect the 56-byte node query,
# others include a final reserved UINT64. Never treat zero as a clock.
class Adapter(ct.Structure):
    _fields_ = [("handle", U), ("low", U), ("high", ct.c_int32), ("sources", U), ("flags", U)]


class Adapters(ct.Structure):
    _fields_ = [("count", U), ("entries", Adapter * 16)]


class Query(ct.Structure):
    _fields_ = [("handle", U), ("what", U), ("data", ct.c_void_p), ("size", U)]


class Node(ct.Structure):
    _fields_ = [("ordinal", U), ("index", U), ("frequency", Q), ("maximum", Q),
                ("oc", Q), ("voltage", U * 3), ("latency", Q)]


class ExtendedNode(Node):
    _fields_ = [("reserved", Q)]


def read_node(gdi, handle, data):
    query = Query(handle, 61, ct.addressof(data), ct.sizeof(data))
    if gdi.D3DKMTQueryAdapterInfo(ct.byref(query)) == 0:
        return data.frequency, data.maximum
    return None


@contextmanager
def clock_samples(path, enabled, period=.05):
    """Sample outside the player. Close every adapter even after a failed run."""
    if not enabled:
        yield
        return
    if not .02 <= period <= 1:
        raise ValueError("Use a clock sampling period between 20 ms and 1 second")
    gdi = ct.WinDLL("gdi32")
    kernel = ct.WinDLL("kernel32")
    tick = Q()
    hz = Q()
    kernel.QueryPerformanceFrequency(ct.byref(hz))
    adapters = Adapters()
    if gdi.D3DKMTEnumAdapters(ct.byref(adapters)) != 0:
        raise RuntimeError("Windows adapter enumeration failed")
    readings = []
    stop = threading.Event()
    sources = []
    try:
        for item in adapters.entries[:adapters.count]:
            for node in (Node(), ExtendedNode()):
                check = read_node(gdi, item.handle, node)
                if check and check[1]:
                    sources.append((item, node))
                    break
        if not sources:
            raise RuntimeError("No adapter reports WDDM node 0 clock data")

        def sample():
            while not stop.is_set():
                for item, node in sources:
                    kernel.QueryPerformanceCounter(ct.byref(tick))
                    begin = tick.value
                    values = read_node(gdi, item.handle, node)
                    kernel.QueryPerformanceCounter(ct.byref(tick))
                    if values and values[0] > 0:
                        readings.append([begin, tick.value, item.low, item.high, *values])
                if len(readings) >= 200000:
                    break
                stop.wait(period)

        thread = threading.Thread(target=sample, name="WDDM node clock", daemon=True)
        thread.start()
        try:
            yield
        finally:
            stop.set()
            thread.join()
            path.write_text(json.dumps(dict(qpc_frequency=hz.value, period=period,
                            columns=["start", "end", "low", "high", "hz", "max_hz"],
                            rows=readings)), encoding="ascii")
    finally:
        for item in adapters.entries[:adapters.count]:
            gdi.D3DKMTCloseAdapter(ct.byref(U(item.handle)))
    if not readings:
        raise RuntimeError("No positive clock samples")
