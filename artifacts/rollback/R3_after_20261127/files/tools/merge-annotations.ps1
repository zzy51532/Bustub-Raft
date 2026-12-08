# merge-annotations.ps1
#
# Merge worker-produced annotation files (annotations\ch*.md) into the main doc.
#
# Worker file format (repeated per block):
#   @@ENTRY
#   @@LINE 1480                                  (hint; used only as a tie-breaker)
#   @@ANCHOR <a line that identifies the code block>
#   @@EXTRA <optional second line, used to disambiguate>
#   **<book> 代码解读**
#   ... note body ...
#   @@END
#
# Accepted anchor conventions (both are handled):
#   (a) the first non-empty line AFTER the code block's closing fence  -> note is
#       inserted right before that anchor line;
#   (b) the LAST CODE LINE inside the block                            -> the note is
#       inserted right after that block's closing fence.
#   Which one applies is decided by counting fences above the anchor line.
#
# Rules
#   - A block that already carries a note is skipped (reported as SKIP).
#   - Ambiguous anchors are resolved with @@EXTRA, then with @@LINE (nearest);
#     anything still ambiguous is reported and left untouched.
#   - Insertions are applied bottom-up so earlier line numbers stay valid.
#   - A timestamped backup is written before any change.
#
# Usage:
#   powershell -NoProfile -ExecutionPolicy Bypass -File tools\merge-annotations.ps1 [-WhatIf] [-Verbose-list]
#
# ASCII-only on purpose (Windows PowerShell 5.1 reads .ps1 as ANSI).

param(
    [string]$Doc = "",
    [string]$NotesDir = "",
    [switch]$WhatIf,
    [switch]$ShowAll
)

$ErrorActionPreference = "Stop"

if ([string]::IsNullOrWhiteSpace($Doc)) {
    $root = Split-Path -Parent $PSScriptRoot
    $cand = Get-ChildItem -Path $root -Filter "*.md" -File |
            Where-Object { $_.Name -cmatch '^BusTub_' } |
            Sort-Object Length -Descending | Select-Object -First 1
    if ($null -eq $cand) { Write-Host "doc not found" -ForegroundColor Red; exit 1 }
    $Doc = $cand.FullName
}
if ([string]::IsNullOrWhiteSpace($NotesDir)) { $NotesDir = Join-Path (Split-Path -Parent $PSScriptRoot) "annotations" }

$utf8 = New-Object System.Text.UTF8Encoding($false)
$lines = New-Object System.Collections.ArrayList
foreach ($l in [System.IO.File]::ReadAllLines($Doc, [System.Text.Encoding]::UTF8)) { [void]$lines.Add($l) }

$marker = [char]::ConvertFromUtf32(0x1F4D6)
function Test-Fence([string]$s) { return ($s -match '^\s*```') }

# ---------- parse worker files ----------
$entries = New-Object System.Collections.ArrayList
$files = @()
if (Test-Path $NotesDir) { $files = Get-ChildItem -Path $NotesDir -Filter "ch*.md" -File | Sort-Object Name }

foreach ($f in $files) {
    $fl = [System.IO.File]::ReadAllLines($f.FullName, [System.Text.Encoding]::UTF8)
    $state = "out"; $anchor = ""; $extra = ""; $lineHint = 0
    $body = New-Object System.Collections.ArrayList
    foreach ($ln in $fl) {
        # NOTE: do NOT use switch + continue here. In PowerShell, `continue` inside a
        # switch does not skip the statements that follow the switch, so the @@-control
        # lines would leak into the note body. Use a plain if/elseif chain instead.
        if     ($ln -match '^@@ENTRY')        { $state = "in"; $anchor = ""; $extra = ""; $lineHint = 0; $body = New-Object System.Collections.ArrayList }
        elseif ($ln -match '^@@ANCHOR (.*)$') { $anchor = $Matches[1] }
        elseif ($ln -match '^@@EXTRA (.*)$')  { $extra = $Matches[1] }
        elseif ($ln -match '^@@LINE (\d+)$')  { $lineHint = [int]$Matches[1] }
        elseif ($ln -match '^@@END') {
            if ($anchor -ne "" -and $body.Count -gt 0) {
                [void]$entries.Add([pscustomobject]@{
                    File = $f.Name; Anchor = $anchor; Extra = $extra; Hint = $lineHint; Body = ($body -join "`n")
                })
            }
            $state = "out"
        }
        elseif ($state -eq "in") { [void]$body.Add($ln) }
    }
}

