# One RPCS3 boot to the Fury Main Menu with the equaliser recorded (tools/eq_record.py) and
# guest memory scanned once for counters (tools/eq_scan.py), both read only.
#   powershell -ExecutionPolicy Bypass -File tools/eq_capture.ps1 -Name run1 [-Seconds 150]
# Boots the reference's RPCS3 --no-gui with tools/rpcs3_fx_config.yml (the pinned captures'
# settings) on the reference's game folder, logs when the menu shows (the red help box, as
# rpcs3_fx_capture.ps1), waits for the recorder to stop (-Seconds after the music starts),
# kills the RPCS3 it started, copies RPCS3.log / TTY.log here, and lists every file under
# toolchain/rpcs3 and the game folder that is new or changed (name, size, time) against a
# listing taken before the boot. New files are listed, not moved: none is expected.
# Unless -AllowAttract, tools/attract_hold.py holds the menu idle time before the attract demo
# at 24 h (the data word of the reference's "Attract demo: never" patch, by memory write; no
# patch file is touched); its log is attract_hold.log.
# Out: GAME_DERIVED_do_not_share/capture/eq/<Name>/. Refuses to start while an rpcs3.exe or
# WipEoutHD.exe runs, or if <Name> exists.
# With -Post, tools/post_record.py records the glow's blend colour and the wave's vertices from
# the command buffer alongside (post.bin, post.log; post_record.out / .err), for as long.
param([Parameter(Mandatory)][string]$Name, [double]$Seconds = 150, [double]$ScanDelay = 8,
      [double]$TimeoutSec = 600, [switch]$AllowAttract, [switch]$Post,
      [string]$Config = "$PSScriptRoot\rpcs3_fx_config.yml")
$ErrorActionPreference = 'Stop'
$proj = Split-Path -Parent $PSScriptRoot
if (-not $env:FURIA_REF) { "set FURIA_REF to the FURIA recompilation tree"; exit 2 }
$root = $env:FURIA_REF
$rp = "$root\toolchain\rpcs3"
$game = "$root\WipEout HD Fury"
$out = "$proj\GAME_DERIVED_do_not_share\capture\eq\$Name"
$busy = Get-Process | Where-Object { $_.Name -match '^(rpcs3|WipEoutHD)$' }
if ($busy) { "already running: " + ($busy | ForEach-Object { "$($_.Name) $($_.Id)" }); exit 2 }
if (Test-Path $out) { "exists: $out"; exit 2 }
New-Item -ItemType Directory -Force $out | Out-Null
Add-Type -AssemblyName System.Drawing
Add-Type @"
using System; using System.Runtime.InteropServices;
public static class EQ {
  [StructLayout(LayoutKind.Sequential)] public struct RECT { public int L, T, R, B; }
  [StructLayout(LayoutKind.Sequential)] public struct PT { public int X, Y; }
  [DllImport("user32.dll")] public static extern bool GetClientRect(IntPtr h, out RECT r);
  [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr h, out RECT r);
  [DllImport("user32.dll")] public static extern bool ClientToScreen(IntPtr h, ref PT p);
  [DllImport("user32.dll")] public static extern bool PrintWindow(IntPtr h, IntPtr hdc, uint flags);
  [DllImport("user32.dll")] public static extern bool SetProcessDPIAware();
}
"@
[EQ]::SetProcessDPIAware() | Out-Null
$sw = [Diagnostics.Stopwatch]::StartNew()
function Log($m) { $l = "{0,8:F2}s {1}" -f $sw.Elapsed.TotalSeconds, $m; $l; Add-Content "$out\driver.log" $l }
function Listing { Get-ChildItem -Recurse -File $rp, $game -ErrorAction SilentlyContinue |
  ForEach-Object { "{0}|{1}|{2}" -f $_.FullName, $_.Length, $_.LastWriteTimeUtc.Ticks } }
