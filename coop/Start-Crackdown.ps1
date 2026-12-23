# Starts Crackdown for 1 or 2 players.
#   1 player : copy A only, on Player 1's monitor, controller 1.
#   2 players: copy A (host, controller 1) and copy B (join, controller 2), linked by the game's Local Network (System Link) co-op.
#     Screen "two"  : A on Player 1's monitor, B on Player 2's.
#     Screen "split": both on Player 1's monitor, A on the top half and B on the bottom half (32:9 picture each).
# Monitors (p1_monitor, p2_monitor), fullscreen or window size (display) and sharpness (render_scale) come from
# launcher.ini too. Fullscreen picks the picture shape (16:9, 16:10, 21:9, 32:9) closest to the monitor's.
# Choices are kept in launcher.ini (edited by "Co-op Settings.bat"); the switches below override them for one start.
# Traffic (launcher.ini traffic) goes to both copies; the co-op resync keeps the players in step at any density.
# Co-op frame rate (launcher.ini coop_fps = 30 or 60, 30 when absent): given to both copies on the command line, so the
# saved frame rate stays the 1 player one. A PC that cannot hold 60 in both copies runs co-op at 60 in slow motion.
# Cars (launcher.ini cars = 32, 64, 128 or 255) sets the five car settings below on every copy started, so both
# players always build the same number of cars. With no cars line the copies' own settings are left as they are.
param(
  [ValidateSet(0, 1, 2)][int]$Players = 0,
  [ValidateSet('', 'two', 'split')][string]$Screen = ''
)
$ErrorActionPreference = 'Stop'
$root = $PSScriptRoot
Add-Type -AssemblyName System.Windows.Forms

function Read-Ini {
  $s = @{ players = '2'; screen = 'two' }
  $path = Join-Path $root 'launcher.ini'
  if (Test-Path $path) {
    foreach ($line in [IO.File]::ReadAllLines($path)) {
      if ($line -match '^\s*([a-z0-9_]+)\s*=\s*(\S+)') { $s[$Matches[1]] = $Matches[2] }
    }
  }
  if (-not $s.traffic) { $s.traffic = if ($s.solo_traffic) { $s.solo_traffic } else { '100' } }  # older launcher.ini
  $s
}

. (Join-Path $root 'CoopToml.ps1')

# Car presets: vehicles built, cars wanted on the road, part pool growth (%), keep-alive radius (m), GPU ring (MB).
# 0 means the game's own value. 255 is the most the game can count (256 wraps to 0).
$carPresets = @{
  '32'  = @{ 'crackdown.vehicle_instances' = '0';   'crackdown.traffic_cars' = '0';   'crackdown.object_pool_scale' = '100'; 'crackdown.traffic_radius' = '0';   'crackdown.gpu_ring_mb' = '0' }
  '64'  = @{ 'crackdown.vehicle_instances' = '64';  'crackdown.traffic_cars' = '50';  'crackdown.object_pool_scale' = '200'; 'crackdown.traffic_radius' = '150'; 'crackdown.gpu_ring_mb' = '28' }
  '128' = @{ 'crackdown.vehicle_instances' = '128'; 'crackdown.traffic_cars' = '100'; 'crackdown.object_pool_scale' = '400'; 'crackdown.traffic_radius' = '150'; 'crackdown.gpu_ring_mb' = '28' }
  '255' = @{ 'crackdown.vehicle_instances' = '255'; 'crackdown.traffic_cars' = '220'; 'crackdown.object_pool_scale' = '500'; 'crackdown.traffic_radius' = '150'; 'crackdown.gpu_ring_mb' = '28' }
}

$ini = Read-Ini
if ($Players -eq 0) { $Players = [int]$ini.players }
if (-not $Screen) { $Screen = $ini.screen }
# Monitors in the game's numbering (its "monitor" setting): the primary display first, then Windows' order.
$all = [Windows.Forms.Screen]::AllScreens
$screens = @($all | Where-Object Primary) + @($all | Where-Object { -not $_.Primary })
if ($Players -eq 2 -and $Screen -eq 'two' -and $screens.Count -lt 2) { $Screen = 'split' }

