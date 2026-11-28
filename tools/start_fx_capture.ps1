# RPCS3 frame captures of OnEnable's start effect at the menu, one per opcode, in one boot:
# tools/start_fx_hold.py holds the frontend's script slot on each opcode (and the backdrop's
# own script off) and sends Alt+C; tools/attract_hold.py keeps the menu from the attract demo.
#   powershell -ExecutionPolicy Bypass -File tools/start_fx_capture.ps1 -Out $env:FURIA_WORK\start\run720 [-Res 1080] -Ops 07,26,27,0D:01cda8fa
# Boots RPCS3 --no-gui on the reference's game folder with tools/rpcs3_fx_config.yml (720p) or
# rpcs3_1080_config.yml, waits for the menu (the red help box, as tools/rpcs3_fx_capture.ps1),
# writes "menu" to -Out\driver.log, waits for the hold script (at most -TimeoutSec), kills the
# RPCS3 it started, copies RPCS3.log / TTY.log to -Out and MOVES the captures the run created
# in the reference's toolchain/rpcs3/captures to -Out (their names kept; start_fx_hold.log
# pairs each with its opcode). Refuses to start while rpcs3.exe or WipEoutHD.exe runs.
param([Parameter(Mandatory)][string]$Out, [ValidateSet(720, 1080)][int]$Res = 720,
      [Parameter(Mandatory)][string]$Ops, [double]$StartAfter = 20, [double]$TimeoutSec = 600,
      [double]$MenuTimeoutSec = 200)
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
Add-Type -AssemblyName System.Drawing
Add-Type @"
using System; using System.Runtime.InteropServices;
public static class RC2 {
  [StructLayout(LayoutKind.Sequential)] public struct RECT { public int L, T, R, B; }
  [StructLayout(LayoutKind.Sequential)] public struct PT { public int X, Y; }
  [DllImport("user32.dll")] public static extern bool GetClientRect(IntPtr h, out RECT r);
  [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr h, out RECT r);
  [DllImport("user32.dll")] public static extern bool ClientToScreen(IntPtr h, ref PT p);
  [DllImport("user32.dll")] public static extern bool PrintWindow(IntPtr h, IntPtr hdc, uint flags);
  [DllImport("user32.dll")] public static extern bool SetProcessDPIAware();
}
"@
[RC2]::SetProcessDPIAware() | Out-Null
$sw = [Diagnostics.Stopwatch]::StartNew()
function Log($m) { $l = "{0,8:F2}s {1}" -f $sw.Elapsed.TotalSeconds, $m; $l; Add-Content "$Out\driver.log" $l }
function MenuScore($h) {
  $wr = New-Object RC2+RECT; [RC2]::GetWindowRect($h, [ref]$wr) | Out-Null
  $r = New-Object RC2+RECT; [RC2]::GetClientRect($h, [ref]$r) | Out-Null
  $pt = New-Object RC2+PT; [RC2]::ClientToScreen($h, [ref]$pt) | Out-Null
  $bmp = New-Object System.Drawing.Bitmap ($wr.R - $wr.L), ($wr.B - $wr.T)
  $g = [System.Drawing.Graphics]::FromImage($bmp); $hdc = $g.GetHdc()
  [RC2]::PrintWindow($h, $hdc, 2) | Out-Null; $g.ReleaseHdc($hdc); $g.Dispose()
  $cx = $pt.X - $wr.L; $cy = $pt.Y - $wr.T; $w = $r.R - $r.L; $hh = $r.B - $r.T
  $n = 0
  for ($i = 0; $i -lt 20; $i++) { for ($j = 0; $j -lt 5; $j++) {
    $c = $bmp.GetPixel($cx + [int]($w * (0.15 + 0.28 * $i / 19)), $cy + [int]($hh * (0.80 + 0.05 * $j / 4)))
    if ($c.R -gt 140 -and $c.G -lt 70 -and $c.B -lt 70) { $n++ } } }
  $bmp.Dispose()
  return $n / 100.0
}
$caps0 = @(Get-ChildItem $caps -ErrorAction SilentlyContinue | ForEach-Object Name)
$env:PYTHONDONTWRITEBYTECODE = '1'
$hargs = @("`"$proj\tools\start_fx_hold.py`"", "`"$Out`"") + ($Ops -split ',') + @('--driver-log', "`"$Out\driver.log`"",
         '--start-after', $StartAfter, '--timeout', $TimeoutSec)
$hold = Start-Process python -PassThru -NoNewWindow -RedirectStandardOutput "$Out\start_fx_hold.log" -RedirectStandardError "$Out\start_fx_hold.err" -ArgumentList $hargs
$att = Start-Process python -PassThru -NoNewWindow -RedirectStandardOutput "$Out\attract_hold.log" -RedirectStandardError "$Out\attract_hold.err" `
  -ArgumentList @("`"$proj\tools\attract_hold.py`"", '--timeout', $TimeoutSec)
$rargs = @('--no-gui', '--config', "`"$Config`"", "`"$root\WipEout HD Fury`"")
$proc = Start-Process "$rp\rpcs3.exe" -ArgumentList $rargs -PassThru
Log ("rpcs3 " + ($rargs -join ' '))
$menu = $null
while ($sw.Elapsed.TotalSeconds -lt $MenuTimeoutSec -and -not $menu) {
  $p = Get-Process -Id $proc.Id -ErrorAction SilentlyContinue | Where-Object { $_.MainWindowTitle -match 'FPS' }
  if ($p -and (MenuScore $p.MainWindowHandle) -gt 0.4) { $menu = $sw.Elapsed.TotalSeconds; Log "menu" }
  else { Start-Sleep -Milliseconds 100 }
}
if (-not $menu) { Log "no menu" }
else {
  $left = [Math]::Max(1, $TimeoutSec - $sw.Elapsed.TotalSeconds)
  if (-not $hold.WaitForExit([int]($left * 1000))) { Log "start_fx_hold still running; stopping it"; Stop-Process -Id $hold.Id -Force }
  Log "start_fx_hold exit"
  Start-Sleep -Seconds 5
}
Stop-Process -Id $proc.Id -Force -ErrorAction SilentlyContinue; Start-Sleep 2
if (-not $hold.HasExited) { Stop-Process -Id $hold.Id -Force }
if (-not $att.WaitForExit(15000)) { Log "attract_hold still running; stopping it"; Stop-Process -Id $att.Id -Force }
Copy-Item "$rp\log\RPCS3.log", "$rp\log\TTY.log" $Out
$new = @(Get-ChildItem $caps | Where-Object { $caps0 -notcontains $_.Name })
foreach ($f in $new) { Move-Item $f.FullName "$Out\$($f.Name)"; Log "moved $($f.Name) -> $Out" }
Log "done"
