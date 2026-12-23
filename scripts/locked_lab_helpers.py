"""Read-only system preflight, awake/power-throttling helpers, and EDID/CPU-set inspection for locked lab runs."""
from __future__ import annotations

from contextlib import contextmanager
import ctypes as ct
from ctypes import wintypes as wt
import json
import struct
import time
import winreg
from pathlib import Path
from typing import Any


ES_CONTINUOUS = 0x80000000
ES_SYSTEM_REQUIRED = 0x00000001
PROCESS_SET_INFORMATION = 0x0200
PROCESS_QUERY_LIMITED_INFORMATION = 0x1000
PROCESS_POWER_THROTTLING = 4
PROCESS_POWER_THROTTLING_CURRENT_VERSION = 1
PROCESS_POWER_THROTTLING_EXECUTION_SPEED = 0x1
PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION = 0x4


class _SYSTEM_POWER_STATUS(ct.Structure):
    _fields_ = [
        ("ACLineStatus", wt.BYTE),
        ("BatteryFlag", wt.BYTE),
        ("BatteryLifePercent", wt.BYTE),
        ("SystemStatusFlag", wt.BYTE),
        ("BatteryLifeTime", wt.DWORD),
        ("BatteryFullLifeTime", wt.DWORD),
    ]


class _PROCESS_POWER_THROTTLING_STATE(ct.Structure):
    _fields_ = [
        ("Version", wt.ULONG),
        ("ControlMask", wt.ULONG),
        ("StateMask", wt.ULONG),
    ]


@contextmanager
def keep_awake():
    """Hold ES_CONTINUOUS | ES_SYSTEM_REQUIRED for the scope of a locked run."""
    kernel32 = ct.WinDLL("kernel32", use_last_error=True)
    kernel32.SetThreadExecutionState.argtypes = [wt.DWORD]
    kernel32.SetThreadExecutionState.restype = wt.DWORD
    prev = kernel32.SetThreadExecutionState(ES_CONTINUOUS | ES_SYSTEM_REQUIRED)
    try:
        yield prev
    finally:
        kernel32.SetThreadExecutionState(ES_CONTINUOUS)


def disable_power_throttling(pid: int) -> dict[str, Any]:
    """Opt a lab process out of Windows EcoQoS/timer-resolution throttling without elevation."""
    kernel32 = ct.WinDLL("kernel32", use_last_error=True)
    kernel32.OpenProcess.argtypes = [wt.DWORD, wt.BOOL, wt.DWORD]
    kernel32.OpenProcess.restype = wt.HANDLE
    kernel32.SetProcessInformation.argtypes = [wt.HANDLE, ct.c_int, ct.c_void_p, wt.DWORD]
    kernel32.SetProcessInformation.restype = wt.BOOL
    kernel32.CloseHandle.argtypes = [wt.HANDLE]
    kernel32.CloseHandle.restype = wt.BOOL

    h = kernel32.OpenProcess(PROCESS_SET_INFORMATION | PROCESS_QUERY_LIMITED_INFORMATION, False, int(pid))
    if not h:
        return {"ok": False, "pid": int(pid), "stage": "OpenProcess", "err": ct.get_last_error()}
    try:
        state = _PROCESS_POWER_THROTTLING_STATE(
            Version=PROCESS_POWER_THROTTLING_CURRENT_VERSION,
            ControlMask=PROCESS_POWER_THROTTLING_EXECUTION_SPEED | PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION,
            StateMask=0,
        )
        ok = bool(kernel32.SetProcessInformation(h, PROCESS_POWER_THROTTLING, ct.byref(state), ct.sizeof(state)))
        return {"ok": ok, "pid": int(pid), "err": 0 if ok else ct.get_last_error()}
    finally:
        kernel32.CloseHandle(h)


def read_power_status() -> dict[str, Any]:
    kernel32 = ct.WinDLL("kernel32", use_last_error=True)
    sps = _SYSTEM_POWER_STATUS()
    if not kernel32.GetSystemPowerStatus(ct.byref(sps)):
        return {"ok": False, "err": ct.get_last_error()}
    return {
        "ok": True,
        "ac_online": sps.ACLineStatus == 1,
        "ac_line_status": int(sps.ACLineStatus),
        "battery_flag": int(sps.BatteryFlag),
        "battery_percent": None if sps.BatteryLifePercent == 255 else int(sps.BatteryLifePercent),
        "battery_saver": bool(sps.SystemStatusFlag),
    }


