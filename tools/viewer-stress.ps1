# Opens the viewer many times against a local host. Anything that shows no video within 10 s is examined, then ended.
param([int]$Times = 30)
$ErrorActionPreference = 'Continue'
New-Item -ItemType Directory -Force out, h, v | Out-Null
$app = "$PWD\bloodvnc.exe"
$env:BLOODVNC_DATA = "$PWD\h"
$server = Start-Process $app 'host' -PassThru -RedirectStandardOutput out\s-host.txt -RedirectStandardError out\s-host-err.txt
Start-Sleep 3
$code = & $app code
$env:BLOODVNC_DATA = "$PWD\v"
& $app pair 127.0.0.1 $code
$bad = 0; $times_ms = @()
foreach ($n in 1..$Times) {
  $t = [Diagnostics.Stopwatch]::StartNew()
  $p = Start-Process $app 'view 127.0.0.1 --stats --size 1280x720' -PassThru -RedirectStandardOutput out\s-view.txt -RedirectStandardError out\s-err.txt
  $seen = $false
  while ($t.Elapsed.TotalSeconds -lt 10 -and -not $p.HasExited) {
    Start-Sleep -Milliseconds 100
    if ((Get-Content out\s-view.txt, out\s-err.txt -ErrorAction SilentlyContinue | Out-String) -match 'fps') { $seen = $true; break }
  }
  if ($seen) { $times_ms += $t.ElapsedMilliseconds }
  else {
    $bad++
    "FAIL  run ${n}: exited=$($p.HasExited) $(Get-Content out\s-err.txt -ErrorAction SilentlyContinue | Out-String)"
    $q = Get-Process -Id $p.Id -ErrorAction SilentlyContinue
    if ($q) {
      "  cpu $($q.CPU) MB $([int]($q.WorkingSet64 / 1MB)) window '$($q.MainWindowTitle)'"
      "  threads: $(($q.Threads | ForEach-Object { "$($_.ThreadState)/$($_.WaitReason)" } | Group-Object | ForEach-Object { "$($_.Count)x$($_.Name)" }) -join ', ')"
      "  modules: $(($q.Modules | ForEach-Object ModuleName) -join ' ')"
      Get-NetTCPConnection -OwningProcess $p.Id -ErrorAction SilentlyContinue | ForEach-Object { "  tcp $($_.LocalPort) -> $($_.RemotePort) $($_.State)" }
    }
  }
  Stop-Process $p -Force -ErrorAction SilentlyContinue
  Start-Sleep -Milliseconds 300
}
"stress: $($Times - $bad) of $Times opened; first stats after ms: $($times_ms -join ' ')"
"host exited: $($server.HasExited)"
Get-Content out\s-host-err.txt
Stop-Process $server -Force -ErrorAction SilentlyContinue
exit $bad
