$ErrorActionPreference = 'Continue'
$exe = Join-Path $PSScriptRoot 'target\release\mistcraft-bridge.exe'
if (-not (Test-Path $exe)) { Write-Output "EXE not found"; exit 1 }

$psi = New-Object System.Diagnostics.ProcessStartInfo
$psi.FileName = $exe
$psi.WorkingDirectory = $PSScriptRoot
$psi.RedirectStandardInput = $true
$psi.RedirectStandardOutput = $true
$psi.RedirectStandardError = $true
$psi.UseShellExecute = $false
$psi.CreateNoWindow = $true
$p = [System.Diagnostics.Process]::Start($psi)

Start-Sleep -Milliseconds 1500

$first = $p.StandardOutput.ReadLineAsync()
if ($first.Wait(5000)) { Write-Output ("READY: " + $first.Result) }

$connect = '{"cmd":"connect","session":"s1","host":"example.com","port":25565,"username":"RustBridgeTest","version":"26.3","auth":"offline","cacheKey":"RustBridgeTest"}'
$p.StandardInput.WriteLine($connect)
$p.StandardInput.Flush()

$deadline = (Get-Date).AddSeconds(40)
while ((Get-Date) -lt $deadline) {
    $t = $p.StandardOutput.ReadLineAsync()
    if ($t.Wait(2000)) {
        if ($t.Result) { Write-Output ("EV: " + $t.Result) }
    }
    if ($p.HasExited) { Write-Output "PROC EXITED"; break }
}

$p.StandardInput.Close()
Start-Sleep -Milliseconds 400
if (-not $p.HasExited) { try { $p.Kill() } catch {} }
Write-Output "=== STDERR TAIL ==="
$err = $p.StandardError.ReadToEnd()
($err -split "`n" | Select-Object -Last 10) | ForEach-Object { $_.Trim() }
