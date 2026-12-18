# 打发布包：把开发目录的产物同步到发布目录，再压成 zip
#
# 用法：
#   powershell -ExecutionPolicy Bypass -File tools\pack-release.ps1
#   powershell -ExecutionPolicy Bypass -File tools\pack-release.ps1 -SkipZip
#
# 说明：
#   - 只同步固定几个文件，不做整目录镜像，避免把 node_modules 之类带进去
#   - 发布目录里已有的 config.ini / 使用说明.txt 不会被覆盖（用户可能在用）
#   - 打包前会检查有没有残留的后端进程，有就提醒（不自动杀）

param(
    [string]$Source = "",
    [string]$Target = (Join-Path ([Environment]::GetFolderPath('DesktopDirectory')) 'MistcraftClient-Go'),
    [string]$Zip = (Join-Path ([Environment]::GetFolderPath('DesktopDirectory')) 'MistcraftClient-Go.zip'),
    [switch]$SkipZip
)

$ErrorActionPreference = "Stop"
if ($Source -eq "") { $Source = Split-Path -Parent $PSScriptRoot }

$need = @(
    @{ From = "build\mistcraft.exe";        To = "build\mistcraft.exe";                 Req = $true  },
    @{ From = "bridge\mistcraft-bridge.exe";      To = "bridge\mistcraft-bridge.exe";        Req = $true  },
    @{ From = "bridge\mistcraft-bridge-rust.exe"; To = "bridge\mistcraft-bridge-rust.exe";  Req = $false },
    @{ From = "bridge\mistcraft-bridge-12111.exe"; To = "bridge\mistcraft-bridge-12111.exe"; Req = $false },
    @{ From = "bridge\mistcraft-bridge-1218.exe"; To = "bridge\mistcraft-bridge-1218.exe"; Req = $false },
    @{ From = "bridge\mistcraft-bridge-1215.exe"; To = "bridge\mistcraft-bridge-1215.exe"; Req = $false },
    @{ From = "bridge\bridge.js";          To = "bridge\bridge.js";                     Req = $false },
    @{ From = "bridge\package.json";       To = "bridge\package.json";                  Req = $false }
)

Write-Host "源目录:   $Source" -ForegroundColor Cyan
Write-Host "发布目录: $Target" -ForegroundColor Cyan
Write-Host ""

# 源文件检查
$missing = @()
foreach ($n in $need) {
    $p = Join-Path $Source $n.From
    if (-not (Test-Path $p)) {
        if ($n.Req) { $missing += $n.From } else { Write-Host "  [跳过] 缺少 $($n.From)" -ForegroundColor DarkYellow }
    }
}
if ($missing.Count -gt 0) {
    Write-Host "缺少必需文件，无法打包：" -ForegroundColor Red
    $missing | ForEach-Object { Write-Host "  - $_" -ForegroundColor Red }
    exit 1
}

# 目标目录
foreach ($sub in @("build", "bridge")) {
    $d = Join-Path $Target $sub
    if (-not (Test-Path $d)) { New-Item -ItemType Directory -Path $d -Force | Out-Null }
}

# 复制
foreach ($n in $need) {
    $from = Join-Path $Source $n.From
    if (-not (Test-Path $from)) { continue }
    $to = Join-Path $Target $n.To
    Copy-Item $from $to -Force
    $mb = "{0:N2} MB" -f ((Get-Item $to).Length / 1MB)
    Write-Host ("  [同步] {0,-32} {1}" -f $n.To, $mb) -ForegroundColor Green
}

# 残留进程提醒
$procs = Get-Process mistcraft,mistcraft-bridge -ErrorAction SilentlyContinue
if ($procs) {
    Write-Host ""
    Write-Host "注意：检测到仍在运行的进程，打包时这些 exe 可能不是最新：" -ForegroundColor Yellow
    $procs | ForEach-Object { Write-Host ("   pid={0} {1}" -f $_.Id, $_.ProcessName) -ForegroundColor Yellow }
}

# 目录总体积
$files = Get-ChildItem $Target -Recurse -File
$dirMB = [math]::Round(($files | Measure-Object -Property Length -Sum).Sum / 1MB, 2)
Write-Host ""
Write-Host ("发布目录: {0} 个文件, {1} MB" -f $files.Count, $dirMB) -ForegroundColor Cyan

if ($SkipZip) {
    Write-Host "已按要求跳过打 zip" -ForegroundColor DarkGray
    exit 0
}

# 打 zip
if (Test-Path $Zip) {
    try {
        Remove-Item $Zip -Force
    } catch {
        Write-Host "旧的 zip 删不掉（可能被占用），换个名字写" -ForegroundColor Yellow
        $Zip = $Zip -replace '\.zip$', ("-" + (Get-Date -Format "HHmmss") + ".zip")
    }
}
Compress-Archive -Path (Join-Path $Target "*") -DestinationPath $Zip -CompressionLevel Optimal
$zipMB = "{0:N2} MB" -f ((Get-Item $Zip).Length / 1MB)
Write-Host ("压缩包: {0}  {1}" -f $Zip, $zipMB) -ForegroundColor Green
