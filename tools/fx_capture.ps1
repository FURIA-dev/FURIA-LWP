# One RPCS3 menu capture with the backdrop's sub-effect script held on one
# opcode (tools/fx_hold.py), through tools/rpcs3_fx_capture.ps1 (our copy of
# the reference's work/tools/rpcs3_menu_capture.ps1 with a surer Alt+C).
#   powershell -ExecutionPolicy Bypass -File tools/fx_capture.ps1 -Op 03 [-Seed 01cda8fa]
# -Seed (hex): the step seed held too (fx_hold.py --seed); the run's name is
# then op<Op>_s<Seed> instead of op<Op>.
# Out: GAME_DERIVED_do_not_share/capture/fx/run_<name>/ (driver, hold, RPCS3
# and TTY logs) and capture/fx/<name>.rrc.gz, MOVED out of the reference's
# toolchain/rpcs3/captures (the file our run created there). Refuses to start
# while an rpcs3.exe or WipEoutHD.exe runs.
# Boots with tools/rpcs3_fx_config.yml (the reference's config.yml.bak_hwresolve,
# the 11-01 settings of the pinned captures: 1280x720); -Config "" uses the live one.
# -Res 1080: boots with tools/rpcs3_1080_config.yml (1920x1080, Shader Precision
# Ultra, MSAA Disabled) and writes to -Dir (default $env:FURIA_WORK\capture\fx1080,
# FURIA_WORK default build\work) instead of capture/fx. -HoldAttract
# (always on with -Res 1080): tools/attract_hold.py keeps the menu from the
# attract demo (60 s idle in the reference's live state).
param([Parameter(Mandatory)][string]$Op, [string]$Seed = "", [double]$DelaySec = 30, [double]$HoldAfter = 24,
      [string]$Config = "$PSScriptRoot\rpcs3_fx_config.yml",
      [ValidateSet(720, 1080)][int]$Res = 720, [string]$Dir = "", [switch]$HoldAttract)
$ErrorActionPreference = 'Stop'
$proj = Split-Path -Parent $PSScriptRoot
if (-not $env:FURIA_REF) { "set FURIA_REF to the FURIA recompilation tree"; exit 2 }
$ref = $env:FURIA_REF
$caps = "$ref\toolchain\rpcs3\captures"
if ($Res -eq 1080) {
  if (-not $PSBoundParameters.ContainsKey('Config')) { $Config = "$proj\tools\rpcs3_1080_config.yml" }
  $HoldAttract = $true
}
$fx = if ($Dir) { $Dir } elseif ($Res -eq 1080) { "$(if ($env:FURIA_WORK) { $env:FURIA_WORK } else { "$proj\build\work" })\capture\fx1080" } else { "$proj\GAME_DERIVED_do_not_share\capture\fx" }
$name = if ($Seed) { "op$($Op)_s$Seed" } else { "op$Op" }
$out = "$fx\run_$name"
$busy = Get-Process | Where-Object { $_.Name -match '^(rpcs3|WipEoutHD)$' }
if ($busy) { "already running: " + ($busy | ForEach-Object { "$($_.Name) $($_.Id)" }); exit 2 }
if (Test-Path "$fx\$name.rrc.gz") { "exists: $fx\$name.rrc.gz"; exit 2 }
if (Test-Path $out) { "exists: $out"; exit 2 }
New-Item -ItemType Directory -Force $out | Out-Null
$caps0 = @(Get-ChildItem $caps | ForEach-Object Name)
$env:PYTHONDONTWRITEBYTECODE = '1'
$hargs = @("`"$proj\tools\fx_hold.py`"", $Op, '--driver-log', "`"$out\driver.log`"", '--start-after', $HoldAfter)
if ($Seed) { $hargs += @('--seed', $Seed) }
$hold = Start-Process python -PassThru -NoNewWindow -RedirectStandardOutput "$out\hold.log" -RedirectStandardError "$out\hold.err" `
  -ArgumentList $hargs
$att = $null
if ($HoldAttract) {
  $att = Start-Process python -PassThru -NoNewWindow -RedirectStandardOutput "$out\attract_hold.log" -RedirectStandardError "$out\attract_hold.err" `
    -ArgumentList @("`"$proj\tools\attract_hold.py`"", '--timeout', 300)
}
& powershell -NoProfile -ExecutionPolicy Bypass -File "$proj\tools\rpcs3_fx_capture.ps1" -Out $out -DelaySec $DelaySec -Config $Config
"capture script exit $LASTEXITCODE"
if (-not $hold.WaitForExit(30000)) { "fx_hold still running; stopping it"; Stop-Process -Id $hold.Id -Force }
if ($att -and -not $att.WaitForExit(10000)) { "attract_hold still running; stopping it"; Stop-Process -Id $att.Id -Force }
$new = @(Get-ChildItem $caps | Where-Object { $caps0 -notcontains $_.Name })
"new in captures: " + ($new | ForEach-Object Name)
foreach ($f in $new) {
  $ext = if ($f.Name -like '*.rrc.gz') { '.rrc.gz' } else { $f.Extension }
  $dst = "$fx\$name$ext"
  if (Test-Path $dst) { "two new files with $ext; left in place: $($f.FullName)"; continue }
  $copy = "$out\$($f.Name)"
  Move-Item $f.FullName $dst
  if ((Test-Path $copy) -and (Get-FileHash $copy).Hash -eq (Get-FileHash $dst).Hash) { Remove-Item $copy }
  "moved $($f.Name) -> $dst"
}
