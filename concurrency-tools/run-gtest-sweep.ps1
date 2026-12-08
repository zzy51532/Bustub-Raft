# ===========================================================================
#  Run every gtest executable in build\test sequentially and summarize.
#  Usage:  powershell -NoProfile -ExecutionPolicy Bypass -File run-gtest-sweep.ps1
#  Note: ASCII only (Windows PowerShell 5.1 parses .ps1 in the OEM code page).
# ===========================================================================
$ErrorActionPreference = 'Continue'
$repo = 'C:\Users\Administrator\Desktop\bustub-master'
$testDir = Join-Path $repo 'build\test'
$logFile = Join-Path $env:TEMP 'gtest-sweep.txt'
if (Test-Path $logFile) { Remove-Item $logFile -Force }

Set-Location $testDir
$exes = Get-ChildItem $testDir -Filter '*_test.exe' | Sort-Object Name
$summary = @()
foreach ($exe in $exes) {
    $out = Join-Path $env:TEMP ("gt_" + $exe.BaseName + ".log")
    $sw = [Diagnostics.Stopwatch]::StartNew()
    & $exe.FullName > $out 2>&1
    $sw.Stop()
    $code = $LASTEXITCODE
    $text = Get-Content $out -Raw -ErrorAction SilentlyContinue
    $passed = 0; $failed = 0
    if ($text -match '\[  PASSED  \] (\d+) test') { $passed = [int]$Matches[1] }
    if ($text -match '\[  FAILED  \] (\d+) test') { $failed = [int]$Matches[1] }
    $line = "{0,-46} exit={1,-3} passed={2,-4} failed={3,-3} {4:N1}s" -f $exe.BaseName, $code, $passed, $failed, $sw.Elapsed.TotalSeconds
    $summary += $line
    Add-Content -Path $logFile -Value $line
    Write-Host $line
}

Write-Host ''
Write-Host '=== totals ==='
$totalPassed = 0; $totalFailed = 0; $badExes = 0
foreach ($line in $summary) {
    if ($line -match 'passed=(\d+)\s+failed=(\d+)') { $totalPassed += [int]$Matches[1]; $totalFailed += [int]$Matches[2] }
    if ($line -notmatch 'exit=0\s') { $badExes++ }
}
$tail = "TOTAL passed=$totalPassed failed=$totalFailed suites_with_nonzero_exit=$badExes"
Write-Host $tail
Add-Content -Path $logFile -Value $tail
