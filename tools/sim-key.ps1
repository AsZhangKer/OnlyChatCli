param(
    [Parameter(Mandatory=$true)][int]$TargetPid,
    [Parameter(Mandatory=$true)][string]$Text,
    [switch]$Enter
)

# Send keystrokes to a target console window.
# Console apps in raw mode ignore SendInput's KEYEVENTF_UNICODE, so we use
# keybd_event with virtual key codes. ForceForeground attaches to the current
# foreground thread so Windows actually lets us take focus.

Add-Type @"
using System;
using System.Runtime.InteropServices;

public class SimKey {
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
        if (fgThread != 0 && fgThread != myThread) {
            attached = AttachThreadInput(myThread, fgThread, true);
        }
        ShowWindow(hWnd, 9);
        BringWindowToTop(hWnd);
        bool ok = SetForegroundWindow(hWnd);
        if (attached) AttachThreadInput(myThread, fgThread, false);
        return ok;
    }
}
"@

$proc = Get-Process -Id $TargetPid -ErrorAction SilentlyContinue
if (-not $proc) { Write-Output "process not found"; exit 1 }
$h = $proc.MainWindowHandle
[SimKey]::ForceForeground($h) | Out-Null
Start-Sleep -Milliseconds 350
$fg = [SimKey]::GetForegroundWindow()
Write-Output "foreground=$fg target=$h match=$($fg -eq $h)"

$VK = @{
    'a'=0x41;'b'=0x42;'c'=0x43;'d'=0x44;'e'=0x45;'f'=0x46;'g'=0x47;'h'=0x48;'i'=0x49;
    'j'=0x4A;'k'=0x4B;'l'=0x4C;'m'=0x4D;'n'=0x4E;'o'=0x4F;'p'=0x50;'q'=0x51;'r'=0x52;
    's'=0x53;'t'=0x54;'u'=0x55;'v'=0x56;'w'=0x57;'x'=0x58;'y'=0x59;'z'=0x5A;
    '0'=0x30;'1'=0x31;'2'=0x32;'3'=0x33;'4'=0x34;'5'=0x35;'6'=0x36;'7'=0x37;'8'=0x38;'9'=0x39;
    ' '=0x20;'-'=0xBD;'_'=0xBD;'.'=0xBE;'/'=0xBF;':'=0xBA;';'=0xBA
}

$SPECIAL = @{
    '{F1}'=0x70; '{F2}'=0x71; '{F3}'=0x72; '{F4}'=0x73; '{F5}'=0x74;
    '{F6}'=0x75; '{F7}'=0x76; '{F8}'=0x77; '{F9}'=0x78; '{F10}'=0x79;
    '{F11}'=0x7A; '{F12}'=0x7B;
    '{UP}'=0x26; '{DOWN}'=0x28; '{LEFT}'=0x25; '{RIGHT}'=0x27;
    '{ESC}'=0x1B; '{TAB}'=0x09; '{ENTER}'=0x0D; '{BACK}'=0x08;
    '{HOME}'=0x24; '{END}'=0x23; '{PGUP}'=0x21; '{PGDN}'=0x22;
    '{DEL}'=0x2E; '{INS}'=0x2D;
}

function PressVk([byte]$vk) {
    [SimKey]::keybd_event($vk, 0, 0, [UIntPtr]::Zero)
    Start-Sleep -Milliseconds 30
    [SimKey]::keybd_event($vk, 0, 2, [UIntPtr]::Zero)
    Start-Sleep -Milliseconds 30
}

$i = 0
$sent = 0
while ($i -lt $Text.Length) {
    $matched = $false
    if ($Text[$i] -eq '{') {
        $close = $Text.IndexOf('}', $i)
        if ($close -gt $i) {
            $token = $Text.Substring($i, $close - $i + 1).ToUpper()
            if ($SPECIAL.ContainsKey($token)) {
                PressVk ([byte]$SPECIAL[$token])
                $sent++
                $i = $close + 1
                $matched = $true
            }
        }
    }
    if (-not $matched) {
        $ch = [string]$Text[$i]
        if ($VK.ContainsKey($ch)) {
            PressVk ([byte]$VK[$ch])
            $sent++
        }
        $i++
    }
}
if ($Enter) { PressVk 0x0D }
Write-Output "sent=$sent enter=$Enter"
