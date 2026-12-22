"""Standalone, data-only DLSS 5 (preset-a & preset-b) weight loader/extractor & synthetic calibration generator.

Allows public users to supply their own NVIDIA `nvngx_dlssnr.dll` (or a `.zip` containing it,
or an already-extracted `manifest.json` + `model/stage-*.bin` directory) without ever loading
or executing the DLL and without requiring any private repo assets or git submodules.

Only reads static PE resource bytes (`WEIGHTS_HT` for 71-block preset-a, or
`WEIGHTS_CC_SMALL_FP8` for 31-block preset-b) and strictly validates the exact binary layout
before decoding.
"""
from __future__ import annotations

import hashlib
import json
from pathlib import Path
import re
import struct
import sys
import warnings
import zipfile
import numpy as np
from PIL import Image

from nrprobe import offline as o
from nrprobe.assets import IDENTITIES, StageView, expected_sizes
from nrprobe.image_features import decode_lift


KNOWN_WEIGHT_RESOURCE_SHA256: dict[str, dict[str, str]] = {
    "preset-b": {
        "f743e8eb320f42bc9bdc992ee2bf51f7bb7c8688ced4ecf5ce6807ec4eef7962": "310.9.16.0",
    },
    "preset-a": {},
}


class DLSS5FormatError(ValueError):
    """Raised when a user-supplied DLSS 5 DLL or weight directory fails structural validation."""


def _checked(data: bytes | memoryview, offset: int, size: int) -> memoryview:
    if offset < 0 or size < 0 or offset + size > len(data):
        raise DLSS5FormatError(f"out of bounds read: offset={offset:#x}, size={size}, len={len(data)}")
    return memoryview(data)[offset:offset + size]


def _unpack(fmt: str, data: bytes | memoryview, offset: int):
    return struct.unpack(fmt, _checked(data, offset, struct.calcsize(fmt)))


def _sha256(data: bytes | memoryview) -> str:
    return hashlib.sha256(data).hexdigest()


class StaticPEReader:
    """Minimal data-only PE32+ resource parser (never executes or loads code)."""

    MAX_RESOURCE_ENTRIES = 4096

    def __init__(self, data: bytes):
        self.data = data
        if bytes(_checked(data, 0, 2)) != b"MZ":
            raise DLSS5FormatError("Input is not a valid Windows PE/DLL file (missing MZ header).")
        (pe_off,) = _unpack("<I", data, 0x3C)
        if bytes(_checked(data, pe_off, 4)) != b"PE\0\0":
            raise DLSS5FormatError("Invalid PE signature.")
        self.machine, sec_count = _unpack("<HH", data, pe_off + 4)
        (opt_size,) = _unpack("<H", data, pe_off + 20)
        opt = pe_off + 24
        (magic,) = _unpack("<H", data, opt)
        if magic != 0x20B or opt_size < 144:
            raise DLSS5FormatError("Expected 64-bit PE32+ nvngx_dlssnr.dll.")
        self.resource_rva, self.resource_size = _unpack("<II", data, opt + 128)
        self.sections: list[dict] = []
        for i in range(sec_count):
            o_sec = opt + opt_size + 40 * i
            name = bytes(_checked(data, o_sec, 8)).rstrip(b"\0").decode("ascii", errors="replace")
            vs, va, raw_sz, raw_off = _unpack("<IIII", data, o_sec + 8)
            _checked(data, raw_off, raw_sz)
            self.sections.append(
                dict(name=name, rva=va, virtual_size=vs, file_offset=raw_off, file_size=raw_sz)
            )

    def rva_to_offset(self, rva: int, size: int = 1) -> int:
        for s in self.sections:
            delta = rva - s["rva"]
            if 0 <= delta and delta + size <= s["file_size"]:
                return s["file_offset"] + delta
        raise DLSS5FormatError(f"PE RVA {rva:#x} (size={size}) not backed by any section.")

    def list_resources(self, *, max_entries: int = MAX_RESOURCE_ENTRIES) -> list[dict]:
        if not self.resource_rva or not self.resource_size:
            return []
        root_off = self.rva_to_offset(self.resource_rva, self.resource_size)
        tree = _checked(self.data, root_off, self.resource_size)
        out: list[dict] = []
        active: set[int] = set()
        visited_entries = 0

        def walk(rel: int, path: list[str]) -> None:
            nonlocal visited_entries
            if rel in active or len(path) > 8:
                raise DLSS5FormatError("Malformed cyclic PE resource directory.")
            active.add(rel)
            named, by_id = _unpack("<HH", tree, rel + 12)
            total_entries = named + by_id
            if visited_entries + total_entries > max_entries:
                raise DLSS5FormatError(
                    f"PE resource directory entry limit exceeded ({max_entries} max entries)."
                )
            for i in range(total_entries):
                visited_entries += 1
                if visited_entries > max_entries:
                    raise DLSS5FormatError(
                        f"PE resource directory entry limit exceeded ({max_entries} max entries)."
                    )
                name_val, child = _unpack("<II", tree, rel + 16 + 8 * i)
                if name_val & 0x80000000:
                    off = name_val & 0x7FFFFFFF
                    (n_chars,) = _unpack("<H", tree, off)
                    label = bytes(_checked(tree, off + 2, n_chars * 2)).decode("utf-16le", errors="replace")
                else:
                    label = str(name_val)
                if child & 0x80000000:
                    walk(child & 0x7FFFFFFF, path + [label])
                else:
                    rva, size, codepage, _ = _unpack("<IIII", tree, child)
                    file_off = self.rva_to_offset(rva, size)
                    out.append(
                        dict(
                            path=path + [label],
                            rva=rva,
                            file_offset=file_off,
                            size=size,
                            codepage=codepage,
                        )
                    )
            active.remove(rel)

        walk(0, [])
        return out


