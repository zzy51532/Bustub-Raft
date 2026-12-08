# Build and run the 6 extra reference implementations (SPSC / CAS / Rule of 5 / shared_ptr / TopK / merge sort).
# Usage: pwsh -File run-extra.ps1
# ASCII-only on purpose (Windows PowerShell 5.1 reads .ps1 as ANSI).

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
$exe = Join-Path $build "extra.exe"

Write-Host "compiling with $gpp ..." -ForegroundColor Cyan
& $gpp -std=c++17 -O1 -g -Wall -Wextra -o $exe (Join-Path $root "extra\extra.cpp")
if ($LASTEXITCODE -ne 0) {
    Write-Host "COMPILE FAILED" -ForegroundColor Red
    exit 1
}

Write-Host "running ..." -ForegroundColor Cyan
& $exe
exit $LASTEXITCODE
