# Runs the Windows build against itself and saves screenshots and logs in .\out. Used by CI.
$ErrorActionPreference = 'Continue'
New-Item -ItemType Directory -Force out, h, v | Out-Null
Add-Type -AssemblyName System.Windows.Forms, System.Drawing
function Shot($name) {
  $b = [System.Windows.Forms.SystemInformation]::VirtualScreen
  $i = New-Object System.Drawing.Bitmap $b.Width, $b.Height
  $g = [System.Drawing.Graphics]::FromImage($i)
  $g.CopyFromScreen($b.Location, [System.Drawing.Point]::Empty, $b.Size)
  $i.Save("$PWD\out\$name.png")
}
$bad = 0
function Check($name, $ok) { if ($ok) { "ok    $name" } else { "FAIL  $name"; $script:bad++ } }
$app = "$PWD\bloodvnc.exe"

$env:BLOODVNC_DATA = "$PWD\h"
$server = Start-Process $app 'host' -PassThru -RedirectStandardOutput out\host.txt -RedirectStandardError out\host-err.txt
Start-Sleep 3
$code = & $app code
$env:BLOODVNC_DATA = "$PWD\v"
$pair = & $app pair 127.0.0.1 $code 2>&1 | Out-String
Check 'pair' ($pair -match 'Paired'); $pair
$list = & $app list 127.0.0.1 2>&1 | Out-String
Check 'screen list' ($list -match 'monitors'); $list

# Something that moves, so there are frames to send.
$move = Start-Process powershell '-NoProfile -Command "1..4000 | % { $_; sleep -m 15 }"' -PassThru
$view = Start-Process $app 'view 127.0.0.1 --stats --size 1280x720' -PassThru -RedirectStandardOutput out\view.txt -RedirectStandardError out\view-err.txt
Start-Sleep 10
Shot 'view'
Check 'viewer stays open' (-not $view.HasExited)
Get-Process bloodvnc | Select-Object Id, CPU, @{n='MB';e={[int]($_.WorkingSet64 / 1MB)}} | Format-Table | Out-String
Stop-Process $view, $move -Force -ErrorAction SilentlyContinue
$stats = (Get-Content out\view.txt, out\view-err.txt | Out-String); $stats
Check 'pictures arrive' ($stats -match 'fps [1-9]')

$win = Start-Process "$PWD\bloodvnc-window.exe" -PassThru -RedirectStandardError out\window-err.txt
Start-Sleep 6
Shot 'window'
Check 'app window stays open' (-not $win.HasExited)
if ($win.HasExited) {
  $env:BLOOD_UI_FORCE_WARP = '1'
  $win = Start-Process "$PWD\bloodvnc-window.exe" -PassThru -RedirectStandardError out\window-warp-err.txt
  Start-Sleep 6; Shot 'window-warp'
  "with software drawing it stays open: $(-not $win.HasExited)"
}
Stop-Process $win, $server -Force -ErrorAction SilentlyContinue
Get-Content out\*-err.txt, out\host.txt
exit $bad