def parse_weight_envelope(blob: memoryview | bytes) -> list[dict]:
    """Parse NVIDIA NGX Neural Rendering serialized weight envelope."""
    (total,) = _unpack("<Q", blob, 0)
    if total != len(blob):
        raise DLSS5FormatError(f"Weight envelope size mismatch: header={total}, resource={len(blob)}")
    p = 8
    records: list[dict] = []
    seen: set[str] = set()
    while p < total:
        (name_len,) = _unpack("<Q", blob, p)
        p += 8
        if not (0 < name_len <= 4096):
            raise DLSS5FormatError(f"Invalid tensor name length: {name_len}")
        try:
            name = bytes(_checked(blob, p, name_len)).decode("utf-8")
        except UnicodeDecodeError as exc:
            raise DLSS5FormatError("Non-UTF-8 tensor name in weight envelope") from exc
        if name in seen:
            raise DLSS5FormatError(f"Duplicate tensor name: {name}")
        seen.add(name)
        p += name_len

        (outer_sz,) = _unpack("<Q", blob, p)
        p += 8
        body = _checked(blob, p, outer_sz)
        inner_sz, raw_sz, device_id = _unpack("<QQI", body, 0)
        if inner_sz != outer_sz:
            raise DLSS5FormatError(f"{name}: inner/outer serialized sizes disagree ({inner_sz} != {outer_sz})")
        if raw_sz == 0 or device_id not in (0, 1):
            raise DLSS5FormatError(f"{name}: empty payload or unsupported device_id={device_id}")
        _checked(body, 20, raw_sz)
        type_id, layout_id, ndim = _unpack("<IIQ", body, 20 + raw_sz)
        if ndim > 32:
            raise DLSS5FormatError(f"{name}: implausible ndim={ndim}")
        shape = list(_unpack("<" + "I" * ndim, body, 36 + raw_sz))
        if 36 + raw_sz + 4 * ndim != inner_sz:
            raise DLSS5FormatError(f"{name}: trailing or missing metadata in record")
        records.append(
            dict(
                name=name,
                payload_offset=p + 20,
                payload_size=raw_sz,
                device_id=device_id,
                type_id=type_id,
                layout_id=layout_id,
                storage_shape=shape,
            )
        )
        p += outer_sz
    if p != total:
        raise DLSS5FormatError("Weight envelope did not terminate at exact resource boundary.")
    return records


class MemoryTensorView:
    """In-memory StageView-compatible accessor backed directly by validated PE resource slices."""

    def __init__(self, tensors: dict[str, memoryview], meta: dict):
        self.tensors = tensors
        self.meta = meta

    def tensor(self, block: int, layer: int = 0, parameter: str = "layer") -> memoryview:
        return self.tensors[f"block{block}.layer{layer}.{parameter}"]


def _read_dll_bytes(path: Path) -> tuple[bytes, str]:
    if path.is_dir():
        cand = path / "nvngx_dlssnr.dll"
        if not cand.exists():
            matches = [p for p in path.iterdir() if p.is_file() and p.name.lower() == "nvngx_dlssnr.dll"]
            if not matches:
                raise DLSS5FormatError(f"Directory {path} contains neither manifest.json nor nvngx_dlssnr.dll.")
            cand = matches[0]
        path = cand
    if zipfile.is_zipfile(path):
        with zipfile.ZipFile(path) as zf:
            matches = [info for info in zf.infolist() if Path(info.filename).name.lower() == "nvngx_dlssnr.dll"]
            if len(matches) != 1:
                raise DLSS5FormatError(f"Expected exactly 1 nvngx_dlssnr.dll inside {path.name}, found {len(matches)}.")
            if matches[0].file_size > 1024 ** 3:
                raise DLSS5FormatError("DLL inside zip exceeds 1 GiB safety limit.")
            return zf.read(matches[0]), f"{path.name}!{matches[0].filename}"
    return path.read_bytes(), path.name


def normalize_preset(preset: str) -> str:
    p = preset.strip().lower()
    if p in ("auto",):
        return "auto"
    if p in ("a", "preset-a", "preset_a", "preseta", "weights_ht"):
        return "preset-a"
    if p in ("b", "preset-b", "preset_b", "presetb", "weights_cc_small_fp8"):
        return "preset-b"
    raise DLSS5FormatError(f"Unknown DLSS 5 preset '{preset}'. Expected 'auto', 'preset-a', or 'preset-b'.")


def list_pe_dlss5_presets(resources: list[dict]) -> dict[str, dict]:
    """Return mapping of detected DLSS 5 presets ('preset-a', 'preset-b') -> PE resource entry."""
    found: dict[str, dict] = {}
    for preset_key in ("preset-b", "preset-a"):
        rname = IDENTITIES[preset_key]["resource"]
        matches = [r for r in resources if rname in r["path"]]
        if len(matches) == 1:
            found[preset_key] = matches[0]
    return found


