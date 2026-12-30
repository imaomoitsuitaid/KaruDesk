# Tests on a real (throwaway) Windows: the parts, the public relays, and the installed service end to end.
$ErrorActionPreference = 'Stop'; $bad = @(); New-Item -ItemType Directory -Force logs | Out-Null
$t = (Resolve-Path out/karutest.exe).Path; $app = (Resolve-Path out/KaruDesk.exe).Path
function Start-T($name, [string[]]$a) { Start-Process $t -ArgumentList $a -PassThru -NoNewWindow -RedirectStandardOutput "logs/$name.txt" }
function Done($name, $p, $sec) { if (-not $p.WaitForExit($sec * 1000)) { $p.Kill(); $script:bad += "$name (timeout)" } elseif (-not (Select-String -Quiet '^PASSED' "logs/$name.txt")) { $script:bad += $name } }

$ps = [ordered]@{}
foreach ($x in 'crypto','0','30','80','strangers','jitter','waits','governor') { $ps["unit-$x"] = Start-T "unit-$x" @('unit', $x) }
$ps['codec'] = Start-T 'codec' @('codec')
$i = 0; foreach ($u in 'wss://broker.emqx.io:8084/mqtt','wss://broker.hivemq.com:8884/mqtt','ntfy://ntfy.sh:443/') { $i++; $ps["relay-$i"] = Start-T "relay-$i" @('signal', $u) }
$ps['pair'] = Start-T 'pair' @('pair', 'wss://broker.emqx.io:8084/mqtt')
foreach ($k in $ps.Keys) { Done $k $ps[$k] 60 }

# installed service, driven by the test client through the public relays
$p = Start-Process $app '--host-install' -PassThru -Wait; if ($p.ExitCode) { $bad += 'install' }
if ((Get-Service KaruDesk).Status -ne 'Running') { $bad += 'service not running' }
if ((Get-Service KaruDesk).StartType -ne 'Automatic') { $bad += 'service would not start with Windows' }
$code = Get-Content "$env:ProgramData\KaruDesk\host.key" -Raw
(Get-Acl "$env:ProgramData\KaruDesk\host.key").Access | Format-Table IdentityReference, FileSystemRights | Out-String | Set-Content logs/acl.txt
if ((Get-Acl "$env:ProgramData\KaruDesk\host.key").Access | Where-Object { $_.IdentityReference -notmatch 'SYSTEM|Administrators' }) { $bad += 'key readable by others' }
Start-Sleep 5
$a = Get-Process KaruDesk | Sort-Object WorkingSet64; $c0 = ($a | Measure-Object CPU -Sum).Sum; Start-Sleep 10; $a | ForEach-Object Refresh; $c1 = ($a | Measure-Object CPU -Sum).Sum
"idle: $($a.Count) processes, $([math]::Round(($a | Measure-Object WorkingSet64 -Sum).Sum/1MB,1)) MB, cpu $([math]::Round(($c1-$c0)*10,2))% of one core" | Tee-Object logs/idle.txt
$m = Start-T 'motion' @('motion','14'); $c = Start-T 'client' @('client', $code, '12'); Done 'client' $c 40
if (-not (Select-String -Quiet 'state: connected' logs/client.txt)) { $bad += 'no connection through the service' }

# closed by mistake: every KaruDesk process is ended while someone is connected; it must come back, and the viewer with it
$c = Start-T 'comeback' @('client', $code, '45'); Start-Sleep 12
foreach ($n in 1, 2) {
  $old = (Get-Process KaruDesk).Id; Stop-Process -Name KaruDesk -Force; $w = [Diagnostics.Stopwatch]::StartNew()
  while ($w.Elapsed.TotalSeconds -lt 20 -and @(Get-Process KaruDesk -ErrorAction SilentlyContinue | Where-Object { $_.Id -notin $old }).Count -lt 2) { Start-Sleep -Milliseconds 200 }
  if ($w.Elapsed.TotalSeconds -ge 20) { $bad += "did not come back ($n)" }; "::notice::back $([math]::Round($w.Elapsed.TotalSeconds,1)) s after being ended"
  if ($n -eq 1) { Start-Sleep 14 }
}
Done 'comeback' $c 60
$times = @(Select-String 'state: connected' logs/comeback.txt).Count; "::notice::connected $times times"; if ($times -lt 2) { $bad += 'viewer did not reconnect' }
Stop-Service KaruDesk; Start-Sleep 8; if (Get-Process KaruDesk -ErrorAction SilentlyContinue) { $bad += 'a proper stop did not hold' }; Start-Service KaruDesk
Copy-Item "$env:ProgramData\KaruDesk\log.txt" logs/host-log.txt
if (-not (Select-String -Quiet 'first picture' logs/client.txt)) { $bad += 'no picture' }
if (-not (Select-String -Quiet 'picture is now' logs/client.txt)) { $bad += 'picture size did not follow the quality' }
Start-Process $app '--host-remove' -Wait
if (Get-Service KaruDesk -ErrorAction SilentlyContinue) { $bad += 'service left behind' }
if (Test-Path "$env:ProgramData\KaruDesk") { $bad += 'data left behind' }

Get-ChildItem logs | ForEach-Object { "=== $($_.Name)"; Get-Content $_ | Where-Object { $_ -notmatch '^ok' } }
Get-Content logs/codec.txt, logs/idle.txt, logs/unit-waits.txt, logs/unit-governor.txt | Where-Object { $_ -match "decoded|encoder|idle|Sleep|taken|limit " } | ForEach-Object { "::notice::$_" }
if ($bad) { "FAILED: $($bad -join ', ')"; exit 1 }; 'all good'