if ($entries.Count -eq 0) { Write-Host "no entries found in $NotesDir" -ForegroundColor Yellow; exit 0 }

# ---------- fence parity table (is a line inside a code block?) ----------
$fenceCount = New-Object 'int[]' $lines.Count
$run = 0
for ($i = 0; $i -lt $lines.Count; $i++) {
    if (Test-Fence $lines[$i]) { $run++ }
    $fenceCount[$i] = $run
}

function Resolve-Insert([string]$anchor, [string]$extra, [int]$hint) {
    # returns @{ Pos = <index to insert before>; Kind = 'after-fence'|'inside-block'; Count = <candidates> }
    $occ = @()
    for ($i = 0; $i -lt $lines.Count; $i++) { if ($lines[$i] -ceq $anchor) { $occ += $i } }
    if ($occ.Count -eq 0) { return $null }

    $res = @()
    foreach ($c in $occ) {
        $before = if ($c -gt 0) { $fenceCount[$c - 1] } else { 0 }
        $isFenceLine = ($lines[$c] -match '^\s*```')

        if ($isFenceLine -and (($before % 2) -eq 0)) {
            # The anchor IS the opening fence of the NEXT block. The note belongs right
            # before it, i.e. immediately after the PREVIOUS block's closing fence.
            for ($j = $c - 1; $j -ge 0 -and $j -ge $c - 40; $j--) {
                if ($lines[$j].Trim().Length -eq 0) { continue }
                if ($lines[$j] -match '^\s*```\s*$') {
                    $res += [pscustomobject]@{ Pos = $c; Kind = "before-next-fence"; AnchorLine = $c }
                }
                break
            }
        } elseif ($isFenceLine -and (($before % 2) -eq 1)) {
            # The anchor is a CLOSING fence: the note goes right after it.
            $res += [pscustomobject]@{ Pos = $c + 1; Kind = "after-close-fence"; AnchorLine = $c }
        } elseif (($before % 2) -eq 1) {
            # Anchor is a code line inside a block: insert after that block's closing fence.
            $k = -1
            for ($j = $c + 1; $j -lt $lines.Count; $j++) { if (Test-Fence $lines[$j]) { $k = $j; break } }
            if ($k -ge 0) { $res += [pscustomobject]@{ Pos = $k + 1; Kind = "inside-block"; AnchorLine = $c } }
        } else {
            # Prose after a block: only qualifies when a *bare* closing fence sits above.
            for ($j = $c - 1; $j -ge 0 -and $j -ge $c - 40; $j--) {
                if ($lines[$j].Trim().Length -eq 0) { continue }
                if ($lines[$j] -match '^\s*```\s*$') {
                    $res += [pscustomobject]@{ Pos = $c; Kind = "after-fence"; AnchorLine = $c }
                }
                break
            }
        }
    }
    if ($res.Count -eq 0) { return $null }

    # already annotated? look up to 60 lines above the insertion point
    $fresh = @()
    foreach ($r in $res) {
        $has = $false
        for ($j = $r.Pos - 1; $j -ge 0 -and $j -ge $r.Pos - 60; $j--) {
            if ($lines[$j].Trim().Length -eq 0) { continue }
            if ($lines[$j].StartsWith("**") -and $lines[$j].Contains($marker)) { $has = $true; break }
            if (Test-Fence $lines[$j]) { break }
        }
        if (-not $has) { $fresh += $r }
    }
    if ($fresh.Count -eq 0) { return [pscustomobject]@{ Pos = -1; Kind = "already"; Count = $res.Count } }

    $pool = $fresh
    if ($pool.Count -gt 1 -and $extra -ne "") {
        $p2 = @()
        foreach ($r in $pool) {
            for ($j = $r.Pos - 1; $j -ge 0 -and $j -ge $r.Pos - 20; $j--) {
                if ($lines[$j] -ceq $extra) { $p2 += $r; break }
                if (Test-Fence $lines[$j]) { break }
            }
        }
        if ($p2.Count -ge 1) { $pool = $p2 }
    }
    if ($pool.Count -gt 1 -and $hint -gt 0) {
        $best = $pool | Sort-Object { [Math]::Abs($_.Pos - $hint) } | Select-Object -First 1
        if ([Math]::Abs($best.Pos - $hint) -lt 800) { $pool = @($best) }
    }
    if ($pool.Count -gt 1) { return [pscustomobject]@{ Pos = -2; Kind = "ambiguous"; Count = $pool.Count } }

    return [pscustomobject]@{ Pos = $pool[0].Pos; Kind = $pool[0].Kind; Count = 1 }
}

