# ===========================================================================
#  BusTub concurrency throughput sweep: threads x workloads -> scalability table
#
#  Usage (from repo root):
#     .\concurrency-tools\run-sweep.ps1
#     .\concurrency-tools\run-sweep.ps1 -Threads 1,2,4,8,16 -WriteOps 2000
#
#  Requires: cmake --build build --target concurrency_experiment_test
#
#  NOTE: ASCII only on purpose. Windows PowerShell 5.1 parses .ps1 files in the
#  OEM code page, so non-ASCII text breaks the parser on a zh-CN system.
# ===========================================================================
param(
    [string]$Exe = "build\test\concurrency_experiment_test.exe",
    [int[]]$Threads = @(1, 2, 4, 8, 16),
    [int]$ReadOps = 100,      # read-only: full table scans per thread
    [int]$WriteOps = 2000,    # write workloads: ops per thread
    [int]$PreloadRows = 2000, # rows preloaded for the read-only workload
    [string]$Out = "concurrency-tools\sweep-result.txt"
)

$ErrorActionPreference = 'Stop'
$workloads = @(
    @{ name = 'ReadOnlyScan';   label = 'read-only-scan';  ops = $ReadOps },
    @{ name = 'DisjointInsert'; label = 'disjoint-insert'; ops = $WriteOps },
    @{ name = 'DisjointUpdate'; label = 'disjoint-update'; ops = $WriteOps },
    @{ name = 'HotRowUpdate';   label = 'hot-row-update';  ops = $WriteOps }
)

$result_rows = @()
foreach ($t in $Threads) {
    foreach ($w in $workloads) {
        $env:EXP_THREADS = "$t"
        $env:EXP_OPS = "$($w.ops)"
        $env:EXP_ROWS = "$PreloadRows"
        $lines = & $Exe --gtest_filter="*$($w.name)*" 2>&1
        $exp = $lines | Select-String -Pattern '^\[EXP\]' | Select-Object -First 1
        $chk = $lines | Select-String -Pattern '^\[CHECK\].*status=FAIL'
        if ($exp) {
            $m = [regex]::Match($exp.Line, 'committed=(\d+) failed=(\d+) elapsed_ms=([\d.]+) tps=([\d.]+)')
            $result_rows += [pscustomobject]@{
                workload  = $w.label
                threads   = $t
                committed = [int]$m.Groups[1].Value
                failed    = [int]$m.Groups[2].Value
                elapsed_s = [math]::Round([double]$m.Groups[3].Value / 1000, 2)
                tps       = [math]::Round([double]$m.Groups[4].Value, 1)
                check     = if ($chk) { 'FAIL' } else { 'PASS' }
            }
            Write-Host ("[done] {0,-16} threads={1,-3} tps={2,10} failed={3}" -f $w.label, $t, $m.Groups[4].Value, $m.Groups[2].Value)
        } else {
            Write-Host ("[warn] {0} threads={1}: no result" -f $w.label, $t)
        }
    }
}
Remove-Item Env:\EXP_THREADS, Env:\EXP_OPS, Env:\EXP_ROWS -ErrorAction SilentlyContinue

$dir = Split-Path $Out -Parent
if ($dir -and -not (Test-Path $dir)) { New-Item -ItemType Directory -Force -Path $dir | Out-Null }
$result_rows | Format-Table -AutoSize | Out-String -Width 200 | Tee-Object -FilePath $Out

Write-Host ""
Write-Host "=== speedup relative to 1 thread ==="
foreach ($wl in ($result_rows | Select-Object -ExpandProperty workload -Unique)) {
    $base = ($result_rows | Where-Object { $_.workload -eq $wl -and $_.threads -eq 1 }).tps
    if (-not $base) { continue }
    $parts = foreach ($r in ($result_rows | Where-Object { $_.workload -eq $wl } | Sort-Object threads)) {
        "{0}t={1:N2}x" -f $r.threads, ($r.tps / $base)
    }
    Write-Host ("{0,-16} {1}" -f $wl, ($parts -join '  '))
}
Write-Host ""
Write-Host "raw result: $Out"
