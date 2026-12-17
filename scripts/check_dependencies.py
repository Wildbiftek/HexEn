"""Standalone CLI to check Hexagon V81 NPU / Adreno drivers, QAIRT runtime, toolchain, & Python packages.

Usage:
  python -m scripts.check_dependencies
  python -m scripts.check_dependencies --json
  python -m scripts.check_dependencies --strict
  python -m scripts.check_dependencies --simulate-outdated
"""
from __future__ import annotations

import argparse
import os
from contextlib import redirect_stdout
import re
import subprocess
import tempfile
import json
from pathlib import Path
import sys

ROOT = Path(__file__).resolve().parent.parent
if str(ROOT) not in sys.path:
    sys.path.insert(0, str(ROOT))

from nrprobe.dependency_check import (
    CheckResult,
    check_all_dependencies,
    detect_host_htp_arch,
    format_warnings,
    resolve_runtime_sdk,
    sdk_htp_environment,
)


def _sanitize_text(s: str) -> str:
    """Strip any local user-profile path segments before exporting community reports."""
    return re.sub(r"[A-Za-z]:\\Users\\[^\\/\s\"']+", r"<USER_HOME>", str(s))


def build_community_report(
    results: list[CheckResult],
    *,
    htp_arch: str | None = None,
    models_root: Path | None = None,
) -> dict:
    """Build a zero-personal-path diagnostic payload suitable for GitHub issues/discussions (incl. Snapdragon X1 V73)."""
    arch = htp_arch or detect_host_htp_arch()
    models_dir = models_root or (ROOT / "models")
    bundles = []
    if models_dir.is_dir():
        for d in sorted(models_dir.iterdir()):
            um_p = d / "unified_manifest.json"
            if not d.is_dir() or not um_p.is_file():
                continue
            try:
                um = json.loads(um_p.read_text(encoding="utf-8"))
            except Exception:
                continue
            entry: dict = {
                "name": d.name,
                "preset": um.get("preset"),
                "profile": um.get("profile"),
                "target_htp_arch": um.get("target_htp_arch", "v81"),
                "wbits_vit": um.get("wbits_vit"),
                "graphs": [g.get("name") for g in um.get("graphs", [])],
            }
            comp_p = d / "compile.json"
            if comp_p.is_file():
                try:
                    cj = json.loads(comp_p.read_text(encoding="utf-8"))
                    entry["compile"] = {
                        "effective_htp_arch": cj.get("effective_htp_arch"),
                        "binary_mb": round(float(cj.get("binary_bytes", 0)) / (1024.0 * 1024.0), 2),
                        "total_compile_s": round(float(cj.get("total_compile_ms", 0.0)) / 1000.0, 1),
                    }
                except Exception:
                    pass
            bench_p = d / "bench.json"
            if bench_p.is_file():
                try:
                    bj = json.loads(bench_p.read_text(encoding="utf-8"))
                    entry["bench_median_ms"] = {
                        k: round(float(v["qnn_ms"]["median"]), 3)
                        for k, v in bj.get("graphs", {}).items()
                        if isinstance(v, dict) and "qnn_ms" in v and "median" in v["qnn_ms"]
                    }
                    entry["zero_copy_ion"] = bj.get("zero_copy_ion")
                except Exception:
                    pass
            bundles.append(entry)

    clean_checks = []
    for r in results:
        d = r.to_dict()
        for k in ("detected", "detail", "remedy"):
            if d.get(k):
                d[k] = _sanitize_text(d[k])
        clean_checks.append(d)

    return {
        "schema": "hexen_community_report_v1",
        "detected_htp_arch": arch,
        "community_preview": arch == "v73",
        "all_ok": all(r.status == "ok" for r in results),
        "has_errors": any(r.status == "error" for r in results),
        "has_warnings": any(r.status == "warn" for r in results),
        "checks": clean_checks,
        "installed_bundles": bundles,
    }


