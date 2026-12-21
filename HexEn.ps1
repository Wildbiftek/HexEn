<#
.SYNOPSIS
    HexEn (Hexagon Neural Visual Enhancer) 1-click launcher, auto-bootstrapper, & BYO DLSS 5 onboarding wrapper.
.DESCRIPTION
    Zero-installer portable entrypoint:
      - Uses .venv\Scripts\python.exe if present; otherwise locates Python 3.11+ and automatically
        bootstraps a local .venv with requirements.txt on first run if numpy/Pillow/scipy are missing.
      - If a compiled Hexagon V81 bundle exists under models\ (or local results\), launches
        the real-time click-through DirectComposition overlay directly.
      - On a fresh folder with zero NVIDIA weights onboarded yet, launches the interactive
        BYO onboarding wizard (`scripts.onboard_dlss5`) so you can select your local
        `nvngx_dlssnr.dll` and compile your Hexagon V81 bundle in one step.
.EXAMPLE
    .\HexEn.ps1
    .\HexEn.ps1 --check
    .\HexEn.ps1 --gguf-tune
    .\HexEn.ps1 --onboard
    .\HexEn.ps1 --onboard "C:\path\to\nvngx_dlssnr.dll" --preset both
    .\HexEn.ps1 --title "Returnal" --sync --threads 8
    .\HexEn.ps1 --dist --zip
#>
param(
    [Parameter(ValueFromRemainingArguments = $true)]
    [string[]]$PassThruArgs
)

$ErrorActionPreference = "Stop"
$RepoRoot = Split-Path -Parent $MyInvocation.MyCommand.Path
Set-Location $RepoRoot

$NoBootstrap = $false
$CleanArgs = @()
if ($PassThruArgs) {
    foreach ($a in $PassThruArgs) {
        if ($a -eq "--no-bootstrap") {
            $NoBootstrap = $true
        } else {
            $CleanArgs += $a
        }
    }
}

function Resolve-HexEnPython {
    param([string]$RootDir, [bool]$SkipBootstrap)

    $VenvPy = Join-Path $RootDir ".venv\Scripts\python.exe"
    $Candidates = @(
        @($VenvPy, @()),
        @("py", @("-3.12")),
        @("py", @("-3")),
        @("python", @())
    )

    $FoundExe = $null
    $FoundPrefix = @()
    # Windows PowerShell 5.1 can treat an import traceback as a terminating
    # error under Stop. Probe availability without importing native packages.
    $Probe = @'
import sys
from importlib.util import find_spec
if sys.version_info < (3, 11):
    raise SystemExit(1)
print('ready' if all(find_spec(p) for p in ('numpy', 'PIL', 'scipy')) else 'missing')
'@
    foreach ($cand in $Candidates) {
        $exe = $cand[0]
        $prefix = $cand[1]
        if (-not (Get-Command $exe -ErrorAction SilentlyContinue)) { continue }
        try {
            $packageState = & $exe @prefix -c $Probe 2>$null
            if ($LASTEXITCODE -eq 0) {
                if ($packageState -eq 'ready') {
                    return ,@($exe, $prefix)
                }
                $FoundExe = $exe
                $FoundPrefix = $prefix
                break
            }
        } catch {
            continue
        }
    }

    if (-not $FoundExe) {
        Write-Error "Python 3.11+ (3.12+ recommended) was not found on PATH. Install Python for Windows from https://www.python.org/downloads/windows/ and re-run."
        exit 1
    }

    if ($SkipBootstrap) {
        Write-Error "Required Python packages (numpy, Pillow, scipy) are not installed. Run: python -m venv .venv; .\.venv\Scripts\pip install -r requirements.txt"
        exit 1
    }

    $ReqPath = Join-Path $RootDir "requirements.txt"
    if (-not (Test-Path $ReqPath)) {
        Write-Error "Missing requirements.txt in $RootDir."
        exit 1
    }

    [Console]::Error.WriteLine("[HexEn] Installing requirements in .venv ...")
    if ($FoundExe -ne $VenvPy) {
        & $FoundExe @FoundPrefix -m venv (Join-Path $RootDir ".venv") | Out-Null
        if ($LASTEXITCODE -ne 0 -or -not (Test-Path $VenvPy)) {
            Write-Error "Failed to create .venv. Please create it manually: python -m venv .venv; .\.venv\Scripts\pip install -r requirements.txt"
            exit 1
        }
    }
    # Keep pip output out of both the return tuple and --check --json.
    & $VenvPy -m pip install --disable-pip-version-check --quiet -r $ReqPath | Out-Null
    if ($LASTEXITCODE -ne 0) {
        Write-Error "Failed to install Python packages from requirements.txt. Check internet connectivity or run: .\.venv\Scripts\pip install -r requirements.txt"
        exit 1
    }
    [Console]::Error.WriteLine("[HexEn] Python environment ready (.venv).")
    return ,@($VenvPy, @())
}

$PyResolved = Resolve-HexEnPython -RootDir $RepoRoot -SkipBootstrap $NoBootstrap
$Py = $PyResolved[0]
$PyPrefix = $PyResolved[1]

