param(
    [string]$BuildDir = "",
    [string]$WorkDir = ""
)

$ErrorActionPreference = "Continue"
$Root = (Resolve-Path (Join-Path $PSScriptRoot "..\..")).Path
if ([string]::IsNullOrWhiteSpace($BuildDir)) { $BuildDir = Join-Path $Root "build" }
if ([string]::IsNullOrWhiteSpace($WorkDir)) { $WorkDir = Join-Path $Root "artifacts\windows-smoke" }
$bin = Join-Path $BuildDir "bin"
$replicationd = Join-Path $bin "replicationd.exe"
$raftctl = Join-Path $bin "raftctl.exe"
if (-not (Test-Path -LiteralPath $replicationd) -or -not (Test-Path -LiteralPath $raftctl)) {
    Write-Error "找不到 $replicationd 或 $raftctl；先构建：cmake --build build -j"
    exit 1
}

Remove-Item -LiteralPath $WorkDir -Recurse -Force -ErrorAction SilentlyContinue
New-Item -ItemType Directory -Force -Path $WorkDir | Out-Null

function Get-FreePort {
    $listener = [System.Net.Sockets.TcpListener]::new([System.Net.IPAddress]::Loopback, 0)
    $listener.Start()
    $port = $listener.LocalEndpoint.Port
    $listener.Stop()
    return $port
}

$raftPorts = @(); 1..3 | ForEach-Object { $raftPorts += Get-FreePort }
$metricsPorts = @(); 1..3 | ForEach-Object { $metricsPorts += Get-FreePort }
$peerList = (0..2 | ForEach-Object { "$($_):127.0.0.1:$($raftPorts[$_])" }) -join ","
Write-Output "[win] build=$BuildDir"
Write-Output "[win] raft ports: $($raftPorts -join ',')"
Write-Output "[win] metrics ports: $($metricsPorts -join ',')"

$procs = @()
try {
    for ($i = 0; $i -lt 3; $i++) {
        $base = Join-Path $WorkDir "node$i"
        New-Item -ItemType Directory -Force -Path $base | Out-Null
        $daemonArgs = @(
            "--id", "$i", "--port", "$($raftPorts[$i])", "--peers", $peerList,
            "--data-dir", (Join-Path $base "wal"),
            "--snapshot-dir", (Join-Path $base "snap"),
            "--hard-state", (Join-Path $base "hard_state.bin"),
            "--state-machine", "kv",
            "--metrics-port", "$($metricsPorts[$i])",
            "--log-level", "warn",
            "--idle-ms", "0"
        )
        $p = Start-Process -FilePath $replicationd -ArgumentList $daemonArgs `
            -PassThru -WindowStyle Hidden `
            -RedirectStandardOutput (Join-Path $base "stdout.log") `
            -RedirectStandardError (Join-Path $base "stderr.log")
        $procs += $p
        Write-Output "[win] started node$i pid=$($p.Id)"
    }

    $basePorts = @()
    foreach ($p in $raftPorts) { $basePorts += @("--port", "$p") }

    $leader = $null
    for ($attempt = 0; $attempt -lt 200; $attempt++) {
        Start-Sleep -Milliseconds 50
        $out = & $raftctl @basePorts --leader 2>$null
        if ($LASTEXITCODE -eq 0 -and $out) { $leader = "$out".Trim(); break }
    }
    if (-not $leader) { Write-Error "3 节点没有选出 leader"; exit 1 }
    Write-Output "[win] leader port: $leader"

    Write-Output "[win] status:"
    & $raftctl @basePorts --status

    $proposed = $false
    for ($attempt = 0; $attempt -lt 50 -and -not $proposed; $attempt++) {
        $out = & $raftctl @basePorts --propose "k=v" 2>&1
        if ($LASTEXITCODE -eq 0) { $proposed = $true; Write-Output "[win] propose: $out" }
        else { Start-Sleep -Milliseconds 50 }
    }
    if (-not $proposed) { Write-Error "propose 失败"; exit 1 }

    Write-Output "[win] query: $(& $raftctl @basePorts --query 'k')"
    Write-Output "[win] snapshot: $(& $raftctl @basePorts --snapshot)"

    $metricBody = $null
    foreach ($m in $metricsPorts) {
        try {
            $body = (Invoke-WebRequest -UseBasicParsing -Uri "http://127.0.0.1:$m/metrics" -TimeoutSec 3).Content
            if ($body -match 'raft_role\{node="[0-9]+"\}\s+2') { $metricBody = $body }
        } catch { }
    }
    if ($metricBody) {
        Write-Output "[win] metrics sample:"
        $metricBody -split "`n" | Select-String -Pattern "raft_(role|term|commit_index|apply_lag|rpc_requests_total|lease_valid)" | Select-Object -First 8
    } else {
        Write-Output "[win] metrics: no leader-role metrics captured"
    }
    Write-Output "[win] OK"
}
finally {
    foreach ($p in $procs) {
        try { Stop-Process -Id $p.Id -Force -ErrorAction SilentlyContinue } catch { }
    }
    Start-Sleep -Milliseconds 300
}