def validate_dlss5_resource_blob(
    blob: memoryview | bytes, resolved_preset: str
) -> tuple[list[dict], dict[str, memoryview], list[list[tuple[int, int, str, dict]]]]:
    """Parse and strictly validate a raw DLSS 5 weight resource envelope against IDENTITIES/expected_sizes."""
    ident = IDENTITIES[resolved_preset]
    res_name = ident["resource"]
    try:
        records = parse_weight_envelope(blob)
    except DLSS5FormatError as exc:
        raise DLSS5FormatError(
            f"Layout validation failed for {res_name} ({resolved_preset}): {exc}. "
            "This DLL may use a newer/different network topology."
        ) from exc
    expected = expected_sizes(resolved_preset)
    if len(records) != len(expected):
        raise DLSS5FormatError(
            f"Tensor count mismatch in {res_name}: got {len(records)}, expected {len(expected)} "
            f"({ident['blocks']}-block {resolved_preset}). This DLL may use a newer/different network topology."
        )

    tensors: dict[str, memoryview] = {}
    grouped: list[list[tuple[int, int, str, dict]]] = [[] for _ in ident["ends"]]
    for r in records:
        name = r["name"]
        m = re.fullmatch(r"block(\d+)\.layer(\d+)\.(layer|blend_scale)", name)
        if not m or name not in expected:
            raise DLSS5FormatError(
                f"Unexpected tensor name '{name}' for {resolved_preset}. "
                "This DLL may use a newer/different network topology."
            )
        b_idx, l_idx, param = int(m[1]), int(m[2]), m[3]
        if r["payload_size"] != expected[name]:
            raise DLSS5FormatError(
                f"Tensor '{name}' size mismatch: got {r['payload_size']} bytes, expected {expected[name]} bytes. "
                "This DLL may use a newer/different network topology."
            )
        if r["device_id"] != 1 or r["type_id"] != 0 or r["layout_id"] != 0 or (r["payload_size"] % 2) != 0:
            raise DLSS5FormatError(
                f"Unsupported tensor encoding on '{name}': device={r['device_id']} type={r['type_id']} layout={r['layout_id']}. "
                "This DLL may use a newer/different network topology."
            )
        tensors[name] = _checked(blob, r["payload_offset"], r["payload_size"])
        stage_i = next(i for i, end in enumerate(ident["ends"]) if b_idx <= end)
        grouped[stage_i].append((b_idx, l_idx, param, r))

    if set(tensors.keys()) != set(expected.keys()):
        raise DLSS5FormatError(
            f"Missing required {resolved_preset} tensors. This DLL may use a newer/different network topology."
        )
    return records, tensors, grouped


