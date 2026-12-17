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

from datetime import datetime, timezone
from nrprobe.dependency_check import (
    CheckResult,
    URL_HEXEN_ISSUES,
    URL_QAIRT_SDK,
    check_all_dependencies,
    detect_host_htp_arch,
    detect_host_soc_info,
    format_warnings,
    resolve_runtime_sdk,
    sdk_htp_environment,
)


def _sanitize_text(s: str) -> str:
    """Strip any local user-profile path segments and personal account/host names before exporting community reports."""
    out = re.sub(r"[A-Za-z]:[/\\]Users[/\\][^\\/\s\"'(),;]+", r"<USER_HOME>", str(s), flags=re.IGNORECASE)
    out = re.sub(r"(?<![A-Za-z0-9_])/Users/[^/\s\"'(),;]+", r"<USER_HOME>", out, flags=re.IGNORECASE)
    generic = {
        "user", "admin", "administrator", "arm64", "windows", "system",
        "snapdragon", "hexagon", "qualcomm", "desktop", "laptop", "hexen",
    }
    for env_k, repl in (("USERNAME", "<USER>"), ("COMPUTERNAME", "<HOST>")):
        val = (os.environ.get(env_k) or "").strip()
        if len(val) >= 3 and val.lower() not in generic:
            out = re.sub(re.escape(val), repl, out, flags=re.IGNORECASE)
    return out


def classify_failure(
    stage: str,
    error_text: str,
    *,
    exit_code: int | None = None,
    htp_arch: str = "v81",
    bundle_arch: str | None = None,
) -> dict[str, str]:
    """Classify runtime/compile failures into a concise human summary and actionable remedy."""
    low = f"{stage} {error_text}".lower()
    if exit_code is not None:
        u32 = exit_code & 0xFFFFFFFF
        low += f" 0x{u32:08x}"
    ba = (bundle_arch or "").strip().lower()
    is_v73 = (htp_arch == "v73")
    arch_str = "V73" if is_v73 else "V81"

    if "architecture mismatch" in low or (ba == "v81" and is_v73) or (ba == "v73" and not is_v73):
        return {
            "category": "arch_mismatch",
            "summary": (
                f"Model bundle targets Hexagon {ba.upper() or ('V81' if is_v73 else 'V73')}, "
                f"which does not match this Hexagon {arch_str} NPU."
            ),
            "remedy": f"Re-import your local nvngx_dlssnr.dll on this PC (Onboard-DLSS5.cmd or Tray -> Import weights...) for native {arch_str}.",
        }
    if any(tok in low for tok in ("qnn=14001", "0x36b1", "skel", "libqnnhtp", "transport")):
        return {
            "category": "qnn_skel_catalog",
            "summary": f"QAIRT Hexagon {arch_str} skeleton/stub mismatch or unsigned Windows catalog rejected.",
            "remedy": f"Update Qualcomm NPU driver (Windows Update / OEM / Software Center) and ensure full QAIRT 2.53+ (lib/hexagon-{'v73' if is_v73 else 'v81'}/unsigned). Run Check-System.cmd --live --forum.",
        }
    if any(tok in low for tok in ("qairt runtime missing", "qnnhtp.dll", "qnnsystem.dll", "qnnhtpprepare")):
        return {
            "category": "qairt_sdk_missing",
            "summary": "Qualcomm AI Runtime SDK (QAIRT) libraries are missing or QAIRT_SDK_ROOT is not set.",
            "remedy": f"Install QAIRT 2.53.0+ from {URL_QAIRT_SDK} and set QAIRT_SDK_ROOT.",
        }
    if any(tok in low for tok in ("devicecreate", "backendcreate", "qnn=1002", "opensessionforpriority", "0x80000406", "0xc0000005")):
        return {
            "category": "qnn_device_open",
            "summary": f"Hexagon {arch_str} NPU device failed to open or faulted inside the driver.",
            "remedy": "Run Check-System.cmd --live --forum on the unlocked desktop and update the Qualcomm Hexagon NPU driver.",
        }
    if any(tok in low for tok in ("vtcm", "qnn=1005", "graphfinalize", "graphcreate")):
        return {
            "category": "qnn_vtcm_resource",
            "summary": f"Hexagon {arch_str} graph compilation or VTCM allocation failed.",
            "remedy": (
                "Retry with a 4 MiB VTCM budget: python -m scripts.onboard_dlss5 --vtcm-mb 4 --profile fast"
                if is_v73 else "Update QAIRT to 2.53.0+ and retry onboarding."
            ),
        }
    if any(tok in low for tok in ("contextcreatefrombinary", "systemcontextgetbinaryinfo")):
        return {
            "category": "qnn_context_binary",
            "summary": f"Compiled context.bin is incompatible with this Hexagon {arch_str} driver or QAIRT SDK.",
            "remedy": "Re-run Onboard-DLSS5.cmd on this PC to rebuild context.bin for the installed QAIRT SDK.",
        }
    if any(tok in low for tok in ("0x80070005", "wgc", "desktopdup", "swapchain", "dcomp", "present1")):
        return {
            "category": "capture_or_display",
            "summary": "Screen capture or DirectComposition overlay failed (exclusive fullscreen or capture permission).",
            "remedy": "Switch the game to Borderless Windowed mode on the unlocked desktop and verify capture permissions.",
        }
    clean = _sanitize_text(error_text).replace("\r", " ").replace("\n", " ").strip()
    return {
        "category": "general_runtime",
        "summary": clean[:140] if clean else f"HexEn stopped during {stage}.",
        "remedy": "Run Check-System.cmd --live --forum and paste the succinct card below to GitHub Issues or forums.",
    }