# p1_monitor / p2_monitor (launcher.ini): Player 1's monitor (also solo and split screen) and Player 2's.
function Get-Monitor([string]$value, [int]$fallback) {
  $n = 0
  if ([int]::TryParse("$value", [ref]$n) -and $n -ge 1 -and $n -le $screens.Count) { $n } else { $fallback }
}
$p1Monitor = Get-Monitor $ini.p1_monitor 1
$p2Monitor = Get-Monitor $ini.p2_monitor $(if ($p1Monitor -eq 1) { 2 } else { 1 })
if ($p2Monitor -eq $p1Monitor) { $p2Monitor = if ($p1Monitor -eq 1) { 2 } else { 1 } }

# The picture shape closest to a monitor's, so wide monitors are filled instead of letterboxed.
function Get-Aspect($bounds) {
  $ratio = $bounds.Width / [double]$bounds.Height
  $best = '16:9'; $bestDiff = [double]::MaxValue
  foreach ($a in @(@('16:9', (16 / 9)), @('16:10', 1.6), @('21:9', (21 / 9)), @('32:9', (32 / 9)))) {
    $diff = [Math]::Abs([Math]::Log($ratio / $a[1]))
    if ($diff -lt $bestDiff) { $best = $a[0]; $bestDiff = $diff }
  }
  $best
}

# display (launcher.ini): fullscreen, or a window size such as 1600x900. Split screen always fills its monitor.
$window = if ("$($ini.display)" -match '^(\d{3,4})x(\d{3,4})$') { @([int]$Matches[1], [int]$Matches[2]) } else { $null }
# render_scale (launcher.ini, 1 to 4): how sharp the game draws, for every copy started.
$renderScale = if ("$($ini.render_scale)" -match '^[1-4]$') { $ini.render_scale } else { $null }

# Close any copy of this co-op folder that is still running.
Get-Process crackdown -ErrorAction SilentlyContinue |
  Where-Object { $_.Path -and $_.Path.StartsWith($root, [StringComparison]::OrdinalIgnoreCase) } |
  Stop-Process -Force
Start-Sleep -Milliseconds 1500