def load_dlss5_view(
    source: str | Path,
    preset: str = "auto",
    *,
    extract_stages_to: Path | None = None,
) -> tuple[MemoryTensorView | StageView, dict]:
    """Load & strictly validate DLSS 5 (preset-a or preset-b) weights from a user DLL, ZIP, or extracted folder.

    Returns (tensor_view, provenance_meta).
    """
    req_preset = normalize_preset(preset)
    src_path = Path(source).resolve()
    if not src_path.exists():
        raise FileNotFoundError(f"DLSS 5 weight source not found: {src_path}")

    # Case 1: Already-extracted manifest.json + model/stage-*.bin directory
    if src_path.is_dir() and (src_path / "manifest.json").exists():
        mf = json.loads((src_path / "manifest.json").read_text(encoding="utf-8"))
        res_str = mf.get("source", {}).get("resource", "")
        if req_preset == "auto":
            if res_str == IDENTITIES["preset-a"]["resource"]:
                resolved_preset = "preset-a"
            elif res_str == IDENTITIES["preset-b"]["resource"]:
                resolved_preset = "preset-b"
            else:
                raise DLSS5FormatError(
                    f"Cannot auto-detect preset from {src_path / 'manifest.json'} (resource={res_str!r}). "
                    "Expected WEIGHTS_HT (preset-a) or WEIGHTS_CC_SMALL_FP8 (preset-b)."
                )
        else:
            resolved_preset = req_preset
        view = StageView(src_path, resolved_preset)
        src_meta = mf.get("source", {})
        id_meta = mf.get("identity", {})
        res_sha = src_meta.get("resourceSha256")
        known_ver = KNOWN_WEIGHT_RESOURCE_SHA256.get(resolved_preset, {}).get(res_sha) if res_sha else None
        if res_sha:
            res_sha_known = src_meta.get("resourceSha256Known")
            if res_sha_known is None:
                res_sha_known = known_ver is not None
        else:
            res_sha_known = None
        resolved_model_version = id_meta.get("model_version") or known_ver
        if not resolved_model_version and res_sha:
            resolved_model_version = f"unknown ({res_sha[:12]})"
        meta = {
            "source_kind": "extracted_dir",
            "source_path": str(src_path),
            "manifest_sha256": view.report["manifest_sha256"],
            "payload_bytes": view.report["payload_bytes"],
            "preset": resolved_preset,
            "resource": IDENTITIES[resolved_preset]["resource"],
            "resource_sha256": res_sha,
            "resource_sha256_known": res_sha_known,
            "model_version": resolved_model_version,
            "blocks": IDENTITIES[resolved_preset]["blocks"],
            "tensors": IDENTITIES[resolved_preset]["tensors"],
        }
        return view, meta

    # Case 2: Raw nvngx_dlssnr.dll (or ZIP or folder containing it)
    raw_dll, src_label = _read_dll_bytes(src_path)
    dll_sha = _sha256(raw_dll)
    pe = StaticPEReader(raw_dll)
    resources = pe.list_resources()
    avail_presets = list_pe_dlss5_presets(resources)

    if req_preset == "auto":
        if "preset-b" in avail_presets:
            resolved_preset = "preset-b"
        elif "preset-a" in avail_presets:
            resolved_preset = "preset-a"
        else:
            avail = ["/".join(r["path"]) for r in resources if any("WEIGHT" in p.upper() for p in r["path"])]
            raise DLSS5FormatError(
                f"Could not find DLSS 5 preset-a ('WEIGHTS_HT') or preset-b ('WEIGHTS_CC_SMALL_FP8') inside {src_label}. "
                f"Found weight-like resources: {avail}."
            )
    else:
        resolved_preset = req_preset
        if resolved_preset not in avail_presets:
            want_res = IDENTITIES[resolved_preset]["resource"]
            avail = ["/".join(r["path"]) for r in resources if any("WEIGHT" in p.upper() for p in r["path"])]
            raise DLSS5FormatError(
                f"Could not find unique '{want_res}' ({resolved_preset}) resource inside {src_label}. "
                f"Detected presets: {sorted(avail_presets.keys())}. Weight-like resources: {avail}."
            )

    ident = IDENTITIES[resolved_preset]
    res_name = ident["resource"]
    res = avail_presets[resolved_preset]
    blob = _checked(raw_dll, res["file_offset"], res["size"])
    res_sha = _sha256(blob)
    known_ver = KNOWN_WEIGHT_RESOURCE_SHA256.get(resolved_preset, {}).get(res_sha)
    res_sha_known = known_ver is not None
    if res_sha_known:
        resolved_model_version = known_ver
        res_warn = None
    else:
        resolved_model_version = f"unknown ({res_sha[:12]})"
        res_warn = (
            f"Unrecognized {resolved_preset} weight-resource SHA-256 {res_sha} for '{res_name}' "
            f"in {src_label}; extracting without blocking and omitting fixed model_version "
            f"{ident['model_version']!r}."
        )
        warnings.warn(res_warn, UserWarning, stacklevel=2)
        print(f"[dlss5] WARNING: {res_warn}", file=sys.stderr, flush=True)
    records, tensors, grouped = validate_dlss5_resource_blob(blob, resolved_preset)

    # Optional extraction to standard manifest.json + model/stage-*.bin layout
    if extract_stages_to is not None:
        out = Path(extract_stages_to).resolve()
        (out / "model").mkdir(parents=True, exist_ok=True)
        stages_meta = []
        tensors_meta = []
        for si, grp in enumerate(grouped):
            packed = bytearray()
            sid = f"stage-{si}"
            for b_idx, l_idx, param, r in sorted(grp, key=lambda t: (t[0], t[1], t[3]["name"])):
                payload = _checked(blob, r["payload_offset"], r["payload_size"])
                tensors_meta.append(
                    {
                        "name": r["name"],
                        "block": b_idx,
                        "layer": l_idx,
                        "parameter": param,
                        "stage": sid,
                        "stageOffset": len(packed),
                        "byteLength": len(payload),
                    }
                )
                packed.extend(payload)
            sfile = f"{sid}.bin"
            (out / "model" / sfile).write_bytes(packed)
            stages_meta.append(
                {
                    "id": sid,
                    "file": sfile,
                    "packedByteLength": len(packed),
                    "sha256": _sha256(packed),
                }
            )
        manifest = {
            "identity": {
                "model_version": resolved_model_version,
                "model_version_known": res_sha_known,
                "model_preset": ident["model_preset"],
                "resource": ident["resource"],
            },
            "totals": {
                "blockCount": ident["blocks"],
                "tensorCount": len(tensors_meta),
                "packedByteLength": sum(s["packedByteLength"] for s in stages_meta),
            },
            "source": {
                "dll": src_label,
                "sha256": dll_sha,
                "resource": res_name,
                "resourceByteLength": len(blob),
                "resourceSha256": res_sha,
                "resourceSha256Known": res_sha_known,
                **({"resourceSha256Warning": res_warn} if res_warn else {}),
            },
            "stages": stages_meta,
            "tensors": tensors_meta,
        }
        (out / "manifest.json").write_text(json.dumps(manifest, indent=2), encoding="utf-8")

    meta = {
        "source_kind": "pe_dll",
        "source_label": src_label,
        "dll_sha256": dll_sha,
        "resource": res_name,
        "resource_sha256": res_sha,
        "resource_sha256_known": res_sha_known,
        **({"resource_sha256_warning": res_warn} if res_warn else {}),
        "model_version": resolved_model_version,
        "payload_bytes": sum(r["payload_size"] for r in records),
        "preset": resolved_preset,
        "available_presets": sorted(avail_presets.keys()),
        "blocks": ident["blocks"],
        "tensors": ident["tensors"],
    }
    return MemoryTensorView(tensors, meta), meta


def load_presetb_view(source: str | Path, *, extract_stages_to: Path | None = None) -> tuple[MemoryTensorView | StageView, dict]:
    """Backward-compatible helper: load & validate DLSS 5 preset-b weights."""
    return load_dlss5_view(source, preset="preset-b", extract_stages_to=extract_stages_to)


def load_preseta_view(source: str | Path, *, extract_stages_to: Path | None = None) -> tuple[MemoryTensorView | StageView, dict]:
    """Load & validate DLSS 5 preset-a (WEIGHTS_HT, 71-block) weights."""
    return load_dlss5_view(source, preset="preset-a", extract_stages_to=extract_stages_to)


