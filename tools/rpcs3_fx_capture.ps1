# Our copy of the reference's work/tools/rpcs3_menu_capture.ps1 (read-only
# there), changed only in how Alt+C reaches RPCS3: the reference's
# SetForegroundWindow + SendKeys was dropped twice at 30 s after the menu (no
# gw_rsx_capture in RPCS3.log). Here the foreground is forced (an Alt tap
# releases Windows' foreground lock), checked with GetForegroundWindow, and
# Alt+C is sent with keybd_event; retried until RPCS3.log shows the capture.
# Boots RPCS3 --no-gui on the reference's game folder, waits for the red help
# box (PrintWindow), Alt+C $DelaySec later, kills the RPCS3 it started, copies
# RPCS3.log / TTY.log and the new capture to $Out. -Press is not kept.
# -Config <yml> boots with that config file (RPCS3's --config, for CLI-booted
# games) instead of the reference's live config.yml, which is left as it is.
param([string]$Out, [double]$DelaySec = 8, [double]$MenuTimeoutSec = 150, [string]$Config = "")
if (-not $env:FURIA_REF) { "set FURIA_REF to the FURIA recompilation tree"; exit 2 }
$root = $env:FURIA_REF
$rp = "$root\toolchain\rpcs3"
New-Item -ItemType Directory -Force $Out | Out-Null
Add-Type -AssemblyName System.Drawing
Add-Type @"
using System; using System.Runtime.InteropServices;
public static class RC {
  [StructLayout(LayoutKind.Sequential)] public struct RECT { public int L, T, R, B; }
  [StructLayout(LayoutKind.Sequential)] public struct PT { public int X, Y; }
  [DllImport("user32.dll")] public static extern bool GetClientRect(IntPtr h, out RECT r);
  [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr h, out RECT r);
  [DllImport("user32.dll")] public static extern bool ClientToScreen(IntPtr h, ref PT p);
  [DllImport("user32.dll")] public static extern bool PrintWindow(IntPtr h, IntPtr hdc, uint flags);
  [DllImport("user32.dll")] public static extern bool SetForegroundWindow(IntPtr h);
  [DllImport("user32.dll")] public static extern IntPtr GetForegroundWindow();
  [DllImport("user32.dll")] public static extern bool SetProcessDPIAware();
  [DllImport("user32.dll")] public static extern void keybd_event(byte vk, byte scan, uint flags, UIntPtr extra);
}
"@
[RC]::SetProcessDPIAware() | Out-Null
$sw = [Diagnostics.Stopwatch]::StartNew()
function Log($m) { $l = "{0,8:F2}s {1}" -f $sw.Elapsed.TotalSeconds, $m; $l; Add-Content "$Out\driver.log" $l }
Remove-Item "$Out\driver.log" -ErrorAction SilentlyContinue
$caps0 = @(Get-ChildItem "$rp\captures" -ErrorAction SilentlyContinue | ForEach-Object Name)
$rargs = @('--no-gui')
if ($Config) { $rargs += @('--config', "`"$Config`"") }
$rargs += "`"$root\WipEout HD Fury`""
$proc = Start-Process "$rp\rpcs3.exe" -ArgumentList $rargs -PassThru
Log ("rpcs3 " + ($rargs -join ' '))
function MenuScore($h) {
  $wr = New-Object RC+RECT; [RC]::GetWindowRect($h, [ref]$wr) | Out-Null
  $r = New-Object RC+RECT; [RC]::GetClientRect($h, [ref]$r) | Out-Null
  $pt = New-Object RC+PT; [RC]::ClientToScreen($h, [ref]$pt) | Out-Null
  $bmp = New-Object System.Drawing.Bitmap ($wr.R - $wr.L), ($wr.B - $wr.T)
  $g = [System.Drawing.Graphics]::FromImage($bmp); $hdc = $g.GetHdc()
  [RC]::PrintWindow($h, $hdc, 2) | Out-Null; $g.ReleaseHdc($hdc); $g.Dispose()
  $cx = $pt.X - $wr.L; $cy = $pt.Y - $wr.T; $w = $r.R - $r.L; $hh = $r.B - $r.T
  $n = 0
  for ($i = 0; $i -lt 20; $i++) { for ($j = 0; $j -lt 5; $j++) {
    $c = $bmp.GetPixel($cx + [int]($w * (0.15 + 0.28 * $i / 19)), $cy + [int]($hh * (0.80 + 0.05 * $j / 4)))
    if ($c.R -gt 140 -and $c.G -lt 70 -and $c.B -lt 70) { $n++ } } }
  $bmp.Dispose()
  return $n / 100.0
}
function Captured {
  # RPCS3 holds its log open for writing: open it shared, read the last 256 KB.
  try {
    $f = [IO.File]::Open("$rp\log\RPCS3.log", 'Open', 'Read', 'ReadWrite, Delete')
    try {
      $n = [Math]::Min($f.Length, 262144); $f.Seek(-$n, 'End') | Out-Null
      $b = New-Object byte[] $n; $f.Read($b, 0, $n) | Out-Null
      return [Text.Encoding]::UTF8.GetString($b).Contains('Capture successful')
    } finally { $f.Dispose() }
  } catch { return $false }
}
$menu = $null
while ($sw.Elapsed.TotalSeconds -lt $MenuTimeoutSec -and -not $menu) {
  $p = Get-Process -Id $proc.Id -ErrorAction SilentlyContinue | Where-Object { $_.MainWindowTitle -match 'FPS' }
  if ($p -and (MenuScore $p.MainWindowHandle) -gt 0.4) { $menu = $sw.Elapsed.TotalSeconds; Log "menu" }
  else { Start-Sleep -Milliseconds 100 }
}
if (-not $menu) { Log "no menu"; Stop-Process -Id $proc.Id -Force; exit 1 }
while ($sw.Elapsed.TotalSeconds -lt $menu + $DelaySec) { Start-Sleep -Milliseconds 5 }
for ($k = 0; $k -lt 5 -and -not (Captured); $k++) {
  $h = (Get-Process -Id $proc.Id).MainWindowHandle
  [RC]::keybd_event(0x12, 0, 0, [UIntPtr]::Zero); [RC]::keybd_event(0x12, 0, 2, [UIntPtr]::Zero)
  [RC]::SetForegroundWindow($h) | Out-Null; Start-Sleep -Milliseconds 100
  $fg = [RC]::GetForegroundWindow()
  if ($fg -ne $h) { Log ("foreground is 0x{0:X}, not RPCS3 0x{1:X}" -f [int64]$fg, [int64]$h); Start-Sleep -Milliseconds 500; continue }
  [RC]::keybd_event(0x12, 0, 0, [UIntPtr]::Zero); [RC]::keybd_event(0x43, 0, 0, [UIntPtr]::Zero)
  Start-Sleep -Milliseconds 60
  [RC]::keybd_event(0x43, 0, 2, [UIntPtr]::Zero); [RC]::keybd_event(0x12, 0, 2, [UIntPtr]::Zero)
  Log ("Alt+C {0:F2}s after the menu" -f ($sw.Elapsed.TotalSeconds - $menu))
  for ($t = 0; $t -lt 50 -and -not (Captured); $t++) { Start-Sleep -Milliseconds 100 }
}
Log ("captured: " + (Captured))
Start-Sleep -Seconds 15
Stop-Process -Id $proc.Id -Force; Start-Sleep 2
Copy-Item "$rp\log\RPCS3.log", "$rp\log\TTY.log" $Out
Get-ChildItem "$rp\captures" | Where-Object { $caps0 -notcontains $_.Name } | Copy-Item -Destination $Out
Log "done"