def format_succinct_forum_snippet(report: dict) -> str:
    """Render a compact 10-14 line fenced Markdown diagnostic card for GitHub Issues / forums (zero personal paths)."""
    arch = str(report.get("detected_htp_arch") or "v81").lower()
    is_v73 = (arch == "v73")
    soc = report.get("soc") or {}
    cpu_name = _sanitize_text(soc.get("cpu_name") or "unknown")
    cpus = soc.get("logical_cpus") or 0
    arm_tag = "ARM64" if soc.get("is_arm_windows", True) else "non-ARM64"
    os_ver = _sanitize_text(soc.get("windows_os") or "unknown")
    by_key = {c.get("key"): c for c in (report.get("checks") or []) if isinstance(c, dict)}

    npu_det = _sanitize_text((by_key.get("hexagon_npu_driver") or {}).get("detected") or "unknown")
    stub_det = _sanitize_text((by_key.get("npu_qnn_stub") or {}).get("detected") or "unknown")
    ion_st = (by_key.get("fastrpc_ion") or {}).get("status") or "unknown"
    gpu_det = _sanitize_text((by_key.get("adreno_gpu_driver") or {}).get("detected") or "unknown")
    sdk_det = _sanitize_text((by_key.get("qairt_sdk") or {}).get("detected") or "unknown")
    htp_live = by_key.get("htp_live")

    bundles = report.get("installed_bundles") or []
    if bundles:
        b0 = bundles[0]
        b_desc = f"{b0.get('name')} ({b0.get('preset')}, target={b0.get('target_htp_arch', 'v81')}, {len(b0.get('graphs') or [])} graphs)"
        bm = b0.get("bench_median_ms") or {}
        if bm:
            top_ms = ", ".join(f"{k}={v:.1f}ms" for k, v in list(bm.items())[:3])
            b_desc += f" [{top_ms}]"
    else:
        b_desc = "none installed"

    utc_now = str(report.get("utc_iso") or datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%MZ"))
    fail = report.get("failure")
    stage = _sanitize_text((fail or {}).get("stage") or "check")
    status_tag = f"[{fail.get('category', 'error')}]" if fail else ("[OK]" if report.get("all_ok") else "[WARN]")

    lines = [
        "```text",
        f"HexEn Diagnostic | {utc_now} | {stage} {status_tag}",
        f"SoC / CPU : {cpu_name} ({arm_tag}, {cpus} threads)",
        f"HTP Arch  : {'Hexagon V73 (Snapdragon X Preview)' if is_v73 else 'Hexagon V81 (Snapdragon X2)'}",
        f"OS        : Windows {os_ver} ({arm_tag})",
        f"Drivers   : NPU {npu_det} | Stub {stub_det} | ION={ion_st}",
        f"Display   : Adreno {gpu_det}",
        f"QAIRT SDK : {sdk_det}" + (f" | Live HTP={htp_live.get('status')}({htp_live.get('detected')})" if htp_live else ""),
        f"Models    : {_sanitize_text(b_desc)}",
    ]
    if fail:
        err_s = _sanitize_text(fail.get("error") or "").replace("\r", " ").replace("\n", " ").strip()
        if len(err_s) > 155:
            err_s = err_s[:152] + "..."
        ec = fail.get("exit_code")
        ec_tag = f" (exit {ec} / 0x{ec & 0xFFFFFFFF:08X})" if isinstance(ec, int) and ec != 0 else ""
        lines.append(f"Error     : {err_s}{ec_tag}")
        lines.append(f"Summary   : {_sanitize_text(fail.get('summary') or '')}")
        lines.append(f"Remedy    : {_sanitize_text(fail.get('remedy') or '')}")
    elif not report.get("all_ok"):
        bad = [f"{c.get('key')}={c.get('status')}" for c in (report.get("checks") or []) if c.get("status") != "ok"]
        if bad:
            lines.append("Flags     : " + ", ".join(bad[:6]))
    lines.append(f"Report to : {URL_HEXEN_ISSUES}")
    lines.append("```")
    return "\n".join(lines) + "\n"


def _copy_text_windows_clipboard(text: str) -> bool:
    if os.name != "nt" or not text:
        return False
    try:
        res = subprocess.run(["clip.exe"], input=text.encode("utf-8"), check=False, timeout=5)
        return res.returncode == 0
    except Exception:
        return False


def build_community_report(
    results: list[CheckResult],
    *,
    htp_arch: str | None = None,
    models_root: Path | None = None,
    failure: dict | None = None,
    overrides: dict[str, str | None] | None = None,
) -> dict:
    """Build a zero-personal-path diagnostic payload suitable for GitHub issues/discussions (incl. Snapdragon X1 V73)."""
    arch = htp_arch or detect_host_htp_arch(overrides)
    soc = detect_host_soc_info(overrides)
    soc["cpu_name"] = _sanitize_text(soc["cpu_name"])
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

    clean_failure = None
    if failure:
        clean_failure = {
            k: (_sanitize_text(v) if isinstance(v, str) else v)
            for k, v in failure.items()
        }

    report: dict = {
        "schema": "hexen_community_report_v1",
        "utc_iso": datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%MZ"),
        "detected_htp_arch": arch,
        "community_preview": arch == "v73",
        "soc": soc,
        "all_ok": all(r.status == "ok" for r in results) and clean_failure is None,
        "has_errors": any(r.status == "error" for r in results) or clean_failure is not None,
        "has_warnings": any(r.status == "warn" for r in results),
        "checks": clean_checks,
        "installed_bundles": bundles,
    }
    if clean_failure is not None:
        report["failure"] = clean_failure
    report["forum_markdown"] = format_succinct_forum_snippet(report)
    return report


def emit_failure_telemetry(
    stage: str,
    error_text: str,
    *,
    exit_code: int | None = None,
    bundle_dir: Path | None = None,
    qnn_sdk: str | Path | None = None,
    models_root: Path | None = None,
    diag_dir: Path | None = None,
    overrides: dict[str, str | None] | None = None,
    stream=None,
) -> tuple[str, Path | None]:
    """Gracefully warn, save sanitized .md/.json reports, and print a succinct GitHub/forum diagnostic card."""
    out = sys.stderr if stream is None else stream
    arch = detect_host_htp_arch(overrides)
    bundle_arch = None
    if bundle_dir is not None:
        for fname in ("unified_manifest.json", "session.json"):
            fp = Path(bundle_dir) / fname
            if fp.is_file():
                try:
                    bundle_arch = str(json.loads(fp.read_text(encoding="utf-8")).get("target_htp_arch") or "").strip().lower() or None
                    if bundle_arch:
                        break
                except Exception:
                    pass
    diag = classify_failure(stage, error_text, exit_code=exit_code, htp_arch=arch, bundle_arch=bundle_arch)
    try:
        checks = check_all_dependencies(mode="overlay", qnn_sdk=qnn_sdk, bundle_dir=bundle_dir, overrides=overrides)
    except Exception:
        checks = []
    failure_obj = {
        "stage": stage,
        "exit_code": exit_code,
        "error": _sanitize_text(error_text),
        **diag,
    }
    report = build_community_report(
        checks, htp_arch=arch, models_root=models_root, failure=failure_obj, overrides=overrides
    )
    snippet = report["forum_markdown"]

    saved_md: Path | None = None
    target_dir = diag_dir or (ROOT / "results" / "diagnostics")
    try:
        target_dir.mkdir(parents=True, exist_ok=True)
        md_p = target_dir / "hexen_community_report.md"
        js_p = target_dir / "hexen_community_report.json"
        md_p.write_text("# HexEn Community Diagnostic Card (Sanitized — Zero Personal Paths)\n\n" + snippet, encoding="utf-8")
        js_p.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
        saved_md = md_p
    except OSError:
        saved_md = None

    print(f"\n[HexEn] WARNING: {diag['summary']}", file=out)
    print(f"        Remedy : {diag['remedy']}", file=out)
    if arch == "v73":
        print("        Note   : Snapdragon X (Hexagon V73) is a Community Preview — sharing the card below helps fix issues fast!", file=out)
    if saved_md is not None:
        try:
            rel_s = str(saved_md.relative_to(ROOT))
        except ValueError:
            rel_s = saved_md.name
        print(f"        Saved  : {rel_s}", file=out)
    print("--- Copy-pasteable GitHub / Forum Diagnostic Card (zero personal paths) ---", file=out)
    print(snippet, end="", file=out, flush=True)
    return snippet, saved_md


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
            arch_lbl = detect_host_htp_arch().upper()
            checks[0].detail += f" Selected the SDK {arch_lbl} library for this check."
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
    ap.add_argument(
        "--forum",
        action="store_true",
        help="Print a succinct copy-pasteable Markdown diagnostic card for GitHub Issues or forums (and save under results/diagnostics/).",
    )
    ap.add_argument(
        "--copy",
        action="store_true",
        help="With --forum, also copy the diagnostic card to the Windows clipboard.",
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

    if args.forum:
        report = build_community_report(results, htp_arch=detect_host_htp_arch(overrides), overrides=overrides)
        snippet = report["forum_markdown"]
        try:
            diag_dir = ROOT / "results" / "diagnostics"
            diag_dir.mkdir(parents=True, exist_ok=True)
            (diag_dir / "hexen_community_report.md").write_text(
                "# HexEn Community Diagnostic Card (Sanitized — Zero Personal Paths)\n\n" + snippet,
                encoding="utf-8",
            )
            (diag_dir / "hexen_community_report.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
        except OSError:
            pass
        print(snippet, end="")
        if args.copy and _copy_text_windows_clipboard(snippet):
            print("[check] Copied succinct diagnostic card to clipboard.", file=sys.stderr)
    elif args.community_report is not None:
        report = build_community_report(results, htp_arch=detect_host_htp_arch(overrides), overrides=overrides)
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