def decode_presetb_from_view(view) -> dict:
    """Decode all 114.14M DLSS 5 preset-b weights into FP32 numpy arrays from any tensor view."""
    ws: dict = {}
    b0_raw = view.tensor(0)
    ws["lift"] = decode_lift(b0_raw)
    ws["b0_raw_tensor"] = b0_raw
    ws[0] = o.decode(view, 0, 32, "pre")
    for lvl, (f, l, c) in enumerate([(1, 2, 32), (3, 4, 64), (5, 6, 128), (7, 8, 256), (9, 10, 512)]):
        for b in range(f, l + 1):
            ws[b] = o.decode(view, b, c)
        rec = view.tensor(l, 4 if c == 512 else 0)
        ws[f"down{lvl}"] = o.matrix(rec, 0 if c == 512 else o.layout(c)["end"], c, c * 2)
    for b in range(11, 19):
        ws[b] = o.decode(view, b, 1024)
    rec19 = view.tensor(19)
    ws["up19"] = (o.matrix(rec19, 0, 1024, 512), o.half(rec19, 1024 * 512, 512))
    for b in (20, 21):
        ws[b] = o.decode(view, b, 512)
    for f, l, lvl, c in [(22, 23, 3, 256), (24, 25, 2, 128), (26, 27, 1, 64), (28, 29, 0, 32)]:
        rec = view.tensor(f)
        ly = o.layout(c, "up")
        ws[f"up{f}"] = (o.matrix(rec, ly["up"], 2 * c, c), o.half(rec, ly["transition"], c))
        ws[f] = o.decode(view, f, c, "up")
        ws[l] = o.decode(view, l, c)
    rec30 = view.tensor(30)
    ly30 = o.layout(32, "post")
    ws["up30"] = (o.half(rec30, ly30["adapter_scale"], 32), o.half(rec30, ly30["input_scale"], 32))
    ws[30] = o.decode(view, 30, 32, "post")
    ws["head"] = o.head_matrix(rec30)
    return ws


def decode_preseta_from_view(view) -> dict:
    """Decode all 145.76M DLSS 5 preset-a (71-block WEIGHTS_HT) weights into FP32 numpy arrays."""
    ws: dict = {}
    b0_raw = view.tensor(0)
    ws["lift"] = decode_lift(b0_raw)
    ws["b0_raw_tensor"] = b0_raw
    ws[0] = o.decode(view, 0, 32, "pre")
    for lvl, (f, l, c) in enumerate([(1, 4, 32), (5, 8, 64), (9, 14, 128), (15, 22, 256), (23, 30, 512)]):
        for b in range(f, l + 1):
            ws[b] = o.decode(view, b, c)
        rec = view.tensor(l, 4 if c == 512 else 0)
        ws[f"down{lvl}"] = o.matrix(rec, 0 if c == 512 else o.layout(c)["end"], c, c * 2)
    for b in range(31, 39):
        ws[b] = o.decode(view, b, 1024)
    rec39 = view.tensor(39)
    ws["up39"] = (o.matrix(rec39, 0, 1024, 512), o.half(rec39, 1024 * 512, 512))
    for b in range(40, 48):
        ws[b] = o.decode(view, b, 512)
    for f, l, lvl, c in [(48, 55, 3, 256), (56, 61, 2, 128), (62, 65, 1, 64), (66, 69, 0, 32)]:
        rec = view.tensor(f)
        ly = o.layout(c, "up")
        ws[f"up{f}"] = (o.matrix(rec, ly["up"], 2 * c, c), o.half(rec, ly["transition"], c))
        ws[f] = o.decode(view, f, c, "up")
        for b in range(f + 1, l + 1):
            ws[b] = o.decode(view, b, c)
    rec70 = view.tensor(70)
    ly70 = o.layout(32, "post")
    ws["up70"] = (o.half(rec70, ly70["adapter_scale"], 32), o.half(rec70, ly70["input_scale"], 32))
    ws[70] = o.decode(view, 70, 32, "post")
    ws["head"] = o.head_matrix(rec70)
    ws["blend_scale"] = float(o.half(view.tensor(70, 0, "blend_scale"), 0, 1)[0])
    return ws


def decode_dlss5_from_view(view, preset: str) -> dict:
    p = normalize_preset(preset)
    if p == "preset-a":
        return decode_preseta_from_view(view)
    if p == "preset-b":
        return decode_presetb_from_view(view)
    raise DLSS5FormatError(f"Expected concrete preset ('preset-a' or 'preset-b'), got {preset!r}.")


