# One RPCS3 boot to the menu with tools/band_record.py recording the band (draw 6) and the game
# timer per frame, and the frontend's start-effect slot from boot (optionally Alt+C when it
# starts: -CaptureStart). tools/attract_hold.py keeps the menu from the attract demo.
#   powershell -ExecutionPolicy Bypass -File tools/band_capture.ps1 -Out $env:FURIA_WORK\band\run1 [-Res 1080] [-Seconds 70] [-CaptureStart]
# Boots RPCS3 --no-gui on the reference's game folder with tools/rpcs3_fx_config.yml (720p) or
# rpcs3_1080_config.yml; kills the RPCS3 it started when the recorder is done; copies RPCS3.log
# and TTY.log to -Out and MOVES a capture the run created in the reference's
# toolchain/rpcs3/captures to -Out (start.rrc.gz). Refuses to start while rpcs3.exe or
# WipEoutHD.exe runs. Every wait has a timeout.
param([Parameter(Mandatory)][string]$Out, [ValidateSet(720, 1080)][int]$Res = 720, [double]$Seconds = 70,
      [switch]$CaptureStart, [double]$TimeoutSec = 420)
$ErrorActionPreference = 'Stop'
$proj = Split-Path -Parent $PSScriptRoot
if (-not $env:FURIA_REF) { "set FURIA_REF to the FURIA recompilation tree"; exit 2 }
$root = $env:FURIA_REF
$rp = "$root\toolchain\rpcs3"
$caps = "$rp\captures"
$Config = if ($Res -eq 1080) { "$proj\tools\rpcs3_1080_config.yml" } else { "$proj\tools\rpcs3_fx_config.yml" }
$busy = Get-Process | Where-Object { $_.Name -match '^(rpcs3|WipEoutHD)$' }
if ($busy) { "already running: " + ($busy | ForEach-Object { "$($_.Name) $($_.Id)" }); exit 2 }
if (Test-Path $Out) { "exists: $Out"; exit 2 }
New-Item -ItemType Directory -Force $Out | Out-Null
$sw = [Diagnostics.Stopwatch]::StartNew()
function Log($m) { $l = "{0,8:F2}s {1}" -f $sw.Elapsed.TotalSeconds, $m; $l; Add-Content "$Out\driver.log" $l }
$caps0 = @(Get-ChildItem $caps -ErrorAction SilentlyContinue | ForEach-Object Name)
$env:PYTHONDONTWRITEBYTECODE = '1'
$bargs = @("`"$proj\tools\band_record.py`"", "`"$Out`"", '--seconds', $Seconds, '--timeout', ($TimeoutSec - 20))
if ($CaptureStart) { $bargs += '--capture-start' }
$rec = Start-Process python -PassThru -NoNewWindow -RedirectStandardOutput "$Out\band_record.out" -RedirectStandardError "$Out\band_record.err" -ArgumentList $bargs
$att = Start-Process python -PassThru -NoNewWindow -RedirectStandardOutput "$Out\attract_hold.log" -RedirectStandardError "$Out\attract_hold.err" `
  -ArgumentList @("`"$proj\tools\attract_hold.py`"", '--timeout', $TimeoutSec)
$rargs = @('--no-gui', '--config', "`"$Config`"", "`"$root\WipEout HD Fury`"")
$proc = Start-Process "$rp\rpcs3.exe" -ArgumentList $rargs -PassThru
Log ("rpcs3 " + ($rargs -join ' '))
if (-not $rec.WaitForExit([int]($TimeoutSec * 1000))) { Log "band_record still running; stopping it"; Stop-Process -Id $rec.Id -Force }
Log "band_record exit $($rec.ExitCode)"
Start-Sleep -Seconds 3
Stop-Process -Id $proc.Id -Force -ErrorAction SilentlyContinue; Start-Sleep 2
if (-not $att.WaitForExit(15000)) { Log "attract_hold still running; stopping it"; Stop-Process -Id $att.Id -Force }
Copy-Item "$rp\log\RPCS3.log", "$rp\log\TTY.log" $Out
$new = @(Get-ChildItem $caps | Where-Object { $caps0 -notcontains $_.Name })
Log ("new in captures: " + ($new | ForEach-Object Name))
$k = 0
foreach ($f in $new) {
  $dst = if ($k -eq 0) { "$Out\start.rrc.gz" } else { "$Out\start$k.rrc.gz" }
  Move-Item $f.FullName $dst
  Log "moved $($f.Name) -> $dst"
  $k++
}
Log "done"
