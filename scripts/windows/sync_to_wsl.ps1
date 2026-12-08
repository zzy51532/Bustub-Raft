# 把 Windows 工作区的源码同步到 WSL 的 /root/bustub（增量、只同步源码目录）
# 用法：
#   powershell -ExecutionPolicy Bypass -File .\scripts\windows\sync_to_wsl.ps1
#   powershell -ExecutionPolicy Bypass -File .\scripts\windows\sync_to_wsl.ps1 -Full   # 连 third_party 一起
param(
  [switch]$Full,
  [string]$Distro = 'Ubuntu',
  [string]$Dest = '/home/administrator/bustub'
)

$ErrorActionPreference = 'Stop'
$srcPosix = '/mnt/c/Users/Administrator/Desktop/bustub-master'
$dirs = 'src test tools scripts CMakeLists.txt'
if ($Full) { $dirs = "$dirs third_party cmake build_support" }

$script = "set -e; mkdir -p $Dest; cd '$srcPosix'; " +
          "tar -cf - $dirs 2>/dev/null | tar -xf - -C $Dest; " +
          "echo 'synced:'; du -sh $Dest; ls $Dest | head -12"

Write-Host "== 同步 $srcPosix -> ${Distro}:$Dest ==" -ForegroundColor Cyan
& wsl.exe -d $Distro -u administrator -- bash -lc $script
if ($LASTEXITCODE -ne 0) {
  Write-Host "同步失败（exit $LASTEXITCODE）" -ForegroundColor Red
  exit 1
}
Write-Host "`n下一步：" -ForegroundColor Green
Write-Host "  wsl -d $Distro -- bash -lc `"cd $Dest && bash scripts/linux/build.sh --no-test`""
