# BusTub hand-write practice: compile and run the self-test.
#
#   pwsh -File build-and-run.ps1                  -> build YOUR implementation in src/
#   pwsh -File build-and-run.ps1 -UseReference    -> build the reference solution in reference/
#
# This script is ASCII-only on purpose (Windows PowerShell 5.1 reads .ps1 as ANSI).

param(
    [switch]$UseReference
)

$ErrorActionPreference = "Stop"

$gpp = "C:\mingw\mingw-w64-gcc-13.2-stable-r40\bin\g++.exe"
if (-not (Test-Path $gpp)) {
    $cmd = Get-Command g++ -ErrorAction SilentlyContinue
    if ($null -eq $cmd) {
        Write-Host "g++ not found. Edit this script and set `$gpp to your MinGW g++.exe path." -ForegroundColor Red
        exit 1
    }
    $gpp = $cmd.Source
}

$root = Split-Path -Parent $MyInvocation.MyCommand.Path
$build = Join-Path $root "build"
New-Item -ItemType Directory -Force -Path $build | Out-Null

$inc = if ($UseReference) { "reference" } else { "src" }
$exeName = if ($UseReference) { "hw_tests_ref.exe" } else { "hw_tests.exe" }
$exe = Join-Path $build $exeName

Write-Host "source dir : $inc" -ForegroundColor Cyan
Write-Host "compiling with $gpp ..." -ForegroundColor Cyan
& $gpp -std=c++17 -O1 -g -Wall -Wextra -Wno-unused-parameter -I (Join-Path $root $inc) `
    -o $exe (Join-Path $root "$inc\hw.cpp") (Join-Path $root "tests\main.cpp")
if ($LASTEXITCODE -ne 0) {
    Write-Host "COMPILE FAILED" -ForegroundColor Red
    exit 1
}

Write-Host "running ..." -ForegroundColor Cyan
& $exe
exit $LASTEXITCODE
