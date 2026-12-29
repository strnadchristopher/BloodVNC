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

# With a tray icon, closing hides the window. Without one there'd be no way back, so it ends.
function Tray($app) { @(Get-CimInstance Win32_Process -Filter "ParentProcessId=$($app.Id)" | Where-Object { $_.CommandLine -match '[" ]tray' }).Count -gt 0 }
function CloseIt($app, $name) {
  $app.Refresh(); $tray = Tray $app; "tray icon: $tray"
  $app.CloseMainWindow() | Out-Null; Start-Sleep 4; $app.Refresh()
  if ($tray) { Check "$name goes to the tray" (-not $app.HasExited -and $app.MainWindowHandle -eq [IntPtr]::Zero) } else { Check "$name ends without a tray" $app.HasExited }
  $tray
}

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
CloseIt $win 'closing the window' | Where-Object { $_ -is [string] }
Stop-Process $win -Force -ErrorAction SilentlyContinue

# First meeting: a computer that has never paired, a wrong code, then the right one. All typed in the window.
New-Item -ItemType Directory -Force n | Out-Null
$env:BLOODVNC_DATA = "$PWD\h"; $code = (& .\bloodvnc.exe code | Out-String) -replace '\D', ''
Check 'host gives an 8 digit code' ($code.Length -eq 8)
$env:BLOODVNC_DATA = "$PWD\n"
$new = Start-Process "$PWD\bloodvnc-window.exe" -PassThru -RedirectStandardError out\w-new-err.txt
Start-Sleep 6; $new.Refresh(); [W]::SetForegroundWindow($new.MainWindowHandle) | Out-Null; Start-Sleep 1
[System.Windows.Forms.SendKeys]::SendWait('127.0.0.1{ENTER}'); Start-Sleep 4; Shot 'w5-pair'
$wrong = '{0:D8}' -f (([int]$code + 1) % 100000000)
[System.Windows.Forms.SendKeys]::SendWait("$wrong{ENTER}"); Start-Sleep 4; Shot 'w6-wrong-code'
Check 'a wrong code does not pair' (-not (& .\bloodvnc.exe hosts | Out-String).Contains('127.0.0.1'))
# A wrong guess uses the code up, so ask for the new one.
$env:BLOODVNC_DATA = "$PWD\h"; $code = (& .\bloodvnc.exe code | Out-String) -replace '\D', ''; $env:BLOODVNC_DATA = "$PWD\n"
[System.Windows.Forms.SendKeys]::SendWait("$code{ENTER}"); Start-Sleep 5; Shot 'w7-paired'
Check 'the right code pairs' ((& .\bloodvnc.exe hosts | Out-String).Contains('127.0.0.1'))
Stop-Process $new -Force -ErrorAction SilentlyContinue

# Sharing from the window itself, by its switch. It sits above the 48 pixel "Paired devices" row, which shows once a device has paired.
Stop-Process $server -Force -ErrorAction SilentlyContinue; Start-Sleep 1
$env:BLOODVNC_DATA = "$PWD\h"
$share = Start-Process "$PWD\bloodvnc-window.exe" -PassThru -RedirectStandardError out\w-share-err.txt
Start-Sleep 6; $share.Refresh(); $h = $share.MainWindowHandle; [W]::SetForegroundWindow($h) | Out-Null
[W]::GetClientRect($h, [ref]$r) | Out-Null
$p.X = $r.Rt - 69; $p.Y = $r.B - 106; [W]::ClientToScreen($h, [ref]$p) | Out-Null
[W]::SetCursorPos($p.X, $p.Y) | Out-Null; Start-Sleep -Milliseconds 300
[W]::mouse_event(2, 0, 0, 0, [UIntPtr]::Zero); [W]::mouse_event(4, 0, 0, 0, [UIntPtr]::Zero)
Start-Sleep 5; Shot 'w8-sharing'
$env:BLOODVNC_DATA = "$PWD\v"; & .\bloodvnc.exe list 127.0.0.1 | Out-Null
Check 'the switch really shares this computer' ($LASTEXITCODE -eq 0)
$said = CloseIt $share 'closing while sharing'; $said | Where-Object { $_ -is [string] }
& .\bloodvnc.exe list 127.0.0.1 | Out-Null
Check 'sharing lasts exactly as long as the app' (($LASTEXITCODE -eq 0) -eq $said[-1])
Shot 'w9-closed'
Stop-Process $share -Force -ErrorAction SilentlyContinue; Start-Sleep 3
Check 'nothing is left when the app dies' (@(Get-Process bloodvnc -ErrorAction SilentlyContinue).Count -eq 0)
Stop-Process $win, $share, $server -Force -ErrorAction SilentlyContinue
Get-Content out\w-*-err.txt, out\w-host.txt
exit $bad
