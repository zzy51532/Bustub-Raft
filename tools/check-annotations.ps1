# check-annotations.ps1
#
# Audit: does every FUNCTIONAL code block in the lab-analysis doc have a
# "code reading" note (the book-emoji marker block) right below it?
#
# Usage:  powershell -NoProfile -ExecutionPolicy Bypass -File tools\check-annotations.ps1
#
# ASCII-ONLY ON PURPOSE: Windows PowerShell 5.1 reads .ps1 as ANSI, so any
# non-ASCII literal in this file would be mangled. The doc is located by
# wildcard instead of by name, and the marker is compared by code point.

param(
    [string]$Doc = "",
    [switch]$ListAll
)

$ErrorActionPreference = "Stop"

if ([string]::IsNullOrWhiteSpace($Doc)) {
    $root = Split-Path -Parent $PSScriptRoot
    # -Filter is case-insensitive on Windows, so filter again with -cmatch:
    # we want the lab-analysis doc (largest file whose name starts with "BusTub_").
    $cand = Get-ChildItem -Path $root -Filter "*.md" -File |
            Where-Object { $_.Name -cmatch '^BusTub_' } |
            Sort-Object Length -Descending | Select-Object -First 1
    if ($null -eq $cand) { Write-Host "doc not found under $root" -ForegroundColor Red; exit 1 }
    $Doc = $cand.FullName
}

$lines = [System.IO.File]::ReadAllLines($Doc, [System.Text.Encoding]::UTF8)
$marker = [char]::ConvertFromUtf32(0x1F4D6)          # book emoji
$boxLo = [int][char]0x2500; $boxHi = [int][char]0x257F  # box-drawing range

function Test-BoxDrawing([string]$s) {
    foreach ($ch in $s.ToCharArray()) {
        $c = [int][char]$ch
        if ($c -ge $boxLo -and $c -le $boxHi) { return $true }
    }
    return $false
}

$total = 0; $functional = 0; $annotated = 0
$perChapter = @{}
$missing = New-Object System.Collections.ArrayList
$openLine = -1
$chapter = "Front"

for ($i = 0; $i -lt $lines.Count; $i++) {
    $ln = $lines[$i]

    # chapter tracking: section headings look like "## 3.5 something"
    if ($ln -match '^#{1,2}\s*(\d+)\.\d') { $chapter = "Ch$($Matches[1])" }
    elseif ($ln -match '^#\s{1,3}\S' -and $ln -notmatch '^#{2,}') { $chapter = "Part" }

    if ($ln -match '^\s*```') {
        if ($openLine -lt 0) { $openLine = $i; continue }

        $total++
        $body = @()
        if ($i - 1 -ge $openLine + 1) { $body = $lines[($openLine + 1)..($i - 1)] }
        $text = ($body -join "`n")

        $looksLikeCpp = ($text -match ';' -or $text -match '\{') -and (-not (Test-BoxDrawing $text))
        $looksLikeShell = ($text -match '^\s*(\$|PS>|Set-Location|cmake|ninja|ctest|pwsh|powershell|g\+\+|cl |\.\\|\./)') -or
                          ($text -match '^\s*#\s*\d\)') -or
                          ($text -match '^\s*--\s') -or
                          ($text -match '(?m)^\s*(Set-Location|cd |Get-|Select-|Copy-Item|Remove-Item)\b') -or
                          ($text -match '^\s*(statement|query)\s+(ok|error)') -or
                          ($text -match '(?m)^\s*----')
        $isFunc = $looksLikeCpp -and (-not $looksLikeShell)

        $after = ""
        for ($k = $i + 1; $k -lt [Math]::Min($i + 6, $lines.Count); $k++) {
            if ($lines[$k].Trim().Length -gt 0) { $after = $lines[$k]; break }
        }
        $hasNote = $after.StartsWith("**") -and $after.Contains($marker)

        if (-not $perChapter.ContainsKey($chapter)) {
            $perChapter[$chapter] = [pscustomobject]@{ Func = 0; Annotated = 0; Skipped = 0 }
        }

        if ($isFunc) {
            $functional++
            $perChapter[$chapter].Func++
            if ($hasNote) { $annotated++; $perChapter[$chapter].Annotated++ }
            else {
                $first = ""
                foreach ($b in $body) { if ($b.Trim().Length -gt 0) { $first = $b.Trim(); break } }
                if ($first.Length -gt 58) { $first = $first.Substring(0, 58) }
                [void]$missing.Add([pscustomobject]@{ Chapter = $chapter; Line = $openLine + 1; First = $first })
            }
        } else {
            $perChapter[$chapter].Skipped++
        }
        $openLine = -1
    }
}

Write-Host ""
Write-Host "=== annotation coverage ===" -ForegroundColor Cyan
Write-Host ("doc               : {0}" -f $Doc)
Write-Host ("code blocks total : {0}" -f $total)
Write-Host ("functional blocks : {0}" -f $functional)
Write-Host ("annotated         : {0}" -f $annotated)
$missCount = $functional - $annotated
Write-Host ("MISSING           : {0}" -f $missCount) -ForegroundColor $(if ($missCount -eq 0) { "Green" } else { "Yellow" })
Write-Host ""
Write-Host "group (func / annotated / non-code-skipped)"
foreach ($k in ($perChapter.Keys | Sort-Object)) {
    $v = $perChapter[$k]
    $flag = if ($v.Func -eq $v.Annotated) { "OK " } else { "-> " }
    Write-Host ("  {0} {1,-6} {2,3} / {3,3} / {4,3}" -f $flag, $k, $v.Func, $v.Annotated, $v.Skipped)
}

if ($missing.Count -gt 0) {
    Write-Host ""
    Write-Host "missing blocks (line : first code line) - first 60" -ForegroundColor Yellow
    $show = if ($ListAll) { $missing } else { $missing | Select-Object -First 60 }
    foreach ($m in $show) { Write-Host ("  {0,5}  [{1}] {2}" -f $m.Line, $m.Chapter, $m.First) }
    if ($missing.Count -gt 60 -and -not $ListAll) { Write-Host ("  ... and {0} more (use -ListAll)" -f ($missing.Count - 60)) }
}

exit $(if ($missCount -eq 0) { 0 } else { 1 })
