# Crackdown settings, in three pages: Game (the game world), Screen (players, monitors, window) and Graphics.
# Game and Graphics settings go to both copies' settings.toml at once. The game world must match, or the two game
# worlds stop matching; graphics match so both players see the same. Players, screen, monitors, window,
# sharpness, the traffic level and most cars go to launcher.ini, read by Start-Crackdown.ps1. CoopMenu.ps1 draws the window.
Add-Type -AssemblyName System.Windows.Forms, System.Drawing

$root = $PSScriptRoot
$copies = @('A', 'B') | ForEach-Object { Join-Path $root "$_\user_data\settings.toml" }
$iniPath = Join-Path $root 'launcher.ini'
$choices = @(25, 50, 75, 100, 150, 200, 250, 300, 400, 500, 750, 1000, 1500, 2000)

. (Join-Path $root 'CoopToml.ps1')
. (Join-Path $root 'CoopMenu.ps1')

# launcher.ini: plain key = value lines.
function Write-Ini([string]$key, [string]$value) {
  $text = if (Test-Path $iniPath) { [IO.File]::ReadAllText($iniPath) } else { '' }
  $pattern = "(?m)^\s*$key\s*=.*$"
  if ($text -match $pattern) { $text = [regex]::Replace($text, $pattern, "$key = $value") }
  else {
    if ($text.Length -gt 0 -and -not $text.EndsWith("`n")) { $text += "`n" }
    $text += "$key = $value`n"
  }
  [IO.File]::WriteAllText($iniPath, $text, (New-Object Text.UTF8Encoding $false))
}

# A setting's value in both copies (the default where a copy has none) and whether they match.
function Current([string]$key, [string]$default) {
  $values = @($copies | ForEach-Object { $v = Read-Toml $_ $key; if ($null -eq $v) { $default } else { $v } })
  [pscustomobject]@{ Value = $values[0]; Same = ($values[0] -eq $values[1]) }
}

$pages = @()
$rows = [Collections.Generic.List[object]]::new()  # the settings written to both copies' settings.toml
function Add-Page([string]$name) { $script:pages += @{ Name = $name; Rows = [Collections.Generic.List[object]]::new() } }
# A setting kept in launcher.ini: added to the page and returned.
function Add-Ini([string]$label, [string]$hint, [string]$key, [string[]]$values, [string[]]$names, [string]$current, [string]$default = '') {
  $row = New-MenuRow $key $label $hint $values $names $current $default
  $script:pages[-1].Rows.Add($row)
  $row
}

function Option-Text([int]$c, [int]$normal, [string]$unit) {
  if ($c -eq $normal) { "$c$unit (normal)" } elseif ($c -eq 2500) { 'Nuclear' } else { "$c$unit" }
}

# Any setting written to both copies: $values as stored, $names as shown. -Quote stores it as a string.
function Add-Choice([string]$label, [string]$hint, [string]$key, [string[]]$values, [string[]]$names, [string]$default, [switch]$Quote) {
  $cur = Current $key $default
  $row = New-MenuRow $key $label $hint $values $names "$($cur.Value)" $default
  $row | Add-Member Quote ([bool]$Quote); $row | Add-Member Mismatch (-not $cur.Same)
  $script:pages[-1].Rows.Add($row); $rows.Add($row)
}

# A number setting written to both copies, shown as "150%" and so on.
function Add-Row([string]$label, [string]$hint, [string]$key, [int[]]$options = $choices, [int]$normal = 100, [string]$unit = '%') {
  Add-Choice $label $hint $key ([string[]]$options) ($options | ForEach-Object { Option-Text $_ $normal $unit }) "$normal"
}

# launcher.ini
$ini = @{ players = '2'; screen = 'two' }
if (Test-Path $iniPath) {
  foreach ($line in [IO.File]::ReadAllLines($iniPath)) { if ($line -match '^\s*([a-z0-9_]+)\s*=\s*(\S+)') { $ini[$Matches[1]] = $Matches[2] } }
}

# ---- Game: the game world. Both players must use the same values. ----
Add-Page 'Game'
Add-Row 'Pedestrians' 'How many people walk the streets' 'crackdown.crowd_density'
Add-Row 'Pedestrian limit' 'Most people alive at once (experimental above 1500)' 'crackdown.crowd_cap' @(1500, 3000, 4500, 6000) 1500 ''