def read_input_desktop() -> dict[str, Any]:
    user32 = ct.WinDLL("user32", use_last_error=True)
    user32.OpenInputDesktop.argtypes = [wt.DWORD, wt.BOOL, wt.DWORD]
    user32.OpenInputDesktop.restype = wt.HANDLE
    user32.GetUserObjectInformationW.argtypes = [wt.HANDLE, ct.c_int, ct.c_void_p, wt.DWORD, ct.POINTER(wt.DWORD)]
    user32.GetUserObjectInformationW.restype = wt.BOOL
    user32.CloseDesktop.argtypes = [wt.HANDLE]
    user32.CloseDesktop.restype = wt.BOOL

    DESKTOP_READOBJECTS = 0x0001
    UOI_NAME = 2
    h = user32.OpenInputDesktop(0, False, DESKTOP_READOBJECTS)
    if not h:
        err = ct.get_last_error()
        return {
            "accessible": False,
            "name": "Winlogon_or_secure" if err == 5 else None,
            "err": err,
        }
    try:
        buf = ct.create_unicode_buffer(256)
        needed = wt.DWORD(0)
        ok = user32.GetUserObjectInformationW(h, UOI_NAME, buf, ct.sizeof(buf), ct.byref(needed))
        name = buf.value if ok else None
        return {"accessible": True, "name": name, "err": 0 if ok else ct.get_last_error()}
    finally:
        user32.CloseDesktop(h)


def _decode_edid(raw: bytes) -> dict[str, Any]:
    info: dict[str, Any] = {
        "length": len(raw),
        "valid_header": raw[:8] == b"\x00\xff\xff\xff\xff\xff\xff\x00",
        "detailed_modes": [],
        "range_limits": None,
        "display_name": None,
        "cta_blocks": [],
        "displayid_adaptive_sync": [],
    }
    if len(raw) < 128 or not info["valid_header"]:
        return info
    mfg_raw = struct.unpack_from(">H", raw, 8)[0]
    mfg = "".join(chr(((mfg_raw >> shift) & 0x1F) + 64) for shift in (10, 5, 0))
    info["manufacturer"] = mfg
    info["product_code"] = f"0x{struct.unpack_from('<H', raw, 10)[0]:04X}"
    info["extensions"] = raw[126]

    # Four 18-byte descriptor blocks at offsets 54, 72, 90, 108
    for off in (54, 72, 90, 108):
        blk = raw[off:off + 18]
        pclk_10khz = struct.unpack_from("<H", blk, 0)[0]
        if pclk_10khz > 0:
            h_active = blk[2] | ((blk[4] & 0xF0) << 4)
            h_blank = blk[3] | ((blk[4] & 0x0F) << 8)
            v_active = blk[5] | ((blk[7] & 0xF0) << 4)
            v_blank = blk[6] | ((blk[7] & 0x0F) << 8)
            ht = h_active + h_blank
            vt = v_active + v_blank
            hz = (pclk_10khz * 10000.0) / (ht * vt) if ht > 0 and vt > 0 else 0.0
            info["detailed_modes"].append({
                "width": h_active,
                "height": v_active,
                "pixel_clock_mhz": round(pclk_10khz * 0.01, 3),
                "h_total": ht,
                "v_total": vt,
                "refresh_hz": round(hz, 3),
            })
        elif blk[0] == 0 and blk[1] == 0 and blk[2] == 0:
            tag = blk[3]
            if tag == 0xFD:
                flags = blk[4]
                min_v = blk[5] + (255 if (flags & 0x01) else 0)
                max_v = blk[6] + (255 if (flags & 0x02) else 0)
                min_h = blk[7] + (255 if (flags & 0x04) else 0)
                max_h = blk[8] + (255 if (flags & 0x08) else 0)
                max_pclk_mhz = blk[9] * 10
                info["range_limits"] = {
                    "min_vfreq_hz": min_v,
                    "max_vfreq_hz": max_v,
                    "min_hfreq_khz": min_h,
                    "max_hfreq_khz": max_h,
                    "max_pclk_mhz": max_pclk_mhz,
                    "timing_flag_byte": f"0x{blk[10]:02X}",
                    "continuous_frequency": blk[10] == 0x01 or blk[10] == 0x04,
                }
            elif tag == 0xFC:
                info["display_name"] = blk[5:18].decode("ascii", errors="ignore").strip("\r\n\x00 ")

    ext_count = min(raw[126], (len(raw) - 128) // 128)
    for e in range(ext_count):
        blk = raw[128 + e * 128:128 + (e + 1) * 128]
        etag = blk[0]
        if etag == 0x02:  # CTA-861
            dtd_off = blk[2]
            pos = 4
            while pos < min(dtd_off, 127):
                hdr = blk[pos]
                t = (hdr >> 5) & 0x07
                dlen = hdr & 0x1F
                payload = blk[pos + 1:pos + 1 + dlen]
                entry: dict[str, Any] = {"tag": t, "len": dlen}
                if t == 3 and len(payload) >= 3:
                    oui = f"{payload[2]:02X}-{payload[1]:02X}-{payload[0]:02X}"
                    entry["ieee_oui"] = oui
                    if oui == "00-00-1A" and len(payload) >= 8:  # AMD FreeSync VSDB
                        entry["freesync_min_hz"] = payload[6]
                        entry["freesync_max_hz"] = payload[7]
                elif t == 7 and len(payload) >= 1:
                    entry["extended_tag"] = f"0x{payload[0]:02X}"
                info["cta_blocks"].append(entry)
                pos += 1 + dlen
        elif etag == 0x70:  # DisplayID
            info["cta_blocks"].append({"extension_tag": "0x70_DisplayID", "version": f"0x{blk[1]:02X}", "bytes": blk[:16].hex()})
            # Scan DisplayID data blocks (version 2.x starts at offset 5)
            pos = 5
            end = min(127, 5 + blk[2])
            while pos + 3 <= end:
                btag = blk[pos]
                brev = blk[pos + 1]
                blen = blk[pos + 2]
                payload = blk[pos + 3:pos + 3 + blen]
                if btag in (0x2B, 0x25):  # Adaptive Sync or Display Parameters / Interface
                    info["displayid_adaptive_sync"].append({"tag": f"0x{btag:02X}", "rev": brev, "hex": payload.hex()})
                pos += 3 + blen
    return info


def read_display_edids() -> list[dict[str, Any]]:
    results: list[dict[str, Any]] = []
    root_path = r"SYSTEM\CurrentControlSet\Enum\DISPLAY"
    with winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE, root_path, 0, winreg.KEY_READ) as root:
        i = 0
        while True:
            try:
                panel = winreg.EnumKey(root, i)
                i += 1
            except OSError:
                break
            with winreg.OpenKey(root, panel, 0, winreg.KEY_READ) as pkey:
                j = 0
                while True:
                    try:
                        inst = winreg.EnumKey(pkey, j)
                        j += 1
                    except OSError:
                        break
                    try:
                        with winreg.OpenKey(pkey, inst + r"\Device Parameters", 0, winreg.KEY_READ) as dp:
                            val, _ = winreg.QueryValueEx(dp, "EDID")
                            decoded = _decode_edid(bytes(val))
                            decoded["registry_key"] = f"{panel}\\{inst}"
                            results.append(decoded)
                    except OSError:
                        pass
    return results


