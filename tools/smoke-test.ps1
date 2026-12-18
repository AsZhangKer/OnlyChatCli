# Mistcraft Client 冒烟测试
#
# 覆盖：后端协议层（连接/聊天/补全/多会话/移动包）+ 前端链路（启动/事件/内存）
#
# 用法：
#   powershell -ExecutionPolicy Bypass -File tools\smoke-test.ps1
#   powershell -ExecutionPolicy Bypass -File tools\smoke-test.ps1 -ServerHost 127.0.0.1 -ServerPort 25565
# 默认连接本机，请先启动允许离线登录的 1.20.1 测试服。
#
# 说明：
#   - 只用具体 PID 结束自己启动的进程，绝不按名字批量结束
#   - 聊天测试统一用 /tell，不往公屏发消息

param(
    [string]$ServerHost = "127.0.0.1",
    [int]$ServerPort = 25565,
    [string]$Name = "SmokeBot"
)

$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $PSScriptRoot
Set-Location $root

$pass = 0
$fail = 0
function OK($msg)   { $script:pass++; Write-Host ("  [PASS] " + $msg) -ForegroundColor Green }
function BAD($msg)  { $script:fail++; Write-Host ("  [FAIL] " + $msg) -ForegroundColor Red }
function HEAD($msg) { Write-Host ("`n== " + $msg + " ==") -ForegroundColor Cyan }

function Assert-Contains($text, $pattern, $label) {
    if ($text -match [regex]::Escape($pattern)) { OK $label } else { BAD "$label  (未找到: $pattern)" }
}

# ── 0. 前置检查 ──
HEAD "前置检查"
if (Test-Path "bridge\mistcraft-bridge.exe") {
    $sz = (Get-Item "bridge\mistcraft-bridge.exe").Length
    OK ("后端存在 ({0:N2} MB)" -f ($sz / 1MB))
} else { BAD "缺少 bridge\mistcraft-bridge.exe"; exit 1 }
if (Test-Path "build\mistcraft.exe") { OK "前端存在" } else { BAD "缺少 build\mistcraft.exe"; exit 1 }

# ── 1. 后端协议层 ──
HEAD "后端协议层"

$psi = New-Object System.Diagnostics.ProcessStartInfo
$psi.FileName = "$root\bridge\mistcraft-bridge.exe"
$psi.RedirectStandardInput = $true
$psi.RedirectStandardOutput = $true
$psi.RedirectStandardError = $true
$psi.UseShellExecute = $false
$psi.CreateNoWindow = $true
$proc = New-Object System.Diagnostics.Process
$proc.StartInfo = $psi
[void]$proc.Start()
$bpid = $proc.Id

function Send($json) { $proc.StandardInput.WriteLine($json); $proc.StandardInput.Flush() }

Start-Sleep -Milliseconds 400

Send ('{"cmd":"ping","host":"' + $ServerHost + '","port":' + $ServerPort + ',"key":"smoke","version":"1.20.1","session":"main"}')
Start-Sleep -Milliseconds 1500

Send ('{"cmd":"connect","session":"s1","host":"' + $ServerHost + '","port":' + $ServerPort + ',"username":"' + $Name + '","version":"1.20.1","auth":"offline","cacheKey":"' + $Name + '"}')
Start-Sleep -Seconds 8

Send '{"cmd":"players","session":"s1"}'
Send '{"cmd":"tabcomplete","session":"s1","id":1,"text":"/tel"}'
Start-Sleep -Seconds 2

Send ('{"cmd":"command","session":"s1","text":"tell ' + $Name + ' smoke-ok"}')
Start-Sleep -Seconds 3

Send ('{"cmd":"connect","session":"s2","host":"' + $ServerHost + '","port":' + $ServerPort + ',"username":"' + $Name + '2","version":"1.20.1","auth":"offline","cacheKey":"' + $Name + '2"}')
Start-Sleep -Seconds 9

Send '{"cmd":"tabcomplete","session":"s1","id":2,"text":"/tel"}'
Start-Sleep -Seconds 2

Send '{"cmd":"disconnect","session":"s2"}'
Start-Sleep -Seconds 2
Send '{"cmd":"quit"}'

$stdout = $proc.StandardOutput.ReadToEnd()
$stderr = $proc.StandardError.ReadToEnd()
$proc.WaitForExit(8000) | Out-Null
if (-not $proc.HasExited) { Stop-Process -Id $bpid -Force -ErrorAction SilentlyContinue }

