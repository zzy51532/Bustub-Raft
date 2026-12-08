# repair-ch9.ps1 -- positional insertion of the ch9 note bodies.
#
# The ch9 worker keyed its @@ANCHOR values to a post-merge document state, so the
# normal anchor-based merge cannot place them. Its notes are however written in
# document order, so we map them positionally onto the still-unannotated functional
# code blocks of chapter 9.
#
# ASCII-only (Windows PowerShell 5.1 reads .ps1 as ANSI).

param([switch]$WhatIf)

$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $PSScriptRoot
$doc = (Get-ChildItem -Path $root -Filter "*.md" -File | Where-Object { $_.Name -cmatch '^BusTub_' } |
        Sort-Object Length -Descending | Select-Object -First 1).FullName
$notes = Join-Path $root "annotations\ch9.md"

$utf8 = New-Object System.Text.UTF8Encoding($false)
$lines = New-Object System.Collections.ArrayList
foreach ($l in [System.IO.File]::ReadAllLines($doc, [System.Text.Encoding]::UTF8)) { [void]$lines.Add($l) }
$marker = [char]::ConvertFromUtf32(0x1F4D6)

# ---- parse ch9 note bodies in file order ----
$fl = [System.IO.File]::ReadAllLines($notes, [System.Text.Encoding]::UTF8)
$bodies = New-Object System.Collections.ArrayList
$state = "out"; $body = New-Object System.Collections.ArrayList
foreach ($ln in $fl) {
    if ($ln -match '^@@ENTRY') { $state = "in"; $body = New-Object System.Collections.ArrayList }
    elseif ($ln -match '^@@END') {
        if ($body.Count -gt 0) { [void]$bodies.Add(($body -join "`n")) }
        $state = "out"
    }
    elseif ($state -eq "in" -and $ln -notmatch '^@@') { [void]$body.Add($ln) }
}
Write-Host ("note bodies parsed : {0}" -f $bodies.Count)

# ---- find chapter 9 range and its functional blocks ----
$chStart = -1; $chEnd = $lines.Count
for ($i = 0; $i -lt $lines.Count; $i++) {
    if ($lines[$i] -match '^#\s+\S' -and $lines[$i] -notmatch '^#{2,}') {
        if ($chStart -lt 0) { $chStart = $i } else { $chEnd = $i; break }
    }
}
# chapter 9 = the block whose heading text contains "9" as the chapter number; locate by section headings
$c9Start = -1
for ($i = 0; $i -lt $lines.Count; $i++) { if ($lines[$i] -match '^#{1,2}\s*9\.0') { $c9Start = $i; break } }
$c9End = $lines.Count
for ($i = $c9Start; $i -lt $lines.Count; $i++) { if ($lines[$i] -match '^#{1,2}\s*10\.0') { $c9End = $i; break } }
if ($c9Start -lt 0) { Write-Host "chapter 9 not found" -ForegroundColor Red; exit 1 }
Write-Host ("chapter 9 range     : lines {0}..{1}" -f ($c9Start + 1), $c9End)

$targets = New-Object System.Collections.ArrayList
$open = -1
for ($i = $c9Start; $i -lt $c9End; $i++) {
    if ($lines[$i] -match '^\s*```') {
        if ($open -lt 0) { $open = $i; continue }
        # closing fence at $i -- decide whether this block counts as functional code
        $body2 = @(); if ($i - 1 -ge $open + 1) { $body2 = $lines[($open + 1)..($i - 1)] }
        $text = ($body2 -join "`n")
        $isFunc = ($text -match ';' -or $text -match '\{') -and ($text -notmatch '^\s*(statement|query)')
        $after = ""
        for ($k = $i + 1; $k -lt [Math]::Min($i + 5, $lines.Count); $k++) { if ($lines[$k].Trim().Length -gt 0) { $after = $lines[$k]; break } }
        $hasNote = $after.StartsWith("**") -and $after.Contains($marker)
        if ($isFunc -and -not $hasNote) {
            [void]$targets.Add([pscustomobject]@{ CloseFence = $i; First = ($body2 | Where-Object { $_.Trim().Length -gt 0 } | Select-Object -First 1) })
        }
        $open = -1
    }
}
Write-Host ("unannotated blocks  : {0}" -f $targets.Count)
foreach ($t in $targets) { Write-Host ("  fence@{0}  {1}" -f ($t.CloseFence + 1), $t.First.Substring(0, [Math]::Min(50, $t.First.Length))) }

if ($targets.Count -eq 0) { exit 0 }
if ($bodies.Count -lt $targets.Count) { Write-Host "not enough note bodies -- aborting" -ForegroundColor Red; exit 1 }

if (-not $WhatIf) {
    $bak = "$doc.bak-" + (Get-Date -Format "yyyyMMdd-HHmmss")
    [System.IO.File]::WriteAllText($bak, ($lines -join "`r`n") + "`r`n", $utf8)
    Write-Host ("backup              : {0}" -f $bak)
    # Insert BOTTOM-UP: inserting at a lower position first would shift every later
    # target's line number and the remaining notes would land in the wrong places.
    for ($k = $targets.Count - 1; $k -ge 0; $k--) {
        $pos = $targets[$k].CloseFence + 1
        $lines.InsertRange($pos, [string[]]@("", $bodies[$k]))
    }
    [System.IO.File]::WriteAllText($doc, ($lines -join "`r`n") + "`r`n", $utf8)
    Write-Host ("inserted            : {0} notes" -f $targets.Count) -ForegroundColor Green
}
