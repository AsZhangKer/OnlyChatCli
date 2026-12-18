param(
    [Parameter(Mandatory=$true)][int]$TargetPid,
    [Parameter(Mandatory=$true)][string]$Action,   # wheelUp | wheelDown | click
    [int]$X = -1,
    [int]$Y = -1
)

# Drive the mouse over a target window using real input events.
# Console apps in raw mode receive these as MOUSE_EVENT records.

Add-Type @"
using System;
using System.Runtime.InteropServices;
public class SimMouse {
    [DllImport("user32.dll")] public static extern void mouse_event(uint dwFlags, int dx, int dy, uint dwData, UIntPtr dwExtraInfo);
    [DllImport("user32.dll")] public static extern bool SetCursorPos(int x, int y);
    [DllImport("user32.dll")] public static extern bool GetCursorPos(out POINT p);
    [DllImport("user32.dll")] public static extern bool SetForegroundWindow(IntPtr h);
    [DllImport("user32.dll")] public static extern bool ShowWindow(IntPtr h, int c);
    [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr h, out RECT r);
    [StructLayout(LayoutKind.Sequential)] public struct POINT { public int X; public int Y; }
    [StructLayout(LayoutKind.Sequential)] public struct RECT { public int Left; public int Top; public int Right; public int Bottom; }
}
"@

$proc = Get-Process -Id $TargetPid -ErrorAction SilentlyContinue
if (-not $proc) { Write-Output "process not found"; exit 1 }
$h = $proc.MainWindowHandle
[SimMouse]::ShowWindow($h, 9) | Out-Null
[SimMouse]::SetForegroundWindow($h) | Out-Null
Start-Sleep -Milliseconds 400

$rect = New-Object SimMouse+RECT
[SimMouse]::GetWindowRect($h, [ref]$rect) | Out-Null
if ($X -lt 0) { $X = $rect.Left + [int](($rect.Right - $rect.Left) / 2) }
if ($Y -lt 0) { $Y = $rect.Top + [int](($rect.Bottom - $rect.Top) / 2) }

[SimMouse]::SetCursorPos($X, $Y) | Out-Null
Start-Sleep -Milliseconds 250

switch ($Action) {
    'wheelUp'   { [SimMouse]::mouse_event(0x0800, 0, 0, 120, [UIntPtr]::Zero) }
    'wheelDown' { [SimMouse]::mouse_event(0x0800, 0, 0, [uint32]4294967176, [UIntPtr]::Zero) }
    'click' {
        [SimMouse]::mouse_event(0x0002, 0, 0, 0, [UIntPtr]::Zero)
        Start-Sleep -Milliseconds 40
        [SimMouse]::mouse_event(0x0004, 0, 0, 0, [UIntPtr]::Zero)
    }
    default { Write-Output "unknown action: $Action"; exit 1 }
}
Start-Sleep -Milliseconds 200
Write-Output "action=$Action at ($X,$Y) window=($($rect.Left),$($rect.Top))-($($rect.Right),$($rect.Bottom))"