def _probe_results(code: int, output: str) -> list[CheckResult]:
    """Use flushed milestones even when the native process could not unwind."""
    stages = re.findall(r"\[htp\] (\w+)", output)
    phase = stages[-1] if stages else "startup"
    ready = code == 0 and phase == "ready"
    detail = "Opened and released an HTP device without loading a model."
    remedy = ""
    if not ready:
        detail = f"Model-free HTP probe stopped at {phase} (exit 0x{code & 0xffffffff:08X})."
        rpc = re.search(r"(?:qnn_open failed,\s*|openSessionForPriority failed:.*?status=)(0x[\da-fA-F]+)", output)
        if rpc:
            detail += f" FastRPC session open returned {rpc[1]}."
        if "Switching to user driver path" in output:
            detail += " QNN attempted the user-driver fallback."
        remedy = ("Run Check-System.cmd --live from a normal Windows terminal in the same user session. "
                  "If this also fails there, check the signed Qualcomm NPU driver and matching QAIRT installation "
                  "before rebuilding any model.")
    checks = [CheckResult("htp_live", "Live Hexagon device", "ok" if ready else "error",
                          phase, "ready", "ready", detail, remedy)]
    rails = re.search(r"\[rails\] npu=([01]) soc=([01])", output)
    if rails:
        available = [name for name, flag in zip(("NPU", "SoC"), rails.groups()) if flag == "1"]
        code_match = re.search(r"\[rails\].*? status=(0x[0-9a-fA-F]+)", output)
        detail = "Only readable counters are listed. A missing sample cannot establish zero power."
        if code_match and int(code_match[1], 16) != 0:
            detail += f" PDH returned {code_match[1]}."
            if int(code_match[1], 16) == 0xC0000BC8:
                detail += " Windows could not read the performance counter names."
        checks.append(CheckResult(
            "energy_meter_live", "Windows Energy Meter", "ok" if len(available) == 2 else "warn",
            ", ".join(available) or "unavailable", "optional", "NPU, SoC",
            detail,
            "Verify Energy Meter counters in the Windows session used for benchmarking." if len(available) < 2 else "",
        ))
    if "[desktop] appcontainer=1" in output:
        checks.append(CheckResult(
            "windows_session", "Windows session", "warn", "AppContainer", "interactive", "interactive",
            "This restricted process may lack access to game capture, PDH counters and driver discovery.",
            "Launch HexEn.ps1 from a normal PowerShell terminal on the unlocked game desktop."))
    return checks


def _audit_bundle(exe: Path, bundle: Path, env: dict[str, str] | None) -> CheckResult:
    """Exercise the existing synthetic graph and power-vote audit only on request."""
    with tempfile.TemporaryDirectory() as tmp:
        report = Path(tmp) / "audit.json"
        run = subprocess.run([str(exe), "--config", str(bundle.resolve()), "--audit-power", str(report)],
                             cwd=ROOT, env=env, capture_output=True, timeout=90)
        if run.returncode or not report.is_file():
            raise RuntimeError(f"Bundle power audit failed (exit 0x{run.returncode & 0xffffffff:08X}).")
        data = json.loads(report.read_text(encoding="utf-8"))
    test = data["relax_restore_test"]
    passed = data["core_power_votes_accepted"] and test["relax_ok"] and test["restore_ok"]
    return CheckResult(
        "htp_bundle_live", "Synthetic inference and idle power votes", "ok" if passed else "error",
        "passed" if passed else "rejected", "passed", "passed",
        f"Graph 0 median before idle {test['pre_relax_qnn_med_ms']:.3f} ms, "
        f"after restore {test['post_restore_qnn_med_ms']:.3f} ms.",
        "" if passed else "Inspect the overlay --audit-power report for rejected votes.",
    )


def live_checks(qnn_sdk=None, bundle_dir=None, sdk_htp=None) -> list[CheckResult]:
    from scripts.run_universal_overlay import build_overlay

    checks = []
    try:
        lib, _ = resolve_runtime_sdk(qnn_sdk, bundle_dir)
        if lib is None:
            raise RuntimeError("QAIRT runtime libraries were not found.")
        env = {**os.environ, "QAIRT_SDK_ROOT": str(lib.resolve())}
        selected_sdk = False
        if sdk_htp is True or (sdk_htp is None and not os.environ.get("ADSP_LIBRARY_PATH")):
            try:
                env = sdk_htp_environment(lib)
                selected_sdk = True
            except OSError:
                if sdk_htp:
                    raise
        elif sdk_htp is False:
            env.pop("ADSP_LIBRARY_PATH", None)
        with redirect_stdout(sys.stderr):
            exe = build_overlay()
        run = subprocess.run([str(exe), "--probe-htp", str(lib.resolve())],
                             cwd=ROOT, env=env, capture_output=True, timeout=30)
        checks = _probe_results(run.returncode, run.stderr.decode("utf-8", errors="replace"))
        if selected_sdk:
            checks[0].detail += " Selected the SDK V81 library for this check."
        elif checks[0].status == "error" and checks[0].detected == "deviceCreate":
            checks[0].remedy = ("Compare with Check-System.cmd --live --sdk-htp using the SDK catalog. "
                                "If it passes, start HexEn.cmd --sdk-htp --sync --threads 8.")
        if checks[0].status == "ok" and bundle_dir is not None:
            checks.append(_audit_bundle(exe, Path(bundle_dir), env))
    except (OSError, RuntimeError, subprocess.SubprocessError, ValueError, KeyError) as exc:
        checks.append(CheckResult(
            "htp_bundle_live" if checks else "htp_live", "Live Hexagon check", "error",
            "incomplete", "passed", "passed", str(exc),
            "Check the QAIRT SDK, overlay build, and any requested bundle directory.",
        ))
    return checks


