# 重启后一键装 Ubuntu + 编译 + 跑测试（需要管理员）
# 用法：powershell -ExecutionPolicy Bypass -File .\scripts\windows\after_reboot.ps1
#Requires -RunAsAdministrator
$ErrorActionPreference = 'Continue'

$distro = 'Ubuntu'
$srcPosix = '/mnt/c/Users/Administrator/Desktop/bustub-master'
$dst = '/home/administrator/bustub'

function Step($msg) { Write-Host "`n== $msg ==" -ForegroundColor Cyan }
function Fail($msg) { Write-Host $msg -ForegroundColor Red; exit 1 }

Step '检查 Windows 功能'
$vmp = (Get-WindowsOptionalFeature -Online -FeatureName VirtualMachinePlatform).State
$wslf = (Get-WindowsOptionalFeature -Online -FeatureName Microsoft-Windows-Subsystem-Linux).State
Write-Host "  VirtualMachinePlatform = $vmp"
Write-Host "  Microsoft-Windows-Subsystem-Linux = $wslf"
if ($vmp -ne 'Enabled' -or $wslf -ne 'Enabled') {
  Fail '功能还没生效。先运行 scripts\windows\enable_wsl.ps1，然后重启。'
}

Step '检查 WSL 运行时'
$wslVersion = (& wsl.exe --version 2>&1 | Out-String) -replace "`0", ''
if ($LASTEXITCODE -ne 0) {
  Write-Host '  WSL 运行时不可用，尝试安装/更新 ...'
  & wsl.exe --update 2>&1 | Out-Host
  & wsl.exe --install --no-distribution 2>&1 | Out-Host
} else {
  $first = ($wslVersion -split "`r?`n" | Where-Object { $_ -match '\S' } | Select-Object -First 1)
  Write-Host "  已可用：$first"
}

Step "检查 $distro 是否已安装"
$list = (& wsl.exe -l -q 2>$null | Out-String) -replace "`0", ''
if ($list -notmatch [regex]::Escape($distro)) {
  Write-Host "  未安装，开始安装 $distro（需要联网，可能要几分钟）..."
  & wsl.exe --install -d $distro --no-launch 2>&1 | Out-Host
  if ($LASTEXITCODE -ne 0) {
    Fail "安装 $distro 失败。可手动打开 Microsoft Store 搜索 Ubuntu 安装，或在管理员 PowerShell 执行：wsl --install -d $distro"
  }
} else {
  Write-Host "  已安装：$distro"
}

Step '安装编译依赖'
& wsl.exe -d $distro -u root -- bash -lc "export DEBIAN_FRONTEND=noninteractive; apt-get update -qq && apt-get install -y -qq build-essential cmake ninja-build git" 2>&1 | Select-Object -Last 5 | Out-Host

Step '复制项目到 WSL 家目录（排除 build/ 与 Windows 二进制）'
$cp = "rm -rf $dst && mkdir -p $dst && cd '$srcPosix' && " +
      "tar -cf - --exclude=build --exclude='*.exe' . | (cd $dst && tar -xf -) && " +
      "ls $dst | head -20"
& wsl.exe -d $distro -u root -- bash -lc $cp 2>&1 | Out-Host

Step '编译 + 单测 + 多进程 demo'
& wsl.exe -d $distro -u root -- bash -lc "cd $dst && bash scripts/linux/build.sh" 2>&1 | Out-Host

Step '结果'
if ($LASTEXITCODE -eq 0) {
  Write-Host '全部通过。' -ForegroundColor Green
  Write-Host "以后进入：wsl -d $distro；项目在 $dst" -ForegroundColor Green
} else {
  Write-Host '构建或测试失败，日志见上面输出。' -ForegroundColor Yellow
  Write-Host "手动排查：wsl -d $distro -u root，然后 cd $dst && bash scripts/linux/build.sh" -ForegroundColor Yellow
}