if ($CleanArgs.Length -gt 0) {
    $Cmd0 = $CleanArgs[0]
    if ($Cmd0 -eq "--check" -or $Cmd0 -eq "check") {
        $Rest = @($CleanArgs | Select-Object -Skip 1)
        & $Py @PyPrefix -m scripts.check_dependencies @Rest
        exit $LASTEXITCODE
    }
    if ($Cmd0 -eq "--forum" -or $Cmd0 -eq "--diag" -or $Cmd0 -eq "diag") {
        $Rest = @($CleanArgs | Select-Object -Skip 1)
        & $Py @PyPrefix -m scripts.check_dependencies --forum @Rest
        exit $LASTEXITCODE
    }
    if ($Cmd0 -eq "--qnn-session") {
        $Rest = @($CleanArgs | Select-Object -Skip 1)
        & $Py @PyPrefix -m scripts.benchmark_sustained_session --qnn-session @Rest
        exit $LASTEXITCODE
    }
    if ($Cmd0 -eq "--fidelity") {
        $Rest = @($CleanArgs | Select-Object -Skip 1)
        & $Py @PyPrefix -m scripts.fidelity @Rest
        exit $LASTEXITCODE
    }
    if ($Cmd0 -eq "--tune-pipeline") {
        $Rest = @($CleanArgs | Select-Object -Skip 1)
        & $Py @PyPrefix -m scripts.tune_pipeline @Rest
        exit $LASTEXITCODE
    }
    if ($Cmd0 -eq "--distill") {
        $Rest = @($CleanArgs | Select-Object -Skip 1)
        & $Py @PyPrefix -m scripts.distill @Rest
        exit $LASTEXITCODE
    }
    if ($Cmd0 -eq "--finish-qnn") {
        $Rest = @($CleanArgs | Select-Object -Skip 1)
        & $Py @PyPrefix -m scripts.finish_qnn_ladders @Rest
        exit $LASTEXITCODE
    }
    if ($Cmd0 -eq "--finish-preseta") {
        $Rest = @($CleanArgs | Select-Object -Skip 1)
        & $Py @PyPrefix -m scripts.finish_preseta_ladder @Rest
        exit $LASTEXITCODE
    }
    if ($Cmd0 -eq "--gguf-tune") {
        $Rest = @($CleanArgs | Select-Object -Skip 1)
        & $Py @PyPrefix -m scripts.gguf_autotune @Rest
        exit $LASTEXITCODE
    }
    if ($Cmd0 -eq "--gguf") {
        $Rest = @($CleanArgs | Select-Object -Skip 1)
        & $Py @PyPrefix -m scripts.gguf_swin @Rest
        exit $LASTEXITCODE
    }
    if ($Cmd0 -eq "--ggml-bench") {
        $Rest = @($CleanArgs | Select-Object -Skip 1)
        & $Py @PyPrefix -m scripts.benchmark_ggml @Rest
        exit $LASTEXITCODE
    }
    if ($Cmd0 -eq "--ggml-probe") {
        $Rest = @($CleanArgs | Select-Object -Skip 1)
        & $Py @PyPrefix -m scripts.probe_geniex @Rest
        exit $LASTEXITCODE
    }
    if ($Cmd0 -eq "--dist" -or $Cmd0 -eq "dist") {
        $Rest = @($CleanArgs | Select-Object -Skip 1)
        & $Py @PyPrefix -m scripts.build_portable_dist @Rest
        exit $LASTEXITCODE
    }
    if ($Cmd0 -eq "--onboard" -or $Cmd0 -eq "onboard") {
        $Rest = @()
        if ($CleanArgs.Length -gt 1) {
            if ($CleanArgs[1] -notlike "-*") {
                $Rest = @("--weights", $CleanArgs[1]) + @($CleanArgs | Select-Object -Skip 2)
            } else {
                $Rest = @($CleanArgs | Select-Object -Skip 1)
            }
        }
        & $Py @PyPrefix -m scripts.onboard_dlss5 @Rest
        exit $LASTEXITCODE
    }
}

$HasBundle = $false
$CandidateBins = @(
    (Join-Path $RepoRoot "models\dlss5_presetb_unified\context\context.bin"),
    (Join-Path $RepoRoot "models\dlss5_preseta_unified\context\context.bin"),
    (Join-Path $RepoRoot "results\teacher_hexagon_v35\v35_unified_ladder\context\context.bin"),
    (Join-Path $RepoRoot "results\teacher_hexagon_v35_preseta\v35_preseta_unified_ladder\context\context.bin")
)
foreach ($c in $CandidateBins) {
    if (Test-Path $c) { $HasBundle = $true; break }
}
if (-not $HasBundle -and (Test-Path (Join-Path $RepoRoot "models"))) {
    $AnyModel = Get-ChildItem (Join-Path $RepoRoot "models") -Directory -ErrorAction SilentlyContinue |
        Where-Object { Test-Path (Join-Path $_.FullName "context\context.bin") } |
        Select-Object -First 1
    if ($AnyModel) { $HasBundle = $true }
}

$SkipOnboardFlags = @("--frame-gen-only", "--tray", "--build-tray", "--check-tray", "--power-info", "--build-only", "--list", "--help", "-h", "--config", "--model-dir", "--self-test")
$HasSkipOnboard = $false
foreach ($f in $SkipOnboardFlags) {
    if ($CleanArgs -contains $f) { $HasSkipOnboard = $true; break }
}

if (-not $HasBundle -and -not $HasSkipOnboard) {
    Write-Host "[HexEn] No compiled DLSS 5 Hexagon bundle found yet — starting BYO onboarding wizard..." -ForegroundColor Cyan
    & $Py @PyPrefix -m scripts.onboard_dlss5 --launch
    exit $LASTEXITCODE
}

if ($CleanArgs.Length -eq 0) {
    & $Py @PyPrefix -m scripts.run_universal_overlay
} else {
    & $Py @PyPrefix -m scripts.run_universal_overlay @CleanArgs
}
exit $LASTEXITCODE