def generate_synthetic_calibration_frames(count: int = 10, w: int = 640, h: int = 360) -> list[tuple[str, np.ndarray]]:
    """Generate diverse, zero-copyright procedural game-like calibration frames for SmoothQuant/PTQ.

    Includes multi-octave 1/f fractal rock/foliage/cloth micro-texture, sharp step edges,
    hard shadows & crevices, bright specular glints, warm skin/armor shading, saturated neon,
    near-black dungeons, bright snow, and crisp 1-2px HUD overlays so activation tails cover
    real 3D game imagery cleanly without requiring proprietary screenshots.
    """
    rng = np.random.default_rng(20261210)
    yy, xx = np.mgrid[0:h, 0:w].astype(np.float32)
    nx, ny = xx / float(w), yy / float(h)
    frames: list[tuple[str, np.ndarray]] = []

    def to_u8(arr: np.ndarray) -> np.ndarray:
        return np.clip(np.rint(arr * 255.0), 0, 255).astype(np.uint8)

    def fbm(seed_off: int, octaves: int = 5) -> np.ndarray:
        r_loc = np.random.default_rng(20261210 + seed_off)
        acc = np.zeros((h, w), dtype=np.float32)
        amp = 0.5
        for oct_i in range(octaves):
            gh = max(4, h // (2 ** (octaves - 1 - oct_i)))
            gw = max(4, w // (2 ** (octaves - 1 - oct_i)))
            g = r_loc.uniform(-1.0, 1.0, size=(gh, gw)).astype(np.float32)
            up = np.asarray(Image.fromarray(g, mode="F").resize((w, h), Image.Resampling.BILINEAR), np.float32)
            acc += amp * up
            amp *= 0.52
        return acc

    def add_hud_and_edges(img: np.ndarray, r_loc: np.random.Generator) -> np.ndarray:
        out = img.copy()
        # Crisp geometric blocks, thin 1-2px borders, bright/dark UI bars (triggers real attention tails)
        for _ in range(10):
            x0 = int(r_loc.integers(0, w - 40))
            y0 = int(r_loc.integers(0, h - 30))
            bw = int(r_loc.integers(12, 90))
            bh = int(r_loc.integers(8, 60))
            col = r_loc.uniform(0.0, 1.0, size=(3,)).astype(np.float32)
            out[y0:y0 + bh, x0:x0 + bw] = 0.35 * out[y0:y0 + bh, x0:x0 + bw] + 0.65 * col
            out[y0:y0 + 2, x0:x0 + bw] = np.clip(col * 1.4, 0.0, 1.0)
        out[18:30, 20:190] = [0.97, 0.97, 0.97]
        out[20:28, 22:130] = [0.12, 0.85, 0.32]
        out[h - 36:h - 18, w - 180:w - 20] = [0.03, 0.03, 0.03]
        out[h // 2 - 1:h // 2 + 1, w // 2 - 14:w // 2 + 14] = [1.0, 1.0, 1.0]
        return out

    # 1. Dark sci-fi interior with fractal rock/metal detail, deep crevices & cool rim light
    n1 = fbm(1)
    spot = np.exp(-(((nx - 0.35) ** 2 + (ny - 0.35) ** 2) * 9.0))
    crev = ((np.sin(nx * 45.0 + n1 * 3.0) * np.cos(ny * 37.0 + n1 * 2.5)) > 0.62).astype(np.float32)
    img1 = np.stack([
        0.03 + 0.30 * spot + 0.10 * n1 + 0.08 * (1.0 - ny) - 0.06 * crev,
        0.04 + 0.36 * spot + 0.10 * n1 + 0.09 * nx - 0.07 * crev,
        0.07 + 0.52 * spot + 0.12 * n1 + 0.14 * (1.0 - nx) - 0.08 * crev,
    ], axis=-1)
    frames.append(("synth_dark_scifi", to_u8(add_hud_and_edges(img1, rng))))

    # 2. Bright sunlit outdoor sky + fractal warm stone + hard cast shadow
    n2 = fbm(2)
    sky = (ny < 0.42 + 0.04 * n2).astype(np.float32)
    sun = np.exp(-(((nx - 0.75) ** 2 + (ny - 0.18) ** 2) * 22.0))
    shadow = ((nx > 0.25) & (nx < 0.65) & (ny > 0.55) & (ny < 0.88)).astype(np.float32)
    r = sky * (0.45 + 0.55 * sun) + (1 - sky) * (0.52 + 0.18 * n2 - 0.36 * shadow)
    g = sky * (0.68 + 0.32 * sun) + (1 - sky) * (0.44 + 0.16 * n2 - 0.30 * shadow)
    b = sky * (0.94 + 0.06 * sun) + (1 - sky) * (0.32 + 0.14 * n2 - 0.20 * shadow)
    frames.append(("synth_sunlit_exterior", to_u8(np.stack([r, g, b], axis=-1))))

    # 3. Warm portrait / skin + sharp metallic armor + micro-specular glints
    n3 = fbm(3)
    d1 = np.sqrt((nx - 0.42) ** 2 * 2.4 + (ny - 0.48) ** 2 * 1.4)
    sphere = np.clip(1.0 - d1 * 2.1, 0.0, 1.0)
    spec = np.exp(-(((nx - 0.36) ** 2 + (ny - 0.38) ** 2) * 140.0))
    bg = np.stack([0.08 + 0.12 * ny + 0.08 * n3, 0.10 + 0.08 * nx + 0.08 * n3, 0.14 + 0.12 * (1 - ny) + 0.09 * n3], axis=-1)
    skin = np.stack([0.78 * sphere + 0.65 * spec + 0.06 * n3, 0.56 * sphere + 0.58 * spec + 0.05 * n3, 0.44 * sphere + 0.50 * spec + 0.04 * n3], axis=-1)
    mask = (sphere > 0.02)[..., None].astype(np.float32)
    frames.append(("synth_portrait_armor", to_u8(add_hud_and_edges(bg * (1 - mask) + skin * mask, rng))))

    # 4. Neon cyberpunk high-contrast emissive strips + wet reflections
    n4 = fbm(4)
    neon = np.exp(-np.abs(nx - 0.25) * 55.0) + np.exp(-np.abs(ny - 0.62) * 45.0)
    cyan = np.exp(-np.abs(nx - 0.72) * 40.0)
    img4 = np.stack([
        0.02 + 0.98 * neon + 0.10 * cyan + 0.07 * n4,
        0.03 + 0.18 * neon + 0.94 * cyan + 0.07 * n4,
        0.05 + 0.78 * neon + 0.98 * cyan + 0.08 * n4,
    ], axis=-1)
    frames.append(("synth_neon_highcontrast", to_u8(img4)))

    # 5. Dense multi-scale foliage / sharp high-frequency texture + dappled sunlight
    n5a, n5b = fbm(5), fbm(6)
    f1 = (np.sin(nx * 160.0 + n5a * 5.0) > 0.0).astype(np.float32)
    f2 = (np.cos(ny * 190.0 + n5b * 5.0) > 0.0).astype(np.float32)
    dapple = np.clip(0.5 + 0.9 * n5a, 0.0, 1.0)
    img5 = np.stack([
        (0.08 + 0.34 * f1) * dapple,
        (0.14 + 0.62 * (0.5 * f1 + 0.5 * f2)) * dapple,
        (0.05 + 0.22 * f2) * dapple,
    ], axis=-1) + rng.normal(0.0, 0.07, size=(h, w, 3)).astype(np.float32)
    frames.append(("synth_foliage_hf", to_u8(img5)))

    # 6. Hard-edge architectural corridors + checker floor + bright/dark extremes
    chk = (((xx // 16) + (yy // 16)) % 2).astype(np.float32)
    wall = (ny < 0.55).astype(np.float32)
    n6 = fbm(7)
    img6 = np.stack([
        wall * (0.25 + 0.45 * nx + 0.12 * n6) + (1 - wall) * (0.08 + 0.78 * chk),
        wall * (0.28 + 0.35 * (1 - ny) + 0.12 * n6) + (1 - wall) * (0.08 + 0.76 * chk),
        wall * (0.34 + 0.40 * ny + 0.12 * n6) + (1 - wall) * (0.10 + 0.74 * chk),
    ], axis=-1)
    frames.append(("synth_corridor_edges", to_u8(add_hud_and_edges(img6, rng))))

    # 7. Near-black cave with tiny saturated torch + sharp silhouettes
    n7 = fbm(8)
    torch = np.exp(-(((nx - 0.55) ** 2 + (ny - 0.50) ** 2) * 55.0))
    rock = np.clip(0.03 + 0.06 * n7, 0.0, 0.2)
    img7 = np.stack([rock + 0.98 * torch, rock * 0.9 + 0.55 * torch, rock * 1.1 + 0.18 * torch], axis=-1)
    frames.append(("synth_dark_torch", to_u8(img7)))

    # 8. Bright snow / overcast fog + razor-sharp dark tree silhouettes
    n8 = fbm(9)
    fog = 0.76 + 0.20 * (1.0 - ny) + 0.08 * n8
    tree = ((np.abs(nx - 0.30) < 0.03) | (np.abs(nx - 0.68) < 0.025) | (np.abs(nx - 0.50) < 0.012)) & (ny > 0.20)
    img8 = np.stack([fog * 0.96, fog * 0.98, fog * 1.02], axis=-1)
    img8[tree] = [0.06, 0.07, 0.08]
    frames.append(("synth_bright_snow", to_u8(img8)))

    # 9. High-frequency chromatic stress test (pure primaries + non-periodic organic edges, no ::16 aliasing)
    img9 = np.zeros((h, w, 3), dtype=np.float32)
    for k in range(3):
        img9[..., k] = np.clip(0.5 + 0.50 * fbm(10 + k), 0.0, 1.0)
    diag = (np.abs((nx * 1.3 - ny) - 0.15) < 0.008) | (np.abs((nx * 0.7 + ny) - 0.85) < 0.008)
    img9[diag] = [0.95, 0.92, 0.88]
    frames.append(("synth_chromatic_stress", to_u8(img9)))

    # 10. Full-gamut HDR ramps + specular spark field
    img10 = np.stack([nx, ny, 0.5 * (1.0 - nx) + 0.5 * ny], axis=-1)
    sparks = rng.random((h, w)) > 0.992
    img10[sparks] = 1.0
    darks = rng.random((h, w)) > 0.992
    img10[darks] = 0.0
    frames.append(("synth_ramps_sparks", to_u8(add_hud_and_edges(img10, rng))))

    if count <= 10:
        return frames[:count]

    # 11-16: Deep 3D-lit procedural scenes (zero-copyright rayshaded geometry + chiaroscuro + AO crevices
    #        + metallic specular rims + warm/cool portraits) to excite deep 71-block Preset-A decoder tails!
    def shaded_spheres(seed_off: int, bg_col, lights, mat_albedo, spec_pow: float, ao_str: float) -> np.ndarray:
        r_loc = np.random.default_rng(20261210 + seed_off)
        n_bg = fbm(seed_off + 20)
        out = np.zeros((h, w, 3), dtype=np.float32)
        for ch in range(3):
            out[..., ch] = np.clip(bg_col[ch] * (0.75 + 0.35 * (1.0 - ny) + 0.25 * n_bg), 0.0, 1.0)
        zbuf = np.full((h, w), 1e9, dtype=np.float32)
        aspect = float(w) / float(h)
        for _ in range(9):
            cx = float(r_loc.uniform(0.12, 0.88))
            cy = float(r_loc.uniform(0.15, 0.88))
            rad = float(r_loc.uniform(0.08, 0.28))
            z_c = float(r_loc.uniform(0.2, 2.0))
            dx = (nx - cx) * aspect
            dy = (ny - cy)
            r2 = dx * dx + dy * dy
            hit = r2 < (rad * rad)
            if not np.any(hit):
                continue
            nz = np.sqrt(np.maximum(rad * rad - r2, 0.0)) / rad
            z_pix = z_c - nz * rad
            vis = hit & (z_pix < zbuf)
            if not np.any(vis):
                continue
            zbuf[vis] = z_pix[vis]
            nnx = (dx / rad)[vis]
            nny = (dy / rad)[vis]
            nnz = nz[vis]
            tex = n_bg[vis]
            alb = np.array(mat_albedo, dtype=np.float32) * float(r_loc.uniform(0.65, 1.35))
            # Crevice / contact AO near silhouette limb + fractal micro-groove
            ao = np.clip(1.0 - ao_str * ((1.0 - nnz) ** 1.6 + 0.25 * np.abs(tex)), 0.05, 1.0)
            col = alb[None, :] * (0.06 * ao[:, None])
            for lx, ly, lz, lcol, lspec in lights:
                lnorm = float(np.sqrt(lx * lx + ly * ly + lz * lz))
                ld = np.maximum(nnx * (lx / lnorm) + nny * (ly / lnorm) + nnz * (lz / lnorm), 0.0)
                hx, hy, hz = lx / lnorm, ly / lnorm, (lz / lnorm) + 1.0
                hn = float(np.sqrt(hx * hx + hy * hy + hz * hz))
                ndh = np.maximum(nnx * (hx / hn) + nny * (hy / hn) + nnz * (hz / hn), 0.0)
                sp = (ndh ** spec_pow) * lspec
                col += (alb[None, :] * ld[:, None] * ao[:, None] + sp[:, None]) * np.array(lcol, dtype=np.float32)[None, :]
            out[vis] = np.clip(col, 0.0, 1.0)
        return out

    # 11. Dark sci-fi armored suit + bright white/orange thruster glints + deep crevices (chiaroscuro)
    frames.append(("synth_3d_dark_armor", to_u8(shaded_spheres(
        101, (0.04, 0.07, 0.08),
        [(-0.6, -0.7, 0.5, (0.85, 0.92, 1.0), 0.95), (0.8, 0.3, 0.3, (1.1, 0.55, 0.15), 0.65)],
        (0.55, 0.58, 0.60), spec_pow=48.0, ao_str=0.85,
    ))))

    # 12. Warm cinematic portrait / dual-face key + rim light (subsurface skin + steel armor)
    frames.append(("synth_3d_warm_portrait", to_u8(shaded_spheres(
        102, (0.48, 0.42, 0.36),
        [(-0.7, -0.3, 0.6, (1.15, 0.88, 0.68), 0.45), (0.85, -0.4, 0.25, (1.3, 1.15, 0.95), 0.80)],
        (0.76, 0.54, 0.42), spec_pow=20.0, ao_str=0.72,
    ))))

    # 13. Deep blue-green alien forest + bioluminescent cyan/magenta glowing orbs
    frames.append(("synth_3d_alien_forest", to_u8(shaded_spheres(
        103, (0.03, 0.09, 0.16),
        [(0.3, -0.8, 0.4, (0.20, 0.85, 1.25), 0.90), (-0.7, 0.6, 0.3, (0.95, 0.25, 0.85), 0.55)],
        (0.32, 0.52, 0.58), spec_pow=64.0, ao_str=0.90,
    ))))

    # 14. Blazing golden-hour sunset silhouette + hard dark foreground rocks + rim bounce
    frames.append(("synth_3d_sunset_rim", to_u8(shaded_spheres(
        104, (0.92, 0.52, 0.22),
        [(0.0, -0.2, 0.15, (1.4, 0.85, 0.35), 1.0), (0.0, 0.8, 0.5, (0.25, 0.32, 0.55), 0.2)],
        (0.38, 0.34, 0.32), spec_pow=32.0, ao_str=0.88,
    ))))

    # 15. High-contrast monochrome/silver chrome spheres + sharp checkerboard reflections
    img15 = shaded_spheres(
        105, (0.14, 0.15, 0.17),
        [(-0.8, -0.6, 0.7, (1.2, 1.2, 1.25), 1.4), (0.7, 0.5, 0.4, (0.4, 0.6, 0.9), 0.8)],
        (0.72, 0.74, 0.78), spec_pow=96.0, ao_str=0.80,
    )
    frames.append(("synth_3d_chrome_spec", to_u8(add_hud_and_edges(img15, rng))))

    # 16. Deep underground dungeon with single harsh overhead spotlight & near-black corners
    n16 = fbm(16)
    cone = np.exp(-(((nx - 0.5) ** 2) * 18.0 + ((ny - 0.58) ** 2) * 10.0))
    floor_g = np.clip(0.015 + 0.65 * cone * (0.7 + 0.4 * n16), 0.0, 1.0)
    img16 = np.stack([floor_g * 0.92, floor_g * 0.88, floor_g * 0.82], axis=-1)
    frames.append(("synth_3d_dungeon_spot", to_u8(img16)))

    return frames[:count]


def load_calibration_frames(
    calib_dir: str | Path | None = None,
    *,
    include_synthetic: bool = True,
    max_user: int = 8,
    synth_count: int = 10,
) -> list[tuple[str, np.ndarray]]:
    """Load user-provided calibration screenshots (optional) + procedural synthetic frames."""
    frames: list[tuple[str, np.ndarray]] = []
    if calib_dir is not None:
        cdir = Path(calib_dir)
        exts = {".png", ".jpg", ".jpeg", ".bmp", ".webp"}
        user_imgs = sorted(p for p in cdir.iterdir() if p.is_file() and p.suffix.lower() in exts)[:max_user]
        for p in user_imgs:
            arr = np.asarray(Image.open(p).convert("RGB"), dtype=np.uint8)
            frames.append((p.stem, arr))
    if include_synthetic or not frames:
        frames.extend(generate_synthetic_calibration_frames(count=synth_count))
    return frames