function MenuScore($h) {
  $wr = New-Object EQ+RECT; [EQ]::GetWindowRect($h, [ref]$wr) | Out-Null
  $r = New-Object EQ+RECT; [EQ]::GetClientRect($h, [ref]$r) | Out-Null
  $pt = New-Object EQ+PT; [EQ]::ClientToScreen($h, [ref]$pt) | Out-Null
  $bmp = New-Object System.Drawing.Bitmap ($wr.R - $wr.L), ($wr.B - $wr.T)
  $g = [System.Drawing.Graphics]::FromImage($bmp); $hdc = $g.GetHdc()
  [EQ]::PrintWindow($h, $hdc, 2) | Out-Null; $g.ReleaseHdc($hdc); $g.Dispose()
  $cx = $pt.X - $wr.L; $cy = $pt.Y - $wr.T; $w = $r.R - $r.L; $hh = $r.B - $r.T
  $n = 0
  for ($i = 0; $i -lt 20; $i++) { for ($j = 0; $j -lt 5; $j++) {
    $c = $bmp.GetPixel($cx + [int]($w * (0.15 + 0.28 * $i / 19)), $cy + [int]($hh * (0.80 + 0.05 * $j / 4)))
    if ($c.R -gt 140 -and $c.G -lt 70 -and $c.B -lt 70) { $n++ } } }
  $bmp.Dispose()
  return $n / 100.0
}
$before = @(Listing); Log ("listed {0} reference files" -f $before.Count)
$env:PYTHONDONTWRITEBYTECODE = '1'
$rec = Start-Process python -PassThru -NoNewWindow -RedirectStandardOutput "$out\record.out" -RedirectStandardError "$out\record.err" `
  -ArgumentList @("`"$proj\tools\eq_record.py`"", "`"$out`"", '--seconds', $Seconds, '--timeout', $TimeoutSec, '--cands', "`"$out\cands.json`"")
$scan = Start-Process python -PassThru -NoNewWindow -RedirectStandardOutput "$out\scan.log" -RedirectStandardError "$out\scan.err" `
  -ArgumentList @("`"$proj\tools\eq_scan.py`"", "`"$out\cands.json`"", '--delay', $ScanDelay, '--timeout', $TimeoutSec)
$postProc = $null
if ($Post) {
  $postProc = Start-Process python -PassThru -NoNewWindow -RedirectStandardOutput "$out\post_record.out" -RedirectStandardError "$out\post_record.err" `
    -ArgumentList @("`"$proj\tools\post_record.py`"", "`"$out`"", '--seconds', $Seconds, '--timeout', $TimeoutSec)
}
$hold = $null
if (-not $AllowAttract) {
  $hold = Start-Process python -PassThru -NoNewWindow -RedirectStandardOutput "$out\attract_hold.log" -RedirectStandardError "$out\attract_hold.err" `
    -ArgumentList @("`"$proj\tools\attract_hold.py`"", '--timeout', $TimeoutSec)
}
$rargs = @('--no-gui', '--config', "`"$Config`"", "`"$game`"")
$proc = Start-Process "$rp\rpcs3.exe" -ArgumentList $rargs -PassThru
Log ("rpcs3 " + ($rargs -join ' '))
$menu = $null
while (-not $rec.HasExited -and $sw.Elapsed.TotalSeconds -lt $TimeoutSec) {
  if (-not $menu) {
    $p = Get-Process -Id $proc.Id -ErrorAction SilentlyContinue | Where-Object { $_.MainWindowTitle -match 'FPS' }
    if ($p -and (MenuScore $p.MainWindowHandle) -gt 0.4) { $menu = $sw.Elapsed.TotalSeconds; Log "menu" }
  }
  Start-Sleep -Milliseconds 250
}
Log ("recorder exited: " + $rec.HasExited)
if ($postProc -and -not $postProc.WaitForExit(30000)) { Log "post_record still running; stopping it"; Stop-Process -Id $postProc.Id -Force }
if (-not $scan.WaitForExit(5000)) { Log "scanner still running; stopping it"; Stop-Process -Id $scan.Id -Force }
Stop-Process -Id $proc.Id -Force -ErrorAction SilentlyContinue; Start-Sleep 3
if (-not $rec.HasExited) { Stop-Process -Id $rec.Id -Force }
if ($hold -and -not $hold.WaitForExit(5000)) { Log "attract_hold still running; stopping it"; Stop-Process -Id $hold.Id -Force }
if (Get-Process -Id $proc.Id -ErrorAction SilentlyContinue) { Log "rpcs3 still running after the kill" } else { Log "rpcs3 stopped" }
Copy-Item "$rp\log\RPCS3.log", "$rp\log\TTY.log" $out
$after = @(Listing)
$b = @{}; foreach ($l in $before) { $b[$l.Split('|')[0]] = $l }
$changed = @(); $new = @()
foreach ($l in $after) { $k = $l.Split('|')[0]; if (-not $b.ContainsKey($k)) { $new += $l } elseif ($b[$k] -ne $l) { $changed += $l } }
$a = @{}; foreach ($l in $after) { $a[$l.Split('|')[0]] = 1 }
$gone = @($before | Where-Object { -not $a.ContainsKey($_.Split('|')[0]) })
Log ("reference files: {0} changed, {1} new, {2} gone" -f $changed.Count, $new.Count, $gone.Count)
foreach ($l in $changed) { Log "  changed $l" }
foreach ($l in $new) { Log "  new $l" }
foreach ($l in $gone) { Log "  gone $l" }
Log "done"
