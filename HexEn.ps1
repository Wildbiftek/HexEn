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
$CallerCwd = (Get-Location).ProviderPath
$RepoRoot = $PSScriptRoot
Set-Location -LiteralPath $RepoRoot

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

function Resolve-HexEnCallerPath {
    param([string]$RawPath, [string]$FromDir, [string]$RootDir, [bool]$IsOutput = $false)
    if ([string]::IsNullOrWhiteSpace($RawPath)) { return $RawPath }
    if ([System.IO.Path]::IsPathRooted($RawPath)) { return $RawPath }
    $CallerCand = [System.IO.Path]::GetFullPath((Join-Path $FromDir $RawPath))
    if ($IsOutput -or $RawPath.StartsWith(".\") -or $RawPath.StartsWith("..\") -or
        $RawPath.StartsWith("./") -or $RawPath.StartsWith("../") -or
        (Test-Path -LiteralPath $CallerCand)) {
        return $CallerCand
    }
    $RepoCand = [System.IO.Path]::GetFullPath((Join-Path $RootDir $RawPath))
    if (Test-Path -LiteralPath $RepoCand) { return $RepoCand }
    return $CallerCand
}

if ($CleanArgs.Length -gt 0 -and ($CallerCwd -ne $RepoRoot)) {
    $PathValueFlags = @(
        "--weights", "-w", "--config", "--model-dir", "--calib-dir", "--qnn-sdk",
        "--bundle", "-b", "--frames-list", "--verify-frame-bgra",
        "--out", "--output", "--log", "--session-log", "--verify-sync-async",
        "--verify-async-zerocopy", "--self-test"
    )
    $OutputFlags = @("--out", "--output", "--log", "--session-log", "--verify-sync-async", "--verify-async-zerocopy", "--self-test")
    $ResolvedArgs = @()
    $ExpectPath = $false
    $ExpectOutput = $false
    for ($i = 0; $i -lt $CleanArgs.Length; $i++) {
        $cur = $CleanArgs[$i]
        if ($ExpectPath) {
            $ResolvedArgs += (Resolve-HexEnCallerPath -RawPath $cur -FromDir $CallerCwd -RootDir $RepoRoot -IsOutput $ExpectOutput)
            $ExpectPath = $false
            $ExpectOutput = $false
            continue
        }
        if ($i -eq 1 -and ($CleanArgs[0] -eq "--onboard" -or $CleanArgs[0] -eq "onboard") -and -not $cur.StartsWith("-")) {
            $ResolvedArgs += (Resolve-HexEnCallerPath -RawPath $cur -FromDir $CallerCwd -RootDir $RepoRoot -IsOutput $false)
            continue
        }
        if ($cur -match '^(--?[A-Za-z0-9_-]+)=(.+)$') {
            $fName = $Matches[1]
            $fVal = $Matches[2]
            if ($PathValueFlags -contains $fName) {
                $rVal = Resolve-HexEnCallerPath -RawPath $fVal -FromDir $CallerCwd -RootDir $RepoRoot -IsOutput ($OutputFlags -contains $fName)
                $ResolvedArgs += "$fName=$rVal"
                continue
            }
        }
        $ResolvedArgs += $cur
        if ($PathValueFlags -contains $cur) {
            $ExpectPath = $true
            $ExpectOutput = ($OutputFlags -contains $cur)
        }
    }
    $CleanArgs = $ResolvedArgs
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
    if (-not (Test-Path -LiteralPath $ReqPath)) {
        Write-Error "Missing requirements.txt in $RootDir."
        exit 1
    }

    [Console]::Error.WriteLine("[HexEn] Installing requirements in .venv ...")
    if ($FoundExe -ne $VenvPy) {
        & $FoundExe @FoundPrefix -m venv (Join-Path $RootDir ".venv") | Out-Null
        if ($LASTEXITCODE -ne 0 -or -not (Test-Path -LiteralPath $VenvPy)) {
            Write-Error "Failed to create .venv. Please create it manually: python -m venv .venv; .\.venv\Scripts\pip install -r requirements.txt"
            exit 1
        }
    }
    & $VenvPy -c "import importlib.util, sys; sys.exit(0 if importlib.util.find_spec('pip') else 1)" 2>$null
    if ($LASTEXITCODE -ne 0) {
        [Console]::Error.WriteLine("[HexEn] Repairing missing pip inside .venv ...")
        & $VenvPy -m ensurepip --upgrade 2>$null | Out-Null
        if ($LASTEXITCODE -ne 0) {
            $RebuildPy = $null
            $RebuildPrefix = @()
            foreach ($cand in @(
                @("py", @("-3.12")),
                @("py", @("-3")),
                @("python", @())
            )) {
                $rExe = $cand[0]
                $rPrefix = $cand[1]
                if (-not (Get-Command $rExe -ErrorAction SilentlyContinue)) { continue }
                try {
                    & $rExe @rPrefix -c "import sys; sys.exit(0 if sys.version_info >= (3, 11) else 1)" 2>$null
                    if ($LASTEXITCODE -eq 0) {
                        $RebuildPy = $rExe
                        $RebuildPrefix = $rPrefix
                        break
                    }
                } catch {
                    continue
                }
            }
            if (-not $RebuildPy) {
                Write-Error "Failed to repair missing pip in .venv (ensurepip failed and no system Python 3.11+ was found)."
                exit 1
            }
            & $RebuildPy @RebuildPrefix -m venv --clear (Join-Path $RootDir ".venv") | Out-Null
            if ($LASTEXITCODE -ne 0 -or -not (Test-Path -LiteralPath $VenvPy)) {
                Write-Error "Failed to recreate .venv without pip. Please recreate .venv manually."
                exit 1
            }
        }
        & $VenvPy -m pip --version 2>$null | Out-Null
        if ($LASTEXITCODE -ne 0) {
            Write-Error "Failed to restore pip inside .venv."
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
    if (Test-Path -LiteralPath $c) { $HasBundle = $true; break }
}
if (-not $HasBundle -and (Test-Path -LiteralPath (Join-Path $RepoRoot "models"))) {
    $AnyModel = Get-ChildItem -LiteralPath (Join-Path $RepoRoot "models") -Directory -ErrorAction SilentlyContinue |
        Where-Object { Test-Path -LiteralPath (Join-Path $_.FullName "context\context.bin") } |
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
