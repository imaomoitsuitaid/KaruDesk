param($from = 'old')
# Installs an older build and waits for it to update itself from the public release.
$t = (Resolve-Path out/karutest.exe).Path; & $t latest; if ($LASTEXITCODE) { exit 1 }
$want = (Get-Content VERSION).Trim(); $exe = "$env:ProgramFiles\KaruDesk\KaruDesk.exe"
if ($from -ne 'old') { Invoke-WebRequest "https://github.com/imaomoitsuitaid/KaruDesk/releases/download/$from/KaruDesk.exe" -OutFile out/old.exe }
Start-Process (Resolve-Path out/old.exe).Path '--host-install' -Wait
$code = Get-Content "$env:ProgramData\KaruDesk\host.key" -Raw
"before: $((Get-Item $exe).VersionInfo.FileVersion)"
$ok = $false; for ($i = 0; $i -lt 60 -and -not $ok; $i++) { Start-Sleep 5; $ok = (Get-Item $exe -ErrorAction SilentlyContinue).VersionInfo.FileVersion -eq $want }
$g = "$env:ProgramFiles\KaruDesk\KaruGuard.exe"; for ($i = 0; $i -lt 30 -and (Get-Item $g -ErrorAction SilentlyContinue).VersionInfo.FileVersion -ne $want; $i++) { Start-Sleep 4 }
if ((Get-Item $g -ErrorAction SilentlyContinue).VersionInfo.FileVersion -ne $want) { $ok = $false; 'the guard was not renewed' }
Start-Sleep 5
"after: $((Get-Item $exe).VersionInfo.FileVersion), $((Get-Service KaruDesk).Status), processes $((Get-Process KaruDesk).Count)"
Get-Content "$env:ProgramData\KaruDesk\log.txt"
$same = $code -eq (Get-Content "$env:ProgramData\KaruDesk\host.key" -Raw)
if (-not $ok -or -not $same -or (Get-Service KaruDesk).Status -ne 'Running') { 'FAILED'; exit 1 }
"::notice::updated itself to $want, still paired, running"
# an old exe opened by mistake must not put the old version back
Start-Process (Resolve-Path out/old.exe).Path '--host-install' -Wait; $v = (Get-Item $exe).VersionInfo.FileVersion
if ($v -ne $want -or (Get-Service KaruDesk).Status -ne 'Running') { "FAILED: old exe left $v"; exit 1 }; '::notice::an old exe does not bring the old version back'
