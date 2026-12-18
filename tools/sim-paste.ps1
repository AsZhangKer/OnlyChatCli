param(
    [Parameter(Mandatory=$true)][int]$TargetPid,
    [Parameter(Mandatory=$true)][string]$Text
)

# 把 Text 放进剪贴板，然后给目标控制台发 Ctrl+V，验证粘贴路径。
# 用法：powershell -ExecutionPolicy Bypass -File tools\sim-paste.ps1 -TargetPid 1234 -Text "hello"

Add-Type @"
using System;
using System.Runtime.InteropServices;

public class SimPaste {
    [DllImport("user32.dll")] public static extern void keybd_event(byte bVk, byte bScan, uint dwFlags, UIntPtr dwExtraInfo);
    [DllImport("user32.dll")] public static extern bool SetForegroundWindow(IntPtr h);
    [DllImport("user32.dll")] public static extern bool ShowWindow(IntPtr h, int c);
    [DllImport("user32.dll")] public static extern IntPtr GetForegroundWindow();
    [DllImport("user32.dll")] public static extern bool BringWindowToTop(IntPtr h);
    [DllImport("user32.dll")] public static extern uint GetWindowThreadProcessId(IntPtr h, out uint pid);
    [DllImport("user32.dll")] public static extern bool AttachThreadInput(uint a, uint b, bool f);
    [DllImport("kernel32.dll")] public static extern uint GetCurrentThreadId();

    public static bool ForceForeground(IntPtr hWnd) {
        IntPtr fg = GetForegroundWindow();
        if (fg == hWnd) return true;
        uint pid;
        uint fgThread = GetWindowThreadProcessId(fg, out pid);
        uint myThread = GetCurrentThreadId();
        bool attached = false;
        if (fgThread != 0 && fgThread != myThread) attached = AttachThreadInput(myThread, fgThread, true);
        ShowWindow(hWnd, 9);
        BringWindowToTop(hWnd);
        bool ok = SetForegroundWindow(hWnd);
        if (attached) AttachThreadInput(myThread, fgThread, false);
        return ok;
    }
}
"@

Set-Clipboard -Value $Text

$proc = Get-Process -Id $TargetPid -ErrorAction SilentlyContinue
if (-not $proc) { Write-Output "process not found"; exit 1 }
[SimPaste]::ForceForeground($proc.MainWindowHandle) | Out-Null
Start-Sleep -Milliseconds 400

$VK_CONTROL = 0x11
$VK_V = 0x56
[SimPaste]::keybd_event($VK_CONTROL, 0, 0, [UIntPtr]::Zero)
Start-Sleep -Milliseconds 40
[SimPaste]::keybd_event($VK_V, 0, 0, [UIntPtr]::Zero)
Start-Sleep -Milliseconds 40
[SimPaste]::keybd_event($VK_V, 0, 2, [UIntPtr]::Zero)
Start-Sleep -Milliseconds 40
[SimPaste]::keybd_event($VK_CONTROL, 0, 2, [UIntPtr]::Zero)
Write-Output "pasted"