def read_cpu_sets() -> list[dict[str, Any]]:
    """Read real ARM64/Windows CPU Set layout via GetSystemCpuSetInformation."""
    kernel32 = ct.WinDLL("kernel32", use_last_error=True)
    kernel32.GetSystemCpuSetInformation.argtypes = [ct.c_void_p, wt.ULONG, ct.POINTER(wt.ULONG), wt.HANDLE, wt.ULONG]
    kernel32.GetSystemCpuSetInformation.restype = wt.BOOL

    need = wt.ULONG(0)
    kernel32.GetSystemCpuSetInformation(None, 0, ct.byref(need), None, 0)
    if need.value == 0:
        return []
    buf = (ct.c_ubyte * need.value)()
    if not kernel32.GetSystemCpuSetInformation(buf, need.value, ct.byref(need), None, 0):
        raise OSError(ct.get_last_error(), "GetSystemCpuSetInformation failed")

    raw = bytes(buf[:need.value])
    cpus: list[dict[str, Any]] = []
    off = 0
    while off + 32 <= len(raw):
        size, typ = struct.unpack_from("<II", raw, off)
        if size < 32:
            break
        if typ == 0:
            cid, group, lpi, core_idx, llc_idx, numa_idx, eff_cls, sched_cls = (
                struct.unpack_from("<I", raw, off + 8)[0],
                struct.unpack_from("<H", raw, off + 12)[0],
                raw[off + 14],
                raw[off + 15],
                raw[off + 16],
                raw[off + 17],
                raw[off + 18],
                raw[off + 20],
            )
            cpus.append({
                "id": cid,
                "id_hex": f"0x{cid:08x}",
                "group": group,
                "logical_index": lpi,
                "core_index": core_idx,
                "llc_index": llc_idx,
                "numa_index": numa_idx,
                "efficiency_class": eff_cls,
                "scheduling_class": sched_cls,
            })
        off += size
    return cpus


if __name__ == "__main__":
    print(json.dumps({
        "power_status": read_power_status(),
        "input_desktop": read_input_desktop(),
        "edids": read_display_edids(),
        "cpu_sets": read_cpu_sets(),
        "ts_epoch_ms": int(time.time() * 1000),
    }, indent=2))
