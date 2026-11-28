# One RPCS3 menu capture at 1080p with the backdrop's paths held on one kind
# (tools/kind_hold.py: PickPath's forced kind g+0x448 written from the
# process's memory), through tools/rpcs3_fx_capture.ps1 (Alt+C $DelaySec after
# the menu shows).
#   powershell -ExecutionPolicy Bypass -File tools/kind_capture.ps1 -Kind morph [-Path 6] [-DelaySec 25] [-Name morph1080]
# -Path: PickPath's forced path index of that kind too (kind_hold.py --path).
# Out: GAME_DERIVED_do_not_share/capture/pin1080/run_<name>/ (driver, hold, RPCS3
# and TTY logs) and capture/pin1080/<name>.rrc.gz, MOVED out of the reference's
# toolchain/rpcs3/captures (the file our run created there). Refuses to start
# while an rpcs3.exe or WipEoutHD.exe runs.
# Boots with tools/rpcs3_1080_config.yml (a copy of the reference's live
# config.yml of 11-24: 1920x1080, scale 100, Shader Precision Ultra, WCB on);
# the patches are RPCS3's own patch_config.yml, left as it is (on 11-26 only
# "1080p: scene width held at 1920"). No seed, no pin: the capture shows the
# frame's structure and programs at a path of that kind, not values the logic
# can reproduce.
param([Parameter(Mandatory)][ValidateSet('morph', 'dynamic', 'static')][string]$Kind, [int]$Path = -1, [double]$DelaySec = 25,
      [string]$Name = "", [string]$Config = "$PSScriptRoot\rpcs3_1080_config.yml")
$ErrorActionPreference = 'Stop'
$proj = Split-Path -Parent $PSScriptRoot
if (-not $env:FURIA_REF) { "set FURIA_REF to the FURIA recompilation tree"; exit 2 }
$ref = $env:FURIA_REF
$caps = "$ref\toolchain\rpcs3\captures"
$dir = "$proj\GAME_DERIVED_do_not_share\capture\pin1080"
if (-not $Name) { $Name = if ($Path -ge 0) { "$($Kind)$($Path)_1080" } else { "$($Kind)1080" } }
$out = "$dir\run_$Name"
$busy = Get-Process | Where-Object { $_.Name -match '^(rpcs3|WipEoutHD)$' }
if ($busy) { "already running: " + ($busy | ForEach-Object { "$($_.Name) $($_.Id)" }); exit 2 }
if (Test-Path "$dir\$Name.rrc.gz") { "exists: $dir\$Name.rrc.gz"; exit 2 }
if (Test-Path $out) { "exists: $out"; exit 2 }
New-Item -ItemType Directory -Force $out | Out-Null
$caps0 = @(Get-ChildItem $caps | ForEach-Object Name)
$env:PYTHONDONTWRITEBYTECODE = '1'
$hargs = @("`"$proj\tools\kind_hold.py`"", $Kind)
if ($Path -ge 0) { $hargs += @('--path', $Path) }
$hold = Start-Process python -PassThru -NoNewWindow -RedirectStandardOutput "$out\hold.log" -RedirectStandardError "$out\hold.err" `
  -ArgumentList $hargs
& powershell -NoProfile -ExecutionPolicy Bypass -File "$proj\tools\rpcs3_fx_capture.ps1" -Out $out -DelaySec $DelaySec -Config $Config
"capture script exit $LASTEXITCODE"
if (-not $hold.WaitForExit(30000)) { "kind_hold still running; stopping it"; Stop-Process -Id $hold.Id -Force }
$new = @(Get-ChildItem $caps | Where-Object { $caps0 -notcontains $_.Name })
"new in captures: " + ($new | ForEach-Object Name)
foreach ($f in $new) {
  $ext = if ($f.Name -like '*.rrc.gz') { '.rrc.gz' } else { $f.Extension }
  $dst = "$dir\$Name$ext"
  if (Test-Path $dst) { "two new files with $ext; left in place: $($f.FullName)"; continue }
  $copy = "$out\$($f.Name)"
  Move-Item $f.FullName $dst
  if ((Test-Path $copy) -and (Get-FileHash $copy).Hash -eq (Get-FileHash $dst).Hash) { Remove-Item $copy }
  "moved $($f.Name) -> $dst"
}
