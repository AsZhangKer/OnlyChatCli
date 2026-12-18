param(
    [Parameter(Mandatory=$true)][int]$TargetPid,
    [Parameter(Mandatory=$true)][string]$Text,
    [switch]$Enter
)

# Inject keystrokes into another process's console.
# SendKeys is useless here because the target console runs in raw mode.
# We AttachConsole then open CONIN$ (more reliable than GetStdHandle).

Add-Type @"
using System;
using System.Runtime.InteropServices;

public class ConInj {
    [StructLayout(LayoutKind.Explicit, CharSet=CharSet.Unicode)]
    public struct KEY_EVENT_RECORD {
        [FieldOffset(0)]  public int  bKeyDown;
        [FieldOffset(4)]  public ushort wRepeatCount;
        [FieldOffset(6)]  public ushort wVirtualKeyCode;
        [FieldOffset(8)]  public ushort wVirtualScanCode;
        [FieldOffset(10)] public char UnicodeChar;
        [FieldOffset(12)] public uint dwControlKeyState;
    }

    [StructLayout(LayoutKind.Explicit)]
    public struct INPUT_RECORD {
        [FieldOffset(0)] public ushort EventType;
        [FieldOffset(4)] public KEY_EVENT_RECORD KeyEvent;
    }

    [DllImport("kernel32.dll", SetLastError=true)]
    public static extern bool AttachConsole(uint dwProcessId);

    [DllImport("kernel32.dll", SetLastError=true)]
    public static extern bool FreeConsole();

    [DllImport("kernel32.dll", SetLastError=true, CharSet=CharSet.Unicode,
               EntryPoint="CreateFileW")]
    public static extern IntPtr CreateFile(
        string lpFileName, uint dwDesiredAccess, uint dwShareMode,
        IntPtr lpSecurityAttributes, uint dwCreationDisposition,
        uint dwFlagsAndAttributes, IntPtr hTemplateFile);

    [DllImport("kernel32.dll", SetLastError=true)]
    public static extern bool CloseHandle(IntPtr h);

    [DllImport("kernel32.dll", SetLastError=true, CharSet=CharSet.Unicode)]
    public static extern bool WriteConsoleInputW(
        IntPtr hConsoleInput, INPUT_RECORD[] lpBuffer,
        uint nLength, out uint lpNumberOfEventsWritten);
}
"@

$log = @()
$null = [ConInj]::FreeConsole()
$ok = [ConInj]::AttachConsole([uint32]$TargetPid)
$log += "attach=$ok"
if (-not $ok) {
    $log += "err=$([System.Runtime.InteropServices.Marshal]::GetLastWin32Error())"
    $log -join "`n"
    exit 1
}

# GENERIC_READ|GENERIC_WRITE = 0xC0000000, share=3, OPEN_EXISTING=3
# NOTE: PowerShell parses 0xC0000000 as a negative int32, so use uint32 explicitly
$GENERIC_RW = [uint32]3221225472
$SHARE_ALL = [uint32]3
$OPEN_EXISTING = [uint32]3
$ZERO = [uint32]0
$h = [ConInj]::CreateFile("CONIN$", $GENERIC_RW, $SHARE_ALL, [IntPtr]::Zero, $OPEN_EXISTING, $ZERO, [IntPtr]::Zero)
$log += "CONIN$ handle=$h"
if ($h -eq [IntPtr]::Zero -or $h -eq [IntPtr](-1)) {
    $log += "create err=$([System.Runtime.InteropServices.Marshal]::GetLastWin32Error())"
    [ConInj]::FreeConsole() | Out-Null
    $log -join "`n"
    exit 1
}

$script:failed = 0
function Write-Chars([string]$s) {
    foreach ($ch in $s.ToCharArray()) {
        $rec = New-Object ConInj+INPUT_RECORD
        $rec.EventType = 1
        $rec.KeyEvent.bKeyDown = 1
        $rec.KeyEvent.wRepeatCount = 1
        $rec.KeyEvent.wVirtualKeyCode = 0
        $rec.KeyEvent.wVirtualScanCode = 0
        $rec.KeyEvent.UnicodeChar = $ch
        $rec.KeyEvent.dwControlKeyState = 0
        $written = 0
        $r = [ConInj]::WriteConsoleInputW($h, @($rec), 1, [ref]$written)
        if (-not $r) { $script:failed++ }
    }
}

Write-Chars $Text
if ($Enter) { Write-Chars "`r" }

[ConInj]::CloseHandle($h) | Out-Null
[ConInj]::FreeConsole() | Out-Null
$log += "injected=$($Text.Length) enter=$Enter failed=$script:failed"
$log -join "`n"