Assert-Contains $stdout '"ev":"ready"'                  "握手 ready"
Assert-Contains $stdout '"ok":true'                     "服务器 ping 成功"
Assert-Contains $stdout '"ev":"version"'                "版本事件"
Assert-Contains $stdout '"session":"s1","value":"playing"' "s1 进入游戏"
Assert-Contains $stdout '"ev":"players"'                "玩家列表"
Assert-Contains $stdout '"ev":"health"'                 "血量"
Assert-Contains $stdout '"ev":"stats"'                  "状态栏"
Assert-Contains $stdout '"gamemode":"'                  "游戏模式已填充"
Assert-Contains $stdout '"dimension":"minecraft:'       "维度已填充"
Assert-Contains $stdout '"ev":"position"'               "坐标"
Assert-Contains $stdout '"ev":"tabcomplete"'            "补全响应"
Assert-Contains $stdout '"match":"tell"'                "补全内容正确 (/tel → tell)"
Assert-Contains $stdout 'smoke-ok'                      "聊天发送往返"
Assert-Contains $stdout '"session":"s2","value":"playing"' "s2 多会话进入游戏"
Assert-Contains $stdout '"ev":"bye"'                    "优雅退出"

if ($stderr -match '\[move\] tick loop started') { OK "移动包循环已启动（反作弊兼容）" } else { BAD "移动包循环未启动" }
if ($stderr -match 'tick loop stopped')          { OK "移动包循环已停止" } else { BAD "移动包循环未停止" }
if ($stderr -notmatch 'panic|fatal')             { OK "无 panic/fatal" } else { BAD "日志里有 panic/fatal" }

# ── 2. 前端链路 ──
HEAD "前端链路"

$fp = Start-Process -FilePath "$root\build\mistcraft.exe" -WorkingDirectory "$root\build" `
    -ArgumentList "--connect","$ServerHost`:$ServerPort","--mcver","1.20.1","--name","SmokeFront" -PassThru
Start-Sleep -Seconds 16

$child = Get-CimInstance Win32_Process -Filter "ParentProcessId=$($fp.Id)" |
         Where-Object { $_.Name -eq "mistcraft-bridge.exe" }

if ($child) { OK ("前端拉起了 Go 后端 (pid={0})" -f $child.ProcessId) }
else        { BAD "前端没有拉起 mistcraft-bridge.exe" }

$fproc = Get-Process -Id $fp.Id -ErrorAction SilentlyContinue
if ($fproc) {
    $ws = [math]::Round($fproc.WorkingSet64 / 1MB, 1)
    if ($ws -lt 15) { OK "前端内存 ${ws} MB" } else { BAD "前端内存偏高 ${ws} MB" }
} else { BAD "前端进程已退出" }

if ($child) {
    $bproc = Get-Process -Id $child.ProcessId -ErrorAction SilentlyContinue
    if ($bproc) {
        $ws = [math]::Round($bproc.WorkingSet64 / 1MB, 1)
        if ($ws -lt 40) { OK "后端内存 ${ws} MB" } else { BAD "后端内存偏高 ${ws} MB" }
    }
}

$clog = ""
if (Test-Path "$root\build\client.log") { $clog = Get-Content "$root\build\client.log" -Raw }
Assert-Contains $clog '"ev":"state","session":"s1","value":"playing"' "前端收到 playing"
Assert-Contains $clog '"ev":"players"'  "前端收到玩家列表"
Assert-Contains $clog '"ev":"stats"'    "前端收到状态栏"
Assert-Contains $clog '"ev":"health"'   "前端收到血量"
Assert-Contains $clog '"ev":"message"'  "前端收到聊天"

$blog = ""
if (Test-Path "$root\build\bridge.log") { $blog = Get-Content "$root\build\bridge.log" -Raw }
Assert-Contains $blog "bridge ready"        "后端启动"
Assert-Contains $blog "joined session"      "后端已连接"
Assert-Contains $blog "[move] tick loop started" "后端移动包已启动"

# ── 清理（只按具体 PID）──
if ($child) { Stop-Process -Id $child.ProcessId -Force -ErrorAction SilentlyContinue }
Stop-Process -Id $fp.Id -Force -ErrorAction SilentlyContinue

# ── 汇总 ──
Write-Host ""
Write-Host ("=" * 50)
if ($fail -eq 0) {
    Write-Host ("冒烟测试全部通过（{0} 项）" -f $pass) -ForegroundColor Green
    exit 0
} else {
    Write-Host ("通过 {0} 项，失败 {1} 项" -f $pass, $fail) -ForegroundColor Red
    exit 1
}
