# One-click Tier-1 & Tier-2 Artifact Reproduction (Windows PowerShell)
param(
    [string]$RepoRoot = "",
    [switch]$RunMatrix
)
$ErrorActionPreference = "Stop"

function Assert-LastExit {
    param([string]$StepName)
    if ($LASTEXITCODE -ne 0) {
        throw "$StepName failed with exit code $LASTEXITCODE"
    }
}

$ScriptDir = Split-Path -Parent $MyInvocation.MyCommand.Path
$PaperDir  = Split-Path -Parent $ScriptDir
if (-not $RepoRoot) {
    # Prefer feat/sscp-relay-wan worktree if present beside SCP, else repo root
    $Candidate = Join-Path (Split-Path -Parent (Split-Path -Parent $PaperDir)) "..\sscp-relay-wan"
    if (Test-Path (Join-Path $Candidate "sscp.c")) {
        $RepoRoot = (Resolve-Path $Candidate).Path
    } else {
        $RepoRoot = (Resolve-Path (Join-Path $PaperDir "..\..")).Path
    }
}

$gcc = (Get-Command gcc -ErrorAction SilentlyContinue | Select-Object -ExpandProperty Source -ErrorAction SilentlyContinue)
if (-not $gcc) {
    $gcc = (Get-ChildItem "C:\Program Files\JetBrains" -Recurse -Filter "gcc.exe" -ErrorAction SilentlyContinue | Select-Object -First 1).FullName
}
if (-not $gcc) { throw "MinGW gcc not found in PATH or JetBrains toolchain." }
$env:PATH = (Split-Path $gcc) + ";" + $env:PATH

$RunStamp = Get-Date -Format "yyyyMMdd_HHmmss"
$OutDir = Join-Path $ScriptDir ("repro_out_" + $RunStamp + "_" + $PID)
New-Item -ItemType Directory -Force -Path $OutDir | Out-Null
Write-Host "Using fresh output directory: $OutDir"

$WanFlags = @(
    "-O3", "-std=c99",
    "-DMTU=1280", "-DCWND_WIN_MAX=2097152", "-DRETRANS_GAP_MAX=24",
    "-DSSCP_ACK_BATCH_MAX=4U", "-DSSCP_ACK_DELAY_MS=8U",
    "-DSSCP_SACK_RTX_COOL_ENABLE=1", "-DSSCP_RTO_LOSS_RECOVER_ENABLE=1",
    "-DSSCP_RTT_BASE_EXPIRE_MS=10000U", "-DSSCP_CWND_MIN_SEGS=8U",
    "-DSSCP_RTO_INIT=350U", "-DSSCP_RTO_MAX=1000U", "-DSSCP_RTO_FAST_BACKOFF=1",
    "-I$RepoRoot", "-I$RepoRoot\lib\include", "-I$RepoRoot\test\virtual\compat"
)
$LibSrcs = @(
    "$RepoRoot\lib\src\hashmap.c",
    "$RepoRoot\lib\src\link_list.c",
    "$RepoRoot\lib\src\queue.c",
    "$RepoRoot\lib\src\rbtree.c"
)

Write-Host "[1/5] Compiling & running Dynamic Bottleneck Responsiveness using $RepoRoot..."
& $gcc @WanFlags "$ScriptDir\dynamic_bottleneck.c" @LibSrcs -lws2_32 -lm -o "$OutDir\dynamic_bottleneck.exe"
Assert-LastExit "Compiling dynamic_bottleneck.c"
Push-Location $OutDir
try {
    & "$OutDir\dynamic_bottleneck.exe"
    Assert-LastExit "Running dynamic_bottleneck.exe"
} finally {
    Pop-Location
}

$CompareArgs = @("$ScriptDir\compare_repro.py", "--repro-dir", $OutDir)
if ($RunMatrix) {
    Write-Host "[2/5] Compiling & running 342-run Multi-Topology/Multi-Flow Matrix (~90s)..."
    & $gcc @WanFlags "$ScriptDir\multiflow_matrix.c" @LibSrcs -lws2_32 -lm -o "$OutDir\multiflow_matrix.exe"
    Assert-LastExit "Compiling multiflow_matrix.c"
    & "$OutDir\multiflow_matrix.exe" "$OutDir\virtual-multiflow-matrix-repro.csv"
    Assert-LastExit "Running multiflow_matrix.exe"
    $CompareArgs += "--require-matrix"
} else {
    Write-Host "[2/5] Skipping 342-run matrix (pass -RunMatrix to re-run all 342 simulations)."
}

Write-Host "[3/5] Diffing freshly reproduced CSVs against archived data/..."
python @CompareArgs
Assert-LastExit "compare_repro.py"

Write-Host "[4/5] Verifying all paper tables from archived raw CSVs..."
python "$PaperDir\verify_tables.py"
Assert-LastExit "verify_tables.py"

Write-Host "[5/5] Regenerating all 3 vector PDF figures from raw CSVs..."
python "$PaperDir\build_figures.py"
Assert-LastExit "build_figures.py"

Write-Host "DONE! Fresh simulation outputs in $OutDir match archived data/, and all tables/figures verified."