def main() -> int:
    ap = argparse.ArgumentParser(description="Audit drivers, QAIRT runtime, toolchain, and Python dependencies.")
    ap.add_argument("--mode", choices=["full", "convert", "overlay"], default="full")
    ap.add_argument("--qnn-sdk", default=None, help="Explicit QAIRT SDK root or lib directory to validate.")
    ap.add_argument("--bundle-dir", default=None, help="Optional model for live inference. SDK selection is independent of the bundle.")
    ap.add_argument("--include-optional", action="store_true", help="Also check optional nrprobe packages (onnxruntime-qnn).")
    ap.add_argument("--json", action="store_true", help="Print machine-readable JSON report.")
    ap.add_argument(
        "--community-report",
        nargs="?",
        const="-",
        default=None,
        help="Emit a sanitized zero-personal-path JSON hardware/bundle report for community feedback (optional output path).",
    )
    mode = ap.add_mutually_exclusive_group()
    mode.add_argument("--sdk-htp", dest="sdk_htp", action="store_true", help="Require the SDK V81 library and Windows catalog")
    mode.add_argument("--system-htp", dest="sdk_htp", action="store_false", help="Test the system runtime instead of auto selection")
    ap.set_defaults(sdk_htp=None)
    ap.add_argument("--live", action="store_true",
                    help="Probe the actual HTP device and power counters. Add --bundle-dir to also run synthetic inference.")
    ap.add_argument("--strict", action="store_true", help="Exit non-zero on warnings as well as errors.")
    ap.add_argument(
        "--simulate-outdated",
        action="store_true",
        help="Simulate outdated NPU/GPU drivers and QAIRT SDK to preview warning output and remedy links.",
    )
    args = ap.parse_args()

    if args.sdk_htp and not args.live:
        ap.error("--sdk-htp requires --live")
    if args.live and args.simulate_outdated:
        ap.error("--live cannot be combined with --simulate-outdated")
    overrides = None
    if args.simulate_outdated:
        overrides = {
            "hexagon_npu_driver": "30.0.228.10000",
            "adreno_gpu_driver": "32.0.172.2",
            "qairt_sdk": "2.51.40.260930",
            "fastrpc_ion": "false",
        }

    results = check_all_dependencies(
        mode=args.mode,
        qnn_sdk=args.qnn_sdk,
        bundle_dir=args.bundle_dir,
        include_optional=args.include_optional,
        overrides=overrides,
    )

    if args.live:
        results.extend(live_checks(args.qnn_sdk, args.bundle_dir, args.sdk_htp))

    if args.community_report is not None:
        report = build_community_report(results, htp_arch=detect_host_htp_arch(overrides))
        rendered = json.dumps(report, indent=2)
        if args.community_report == "-":
            print(rendered)
        else:
            out_p = Path(args.community_report)
            out_p.parent.mkdir(parents=True, exist_ok=True)
            out_p.write_text(rendered + "\n", encoding="utf-8")
            print(f"[check] Wrote sanitized community report -> {out_p}")
    elif args.json:
        payload = {
            "all_ok": all(r.status == "ok" for r in results),
            "has_errors": any(r.status == "error" for r in results),
            "has_warnings": any(r.status == "warn" for r in results),
            "checks": [r.to_dict() for r in results],
        }
        print(json.dumps(payload, indent=2))
    else:
        print(format_warnings(results, verbose=True))

    if any(r.status == "error" for r in results):
        return 1
    if args.strict and any(r.status == "warn" for r in results):
        return 2
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