$trafficOptions = @(25, 50, 75, 100, 150, 200, 250, 300, 400, 500, 750, 1000)
if (-not $ini.traffic) { $ini.traffic = if ($ini.solo_traffic) { $ini.solo_traffic } else { '100' } }
$trafficRow = Add-Ini 'Traffic' 'How many cars drive the streets' 'traffic' ([string[]]$trafficOptions) `
  ($trafficOptions | ForEach-Object { Option-Text $_ 100 '%' }) $ini.traffic '100'

if (-not $ini.cars) {  # no choice saved yet: show what copy A uses
  $built = Read-Toml $copies[0] 'crackdown.vehicle_instances'
  $ini.cars = if ($built -and [int]$built -ge 255) { '255' } elseif ($built -and [int]$built -ge 128) { '128' } elseif ($built -and [int]$built -ge 64) { '64' } else { '32' }
}
$carsRow = Add-Ini 'Most cars' 'Cars the city can hold (255 needs a strong PC)' 'cars' @('32', '64', '128', '255') @('32 (normal)', '64', '128', '255') $ini.cars

Add-Row 'Explosions' 'How far blasts reach and how hard they throw' 'crackdown.explosion_size' @(50, 100, 200, 300, 500, 1000, 2500)
Add-Row 'Gang aggression' 'How fast gangs hunt you, and how long' 'crackdown.gang_aggression' @(100, 150, 200, 300, 500, 1000)
Add-Choice 'Agency heat' 'Killing civilians brings Peacekeeper squads' 'crackdown.agency_heat' @('false', 'true') @('Original', 'On') 'true'
Add-Choice 'Gang heat stars' 'Heat shown as stars at the top right' 'crackdown.show_gang_stars' @('false', 'true') @('Hidden', 'Shown') 'true'
Add-Choice 'Skip intro' 'Start at the title screen' 'crackdown.skip_intro' @('false', 'true') @('Off', 'On') 'false'

# ---- Screen: players, monitors and the window. ----
Add-Page 'Screen'
$playersRow = Add-Ini 'Players' '1 player, or 2 players in co-op' 'players' @('1', '2') @('1 Player', '2 Players') $ini.players '2'
$screenRow = Add-Ini 'Screen (2 players)' 'Each player on a monitor, or one shared' 'screen' @('two', 'split') @('Two monitors', 'Split screen') $ini.screen 'two'

# Monitors in the game's numbering: the primary display first, then Windows' order. Sizes are the real pixel
# counts (Windows reports scaled ones to this script).
Add-Type @'
using System; using System.Runtime.InteropServices;
public static class DisplayMode {
  [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
  public struct DEVMODE {
    [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 32)] public string dmDeviceName;
    public short dmSpecVersion, dmDriverVersion, dmSize, dmDriverExtra;
    public int dmFields, dmPositionX, dmPositionY, dmDisplayOrientation, dmDisplayFixedOutput;
    public short dmColor, dmDuplex, dmYResolution, dmTTOption, dmCollate;
    [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 32)] public string dmFormName;
    public short dmLogPixels;
    public int dmBitsPerPel, dmPelsWidth, dmPelsHeight, dmDisplayFlags, dmDisplayFrequency;
    public int dmICMMethod, dmICMIntent, dmMediaType, dmDitherType, dmReserved1, dmReserved2, dmPanningWidth, dmPanningHeight;
  }
  [DllImport("user32.dll", CharSet = CharSet.Unicode)] static extern bool EnumDisplaySettings(string name, int mode, ref DEVMODE dm);
  public static string Size(string device) {
    DEVMODE dm = new DEVMODE(); dm.dmSize = (short)Marshal.SizeOf(typeof(DEVMODE));
    return EnumDisplaySettings(device, -1, ref dm) ? dm.dmPelsWidth + "x" + dm.dmPelsHeight : "";
  }
}
'@
$all = [Windows.Forms.Screen]::AllScreens
$screens = @($all | Where-Object Primary) + @($all | Where-Object { -not $_.Primary })
$monitorNames = @(for ($i = 0; $i -lt $screens.Count; $i++) {
  "$($i + 1)   $([DisplayMode]::Size($screens[$i].DeviceName))$(if ($screens[$i].Primary) { '  main' })"
})
$numbers = [string[]](1..$screens.Count)
$p1Row = Add-Ini 'Player 1 monitor' 'Also used for 1 player and split screen' 'p1_monitor' $numbers $monitorNames "$($ini.p1_monitor)" '1'
$p2Row = Add-Ini 'Player 2 monitor' 'Used with two monitors' 'p2_monitor' $numbers $monitorNames "$($ini.p2_monitor)" "$([Math]::Min(2, $screens.Count))"
$displayRow = Add-Ini 'Display' 'Fullscreen, or a window (not split screen)' 'display' @('fullscreen', '1280x720', '1600x900', '1920x1080', '2560x1440') `
  @('Fullscreen', 'Window 1280x720', 'Window 1600x900', 'Window 1920x1080', 'Window 2560x1440') "$($ini.display)"
