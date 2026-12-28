# Drives the app window on Windows the way a person would: type an address, press Enter, click the screen.
# Run after smoke.ps1, in the same folder: it uses the pairing saved in .\v and .\h. Screenshots go to .\out.
$ErrorActionPreference = 'Continue'
Add-Type -AssemblyName System.Windows.Forms, System.Drawing
Add-Type @'
using System; using System.Runtime.InteropServices;
public static class W {
  [StructLayout(LayoutKind.Sequential)] public struct R { public int L, T, Rt, B; }
  [StructLayout(LayoutKind.Sequential)] public struct P { public int X, Y; }
  [DllImport("user32.dll")] public static extern bool SetProcessDPIAware();
  [DllImport("user32.dll")] public static extern bool SetForegroundWindow(IntPtr h);
  [DllImport("user32.dll")] public static extern bool GetClientRect(IntPtr h, out R r);
  [DllImport("user32.dll")] public static extern bool ClientToScreen(IntPtr h, ref P p);
  [DllImport("user32.dll")] public static extern bool SetCursorPos(int x, int y);
  [DllImport("user32.dll")] public static extern void mouse_event(uint f, uint x, uint y, uint d, UIntPtr e);
}
'@
[W]::SetProcessDPIAware() | Out-Null
function Shot($name) {
  $b = [System.Windows.Forms.SystemInformation]::VirtualScreen
  $i = New-Object System.Drawing.Bitmap $b.Width, $b.Height
  $g = [System.Drawing.Graphics]::FromImage($i)
  $g.CopyFromScreen($b.Location, [System.Drawing.Point]::Empty, $b.Size)
  $i.Save("$PWD\out\$name.png")
}
$bad = 0
function Check($name, $ok) { if ($ok) { "ok    $name" } else { "FAIL  $name"; $script:bad++ } }
function Viewers { @(Get-CimInstance Win32_Process -Filter "Name='bloodvnc.exe'" | Where-Object { $_.CommandLine -match '[" ]view[" ]' }) }

$env:BLOODVNC_DATA = "$PWD\h"
$server = Start-Process "$PWD\bloodvnc.exe" 'host' -PassThru -RedirectStandardOutput out\w-host.txt -RedirectStandardError out\w-host-err.txt
Start-Sleep 3
$env:BLOODVNC_DATA = "$PWD\v"
$win = Start-Process "$PWD\bloodvnc-window.exe" -PassThru -RedirectStandardError out\w-window-err.txt
Start-Sleep 6
$win.Refresh(); $h = $win.MainWindowHandle
Check 'window can be found' ($h -ne [IntPtr]::Zero)
Check 'window takes focus' ([W]::SetForegroundWindow($h))
Start-Sleep 1
[System.Windows.Forms.SendKeys]::SendWait('127.0.0.1'); Start-Sleep 1; Shot 'w1-typed'
[System.Windows.Forms.SendKeys]::SendWait('{ENTER}'); Start-Sleep 4; Shot 'w2-screens'
$r = New-Object W+R; [W]::GetClientRect($h, [ref]$r) | Out-Null
$p = New-Object W+P; $p.X = [int]($r.Rt / 2); $p.Y = [int]($r.B * 0.2); [W]::ClientToScreen($h, [ref]$p) | Out-Null
[W]::SetCursorPos($p.X, $p.Y) | Out-Null; Start-Sleep -Milliseconds 300
[W]::mouse_event(2, 0, 0, 0, [UIntPtr]::Zero); [W]::mouse_event(4, 0, 0, 0, [UIntPtr]::Zero)
Start-Sleep 6; Shot 'w3-opened'
Get-CimInstance Win32_Process -Filter "Name='bloodvnc.exe'" | ForEach-Object { "running: $($_.CommandLine)" }
Check 'clicking the screen opens one viewer' (@(Viewers).Count -eq 1)
Viewers | ForEach-Object { Stop-Process -Id $_.ProcessId -Force }
Start-Sleep 2; Shot 'w4-lost'
$cpu = (Get-Process -Id $win.Id).CPU; Start-Sleep 10; $win.Refresh()
"idle window: $([math]::Round((Get-Process -Id $win.Id).CPU - $cpu, 3)) CPU seconds in 10 s, $([int]($win.WorkingSet64 / 1MB)) MB"
$win.CloseMainWindow() | Out-Null; Start-Sleep 3
Check 'closing the window ends it' $win.HasExited
Stop-Process $win, $server -Force -ErrorAction SilentlyContinue
Get-Content out\w-*-err.txt, out\w-host.txt
exit $bad
