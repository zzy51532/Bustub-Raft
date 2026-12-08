# 启用 WSL2 所需的两个 Windows 功能（需要管理员）
# 用法：powershell -ExecutionPolicy Bypass -File .\scripts\windows\enable_wsl.ps1
#Requires -RunAsAdministrator
$ErrorActionPreference = 'Stop'

function Show-Feature($name) {
  $f = Get-WindowsOptionalFeature -Online -FeatureName $name
  Write-Host ("  {0,-40} {1}" -f $name, $f.State)
  return $f.State
}

Write-Host '== 当前状态 ==' -ForegroundColor Cyan
$s1 = Show-Feature 'Microsoft-Windows-Subsystem-Linux'
$s2 = Show-Feature 'VirtualMachinePlatform'

if ($s1 -eq 'Enabled' -and $s2 -eq 'Enabled') {
  Write-Host "`n两个功能都已启用，直接重启即可（如果还没重启过）。" -ForegroundColor Green
  exit 0
}

Write-Host "`n== 启用功能（/norestart，不会自动重启）==" -ForegroundColor Cyan
if ($s1 -ne 'Enabled') {
  Write-Host '  启用 Microsoft-Windows-Subsystem-Linux ...'
  & dism.exe /online /enable-feature /featurename:Microsoft-Windows-Subsystem-Linux /all /norestart | Out-Host
}
if ($s2 -ne 'Enabled') {
  Write-Host '  启用 VirtualMachinePlatform ...'
  & dism.exe /online /enable-feature /featurename:VirtualMachinePlatform /all /norestart | Out-Host
}

Write-Host "`n== 完成，需要重启才生效 ==" -ForegroundColor Yellow
Write-Host '重启后执行：'
Write-Host '  powershell -ExecutionPolicy Bypass -File .\scripts\windows\after_reboot.ps1' -ForegroundColor Green
