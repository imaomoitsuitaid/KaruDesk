# The controlled PC must stay reachable. Each part breaks something on this throwaway machine and then really connects.
$bad = @(); $dir = "$env:ProgramFiles\KaruDesk"; $exe = "$dir\KaruDesk.exe"; $g = "$dir\KaruGuard.exe"; $data = "$env:ProgramData\KaruDesk"; $want = (Get-Content VERSION).Trim()
[Diagnostics.Process]::EnterDebugMode()
Add-Type -Name N -Namespace K -MemberDefinition '[DllImport("ntdll.dll")] public static extern int NtSuspendProcess(IntPtr h);'
function Ver($f) { (Get-Item $f -ErrorAction SilentlyContinue).VersionInfo.FileVersion }
function Halt { for ($i = 0; $i -lt 10; $i++) { try { Stop-Service KaruDesk -Force -ErrorAction Stop; return } catch { "stop: $($_.Exception.Message) / $($_.Exception.InnerException.InnerException.Message)"; (sc.exe queryex KaruDesk) -join ' '; Start-Sleep 2 } }; $script:bad += 'cannot stop the service' }
function Agent { Get-CimInstance Win32_Process -Filter "name='KaruDesk.exe'" | Where-Object CommandLine -like '*--agent*' }
function Guard { $p = Start-Process $g '--guard' -PassThru; if (-not $p.WaitForExit(200000)) { $p.Kill(); $script:bad += 'guard hangs' } }
function Check($what) {        # 12: connected and saw a picture
  $w = [Diagnostics.Stopwatch]::StartNew(); $p = Start-Process $g '--self-check' -PassThru; $null = $p.Handle; $p.WaitForExit(90000) | Out-Null
  $r = $p.ExitCode; $line = "$what -> self-check $r, version $(Ver $exe), $([int]$w.Elapsed.TotalSeconds) s"; $line; "::notice::$line"; if ($r -ne 12 -or (Ver $exe) -ne $want) { $script:bad += $what }
}
# the way v1.1.1 (no guard yet) brings this version in
Invoke-WebRequest https://github.com/imaomoitsuitaid/KaruDesk/releases/download/v1.1.1/KaruDesk.exe -OutFile out/v111.exe
Start-Process (Resolve-Path out/v111.exe).Path '--host-install' -Wait; Start-Sleep 5; "before: $(Ver $exe)"
Move-Item $exe "$exe.old" -Force; Copy-Item out/KaruDesk.exe $exe; Start-Process $exe '--restart-updated' -Wait; Start-Sleep 15
if (-not (Test-Path $g)) { $bad += 'no guard after updating from v1.1.1' }
if (-not (Get-ScheduledTask KaruDeskGuard -ErrorAction SilentlyContinue)) { $bad += 'no scheduled task' } else { Get-ScheduledTask KaruDeskGuard | ForEach-Object { $_.Principal.UserId; $_.Triggers | Format-List | Out-String } }
Check 'updated from v1.1.1'

$a = Agent; [K.N]::NtSuspendProcess((Get-Process -Id $a.ProcessId).Handle) | Out-Null; Start-Sleep 50
if ((Agent).ProcessId -eq $a.ProcessId) { $bad += 'a frozen agent was not replaced' }; Check 'frozen agent'

$s = (Get-CimInstance Win32_Service -Filter "name='KaruDesk'").ProcessId; [K.N]::NtSuspendProcess((Get-Process -Id $s).Handle) | Out-Null; Guard; Check 'frozen service'

Set-Service KaruDesk -StartupType Disabled; Halt; Start-ScheduledTask KaruDeskGuard      # the real task this time
for ($i = 0; $i -lt 40 -and (Get-Service KaruDesk).Status -ne 'Running'; $i++) { Start-Sleep 1 }; Start-Sleep 5
if ((Get-Service KaruDesk).StartType -ne 'Automatic') { $bad += 'left disabled' }; Check 'stopped and disabled'

Halt; Remove-Item $exe -Force; Guard; Check 'program deleted'
Halt; Set-Content $exe 'garbage'; Guard; Check 'program damaged'
Halt; sc.exe delete KaruDesk | Out-Null; Start-Sleep 2; Guard; Check 'service unregistered'
$k = Get-Content "$data\host.key" -Raw; Halt; Set-Content "$data\host.key" '' -NoNewline; Start-Service KaruDesk; Start-Sleep 5
if ((Get-Content "$data\host.key" -Raw) -ne $k) { $bad += 'key not restored' }; Check 'key wiped'

# a new version that starts but cannot be reached, then one that does not start at all
Copy-Item out/broken.exe "$data\KaruDesk-new.exe"; $p = Start-Process $g '--finish-update' -PassThru; Start-Sleep 15; "during: $(Ver $exe)"; if ((Ver $exe) -ne '9.9.9') { $bad += 'the broken update was not even tried' }
if (-not $p.WaitForExit(400000)) { $bad += 'update hangs' }; Check 'unreachable update'
if ((Ver "$exe.bad") -ne '9.9.9') { $bad += 'bad version not remembered' }
Copy-Item out/broken.exe "$data\KaruDesk-new.exe"; $b = [IO.File]::ReadAllBytes("$data\KaruDesk-new.exe"); $o = [BitConverter]::ToInt32($b, 60); $e = [BitConverter]::ToInt32($b, $o + 40); $b[$o + 40] = 0; $b[$o + 41] = 0; $b[$o + 42] = 0; $b[$o + 43] = 0; [IO.File]::WriteAllBytes("$data\KaruDesk-new.exe", $b)   # no entry point
$p = Start-Process $g '--finish-update' -PassThru; if (-not $p.WaitForExit(400000)) { $bad += 'update hangs' }; Check 'update that cannot start'

Get-Content "$data\log.txt" | Where-Object { $_ -notmatch 'signal|gather|path ' }
Start-Process $exe '--host-remove' -Wait
if (Get-ScheduledTask KaruDeskGuard -ErrorAction SilentlyContinue) { $bad += 'task left behind' }; if (Test-Path $data) { $bad += 'data left behind' }
if ($bad) { "FAILED: $($bad -join ', ')"; exit 1 }; 'all good'