Add-Choice 'Frame rate' '1 player. Co-op runs at 30 (coop_fps in launcher.ini)' 'crackdown.frame_rate' @('30', '60', '90', '120', '144', '165', '240', '0') @('30 FPS (Original)', '60 FPS (Best)', '90 FPS', '120 FPS', '144 FPS', '165 FPS', '240 FPS', 'Unlimited') '60'
Add-Choice 'FPS in window title' 'Shows the frame rate in the title bar' 'crackdown.show_fps' @('false', 'true') @('Off', 'On') 'true'
Add-Choice 'Frame counter' 'Frame rate in the corner (F2 while playing)' 'crackdown.show_frame_counter' @('false', 'true') @('Hidden', 'Shown') 'false'

# ---- Graphics: the same for both players. ----
Add-Page 'Graphics'
# resolution_scale: the game draws at 1 to 4 times its own picture (1280x720 at 16:9). Kept in launcher.ini.
$sharpNow = if ("$($ini.render_scale)" -match '^[1-4]$') { $ini.render_scale } else { Read-Toml $copies[0] 'crackdown.resolution_scale' }
$sharpRow = Add-Ini 'Render resolution' 'Higher is sharper and much harder on the GPU' 'render_scale' @('1', '2', '3', '4') @('Original (720p)', '2x (1440p)', '3x (4K)', '4x (5K)') "$sharpNow"
Add-Choice 'Anti-aliasing' 'Smooths jagged edges. Extreme is softer' 'gpu.xenos.swap_post_effect' @('none', 'fxaa', 'fxaa_extreme') @('Off', 'FXAA', 'FXAA Extreme') 'none' -Quote
Add-Choice 'Internal render' 'Draws lower, then scales up: faster, softer' 'gpu.xenos.internal_render_scale' @('50', '75', '100') @('50% Low-end', '75% Performance', '100% Native') '100'
Add-Choice 'Multisampling' 'Off is fastest. 4x only for graphics problems' 'crackdown.msaa_mode' @('off', '2x', '4x') @('Off', '2x MSAA', '4x MSAA') '2x' -Quote
Add-Choice 'Texture filtering' 'Keeps textures sharp at an angle' 'gpu.anisotropic_override' @('-1', '0', '2', '3', '4', '5') @('Game', 'Off', '2x', '4x', '8x', '16x') '3'
Add-Choice 'VSync' 'On stops tearing; Off for G-Sync/FreeSync' 'gpu.d3d12.allow_tearing' @('false', 'true') @('On', 'Off') 'true'
Add-Choice 'Presentation' 'Letterbox keeps the shape; Stretch fills' 'gpu.xenos.present_letterbox' @('true', 'false') @('Letterbox', 'Stretch') 'true'

$changed = {
  $two = (Get-MenuValue $playersRow) -eq '2'
  $split = $two -and (Get-MenuValue $screenRow) -eq 'split'
  $screenRow.Enabled = $two
  $p2Row.Enabled = $two -and -not $split -and $screens.Count -gt 1
  $displayRow.Enabled = -not $split
}
$save = {
  foreach ($row in $rows) {
    $value = Get-MenuValue $row
    if ($row.Quote) { $value = "`"$value`"" }
    foreach ($path in $copies) { Set-Toml $path $row.Key $value }
  }
  foreach ($row in $playersRow, $screenRow, $trafficRow, $carsRow, $displayRow, $sharpRow) { Write-Ini $row.Key (Get-MenuValue $row) }
  $p2 = $p2Row.Index
  if ($p2 -eq $p1Row.Index -and $screens.Count -gt 1) { $p2 = if ($p1Row.Index -eq 0) { 1 } else { 0 } }
  Write-Ini 'p1_monitor' ($p1Row.Index + 1)
  Write-Ini 'p2_monitor' ($p2 + 1)
}
$start = {
  Start-Process powershell -WindowStyle Hidden -ArgumentList @('-NoProfile', '-ExecutionPolicy', 'Bypass', '-File',
    "`"$(Join-Path $root 'Start-Crackdown.ps1')`"")
}
$mismatch = [bool]($rows | Where-Object Mismatch)
$window = New-CoopMenu -Title 'Crackdown' -Accent '#FF8A1F' -Pages $pages -Save $save -Start $start -Changed $changed `
  -Running { @(Get-Process crackdown -ErrorAction SilentlyContinue).Count -gt 0 } `
  -Foot 'Both players always get the same Game and Graphics settings.' -Warn:$mismatch `
  -Status $(if ($mismatch) { 'Player 1 and Player 2 had different values. Saving makes them match.' } else { 'Changes take effect the next time the games start.' })
if ($env:COOP_MENU_TEST) { return }  # testing: the caller drives the window itself
[void]$window.ShowDialog()