$coopFps = if ("$($ini.coop_fps)" -eq '60') { '60' } else { '30' }
$copies = if ($Players -eq 1) { @('A') } else { @('A', 'B') }
foreach ($role in $copies) {
  $toml = Join-Path $root "$role\user_data\settings.toml"
  Set-Toml $toml 'crackdown.traffic_density' $ini.traffic
  if ($ini.cars -and $carPresets.ContainsKey($ini.cars)) {
    foreach ($entry in $carPresets[$ini.cars].GetEnumerator()) { Set-Toml $toml $entry.Key $entry.Value }
  }
  Set-Toml $toml 'crackdown.window_size_units' '"physical"'
  if ($renderScale) { Set-Toml $toml 'crackdown.resolution_scale' $renderScale }
  if ($Players -eq 2 -and $Screen -eq 'split') {
    Set-Toml $toml 'ui.fullscreen' 'false'
    Set-Toml $toml 'ui.monitor' "$p1Monitor"
    Set-Toml $toml 'crackdown.aspect_ratio' '"32:9"'
    Set-Toml $toml 'ui.window_width' '1600'
    Set-Toml $toml 'ui.window_height' '450'
  } else {
    $monitor = if ($role -eq 'A') { $p1Monitor } else { $p2Monitor }
    Set-Toml $toml 'ui.monitor' "$monitor"
    if ($window) {
      Set-Toml $toml 'ui.fullscreen' 'false'
      Set-Toml $toml 'crackdown.aspect_ratio' '"16:9"'
      Set-Toml $toml 'ui.window_width' "$($window[0])"
      Set-Toml $toml 'ui.window_height' "$($window[1])"
    } else {
      Set-Toml $toml 'ui.fullscreen' 'true'
      Set-Toml $toml 'crackdown.aspect_ratio' "`"$(Get-Aspect $screens[$monitor - 1].Bounds)`""
      Set-Toml $toml 'ui.window_width' '960'
      Set-Toml $toml 'ui.window_height' '540'
    }
  }
}

# split_cores = 1 (launcher.ini, 2 players): each copy gets its own half of the logical CPUs. The runtime resets the
# process to every CPU while it starts, so the mask is applied once the game window is up.
$splitCores = $Players -eq 2 -and $ini.split_cores -eq '1' -and [Environment]::ProcessorCount -ge 12
$half = [int]([Environment]::ProcessorCount / 2)
$procs = @{}
foreach ($role in $copies) {
  $dir = Join-Path $root $role
  # The instance name keeps each copy's own identity, so the two never take each other's.
  $env:CRACKDOWN_ONLINE_INSTANCE = $role.ToLowerInvariant()
  $gameArgs = @("--user_data_root=`"$(Join-Path $dir 'user_data')`"")
  if ($Players -eq 2) { $gameArgs += "--crackdown.frame_rate=$coopFps" }
  $procs[$role] = Start-Process (Join-Path $dir 'crackdown.exe') -WorkingDirectory $dir -PassThru -ArgumentList $gameArgs
  if ($role -eq 'A' -and $copies.Count -gt 1) { Start-Sleep -Seconds 5 }
}
if ($splitCores) {
  foreach ($role in $copies) {
    $p = $procs[$role]
    $mask = if ($role -eq 'A') { ([int64]1 -shl $half) - 1 } else { (([int64]1 -shl $half) - 1) -shl $half }
    for ($i = 0; $i -lt 60 -and -not $p.HasExited; $i++) {
      $p.Refresh()
      if ($p.MainWindowHandle -ne [IntPtr]::Zero) { break }
      Start-Sleep -Milliseconds 500
    }
    if (-not $p.HasExited) { try { $p.ProcessorAffinity = [IntPtr]$mask } catch {} }
  }
}

if ($Players -eq 2 -and $Screen -eq 'split') {
  Add-Type @'
using System; using System.Runtime.InteropServices;
public static class SplitWin {
  [DllImport("user32.dll")] public static extern int GetWindowLong(IntPtr h, int i);
  [DllImport("user32.dll")] public static extern int SetWindowLong(IntPtr h, int i, int v);
  [DllImport("user32.dll")] public static extern bool SetWindowPos(IntPtr h, IntPtr after, int x, int y, int w, int hgt, uint f);
  [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr h, out RECT r);
  [StructLayout(LayoutKind.Sequential)] public struct RECT { public int Left, Top, Right, Bottom; }
  // Borderless, then exactly the given rectangle.
  public static bool Place(IntPtr h, int x, int y, int w, int hgt) {
    const int GWL_STYLE = -16;
    const uint strip = 0x00C00000u | 0x00040000u | 0x00080000u | 0x00020000u | 0x00010000u;  // caption, frame, menu, min, max
    uint style = (uint)GetWindowLong(h, GWL_STYLE);
    RECT r; GetWindowRect(h, out r);
    bool done = (style & strip) == 0 && (GetWindowLong(h, -20) & 0x8) != 0 && r.Left == x && r.Top == y && r.Right - r.Left == w && r.Bottom - r.Top == hgt;
    if (done) return true;
    SetWindowLong(h, GWL_STYLE, (int)((style & ~strip) | 0x80000000u));  // WS_POPUP
    SetWindowPos(h, new IntPtr(-1), x, y, w, hgt, 0x0020 | 0x0040 | 0x0010);  // topmost (over the taskbar); FRAMECHANGED | SHOWWINDOW | NOACTIVATE
    return false;
  }
}
'@
  $area = $screens[$p1Monitor - 1].Bounds
  $half = [int]($area.Height / 2)
  $slots = @{ A = @($area.Left, $area.Top); B = @($area.Left, ($area.Top + $half)) }
  # The game can move or resize its window while it starts, so keep putting it back for the first 30 seconds.
  $deadline = (Get-Date).AddSeconds(45)
  $stable = @{ A = 0; B = 0 }
  while ((Get-Date) -lt $deadline -and ($stable.A -lt 10 -or $stable.B -lt 10)) {
    foreach ($role in 'A', 'B') {
      $p = $procs[$role]; $p.Refresh()
      if ($p.HasExited -or $p.MainWindowHandle -eq 0) { continue }
      $ok = [SplitWin]::Place($p.MainWindowHandle, $slots[$role][0], $slots[$role][1], $area.Width, $half)
      $stable[$role] = if ($ok) { $stable[$role] + 1 } else { 0 }
    }
    Start-Sleep -Milliseconds 500
  }
}
