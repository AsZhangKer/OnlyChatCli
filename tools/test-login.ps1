# 正版登录联调测试
#
# 作用：拉起 Go 后端走一遍微软设备码登录，把授权码和每一步实时打出来。
# 授权码出现后需要人工去 https://www.microsoft.com/link 输入。
#
# 用法：
#   powershell -ExecutionPolicy Bypass -File tools\test-login.ps1 -Account 你的邮箱@outlook.com
#   powershell -ExecutionPolicy Bypass -File tools\test-login.ps1 -Account xx@xx.com -TimeoutSeconds 600
#
# 说明：脚本只发起登录和打印过程，不做任何代授权操作。

param(
    [Parameter(Mandatory = $true)][string]$Account,
    [int]$TimeoutSeconds = 600
)

$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $PSScriptRoot
$bridge = Join-Path $root "bridge\mistcraft-bridge.exe"

if (-not (Test-Path $bridge)) {
    Write-Host "找不到 $bridge" -ForegroundColor Red
    exit 1
}

$outFile = Join-Path $env:TEMP "mistcraft-login-out.jsonl"
if (Test-Path $outFile) { Remove-Item $outFile -Force }

$psi = New-Object System.Diagnostics.ProcessStartInfo
$psi.FileName = $bridge
$psi.RedirectStandardInput = $true
$psi.RedirectStandardOutput = $true
$psi.RedirectStandardError = $false    # stderr 直接继承
$psi.UseShellExecute = $false
$psi.CreateNoWindow = $true

$proc = New-Object System.Diagnostics.Process
$proc.StartInfo = $psi
[void]$proc.Start()

# stdout 异步写到文件：比在脚本里 Peek/ReadLine 可靠得多，
# 之前那版就是因为读不到 msa_code 事件才误报"没拿到授权码"。
# 注意必须带 FileShare.ReadWrite，否则脚本自己也读不了这个文件。
$fs = New-Object System.IO.FileStream(
    $outFile,
    [System.IO.FileMode]::Create,
    [System.IO.FileAccess]::Write,
    [System.IO.FileShare]::ReadWrite)
$copyTask = $proc.StandardOutput.BaseStream.CopyToAsync($fs)

Start-Sleep -Milliseconds 400

$loginCmd = '{"cmd":"login","session":"main","account":"' + $Account + '"}'
Write-Host "[测试] 账户: $Account"
$proc.StandardInput.WriteLine($loginCmd)
$proc.StandardInput.Flush()

$deadline = (Get-Date).AddSeconds($TimeoutSeconds)
$gotCode = $false
$finished = $false
$seen = 0

while ((Get-Date) -lt $deadline) {
    Start-Sleep -Milliseconds 400

    if (-not (Test-Path $outFile)) { continue }
    $lines = @(Get-Content $outFile -Encoding UTF8 -ErrorAction SilentlyContinue)
    if ($lines.Count -le $seen) { continue }

    for ($i = $seen; $i -lt $lines.Count; $i++) {
        $line = $lines[$i]
        if ([string]::IsNullOrWhiteSpace($line)) { continue }

        if ($line -match '"ev":"msa_code"') {
            $gotCode = $true
            try {
                $obj = $line | ConvertFrom-Json
                Write-Host ""
                Write-Host "================================================" -ForegroundColor Yellow
                Write-Host "  请去浏览器完成授权（有时间限制，尽快）" -ForegroundColor Yellow
                Write-Host "================================================" -ForegroundColor Yellow
                Write-Host "  地址: https://www.microsoft.com/link"
                Write-Host ("  授权码: {0}" -f $obj.userCode) -ForegroundColor Green
                Write-Host "================================================" -ForegroundColor Yellow
                Write-Host ""
            } catch {
                Write-Host $line
            }
        }

        if ($line -match '"ev":"login"' -and $line -notmatch '"stage":"start"') {
            $finished = $true
            Write-Host ""
            Write-Host "[测试] 登录流程结束:" -ForegroundColor Cyan
            Write-Host "  $line"
        }
    }
    $seen = $lines.Count
    if ($finished) { break }
}

try { $proc.StandardInput.WriteLine('{"cmd":"quit"}'); $proc.StandardInput.Flush() } catch { }
Start-Sleep -Milliseconds 600
if (-not $proc.HasExited) { Stop-Process -Id $proc.Id -Force -ErrorAction SilentlyContinue }
try { $fs.Close() } catch { }

Write-Host ""
if ($finished) {
    Write-Host "[结果] 登录流程有明确结果（见上方 login 事件）" -ForegroundColor Green
    exit 0
} elseif ($gotCode) {
    Write-Host "[结果] 发出过授权码但没等到最终结果（可能超时或没完成授权）" -ForegroundColor Yellow
    exit 2
} else {
    Write-Host "[结果] 连授权码都没拿到，检查能否访问 login.microsoftonline.com" -ForegroundColor Red
    exit 1
}