# ---------- plan ----------
$ins = New-Object System.Collections.ArrayList
$problems = New-Object System.Collections.ArrayList
$stats = @{ Insert = 0; Already = 0; NotFound = 0; Ambiguous = 0 }

foreach ($e in $entries) {
    $r = Resolve-Insert $e.Anchor $e.Extra $e.Hint
    if ($null -eq $r) { $stats.NotFound++; [void]$problems.Add("NOT FOUND    $($e.File): $($e.Anchor)"); continue }
    if ($r.Kind -eq "already") { $stats.Already++; [void]$problems.Add("SKIP         $($e.File): $($e.Anchor)"); continue }
    if ($r.Kind -eq "ambiguous") { $stats.Ambiguous++; [void]$problems.Add("AMBIGUOUS x$($r.Count)  $($e.File): $($e.Anchor)"); continue }
    $stats.Insert++
    [void]$ins.Add([pscustomobject]@{ Pos = $r.Pos; Note = $e.Body; File = $e.File; Anchor = $e.Anchor })
}

# ---------- report ----------
Write-Host ""
Write-Host ("doc            : {0}  ({1} lines)" -f $Doc, $lines.Count)
Write-Host ("entries parsed : {0}  from {1} file(s)" -f $entries.Count, $files.Count)
Write-Host ("to insert      : {0}" -f $stats.Insert) -ForegroundColor Green
Write-Host ("skipped        : {0} (already annotated)" -f $stats.Already)
Write-Host ("not found      : {0}" -f $stats.NotFound) -ForegroundColor $(if ($stats.NotFound -eq 0) { "Gray" } else { "Yellow" })
Write-Host ("ambiguous      : {0}" -f $stats.Ambiguous) -ForegroundColor $(if ($stats.Ambiguous -eq 0) { "Gray" } else { "Yellow" })
if ($ShowAll) { foreach ($p in $problems) { Write-Host ("  {0}" -f $p) } }
else { foreach ($p in ($problems | Select-Object -First 15)) { Write-Host ("  {0}" -f $p) }; if ($problems.Count -gt 15) { Write-Host ("  ... {0} more (-ShowAll)" -f ($problems.Count - 15)) } }

if ($ins.Count -eq 0) { exit $(if ($problems.Count -eq 0) { 0 } else { 1 }) }

if (-not $WhatIf) {
    $bak = "$Doc.bak-" + (Get-Date -Format "yyyyMMdd-HHmmss")
    [System.IO.File]::WriteAllText($bak, ($lines -join "`r`n") + "`r`n", $utf8)
    Write-Host ("backup         : {0}" -f $bak)
    foreach ($it in ($ins | Sort-Object Pos -Descending)) {
        $block = @("", $it.Note)
        $lines.InsertRange($it.Pos, [string[]]$block)
    }
    [System.IO.File]::WriteAllText($Doc, ($lines -join "`r`n") + "`r`n", $utf8)
    Write-Host ("written        : {0} lines" -f $lines.Count) -ForegroundColor Green
}

exit $(if ($problems.Count -eq 0) { 0 } else { 1 })
