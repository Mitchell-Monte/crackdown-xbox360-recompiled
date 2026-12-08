# Crackdown settings, in three tabs: Game (the game world), Screen (players, monitors, window) and Graphics.
# Game and Graphics settings go to both copies' settings.toml at once. The game world must match, or the two game
# worlds stop matching; graphics match so both players see the same. Players, screen, monitors, window,
# sharpness, the traffic level and most cars go to launcher.ini, read by Start-Crackdown.ps1.
Add-Type -AssemblyName System.Windows.Forms, System.Drawing

$root = $PSScriptRoot
$copies = @('A', 'B') | ForEach-Object { Join-Path $root "$_\user_data\settings.toml" }
$iniPath = Join-Path $root 'launcher.ini'
$choices = @(25, 50, 75, 100, 150, 200, 250, 300, 400, 500, 750, 1000, 1500, 2000)

function Read-Setting([string]$path, [string]$key) {
  if (-not (Test-Path $path)) { return $null }
  foreach ($line in [IO.File]::ReadAllLines($path)) {
    if ($line -match "^\s*$key\s*=\s*(\S+)") { return $Matches[1].Trim('"') }
  }
  return $null
}

function Write-Setting([string]$path, [string]$key, [string]$value) {
  $text = if (Test-Path $path) { [IO.File]::ReadAllText($path) } else { '' }
  $pattern = "(?m)^\s*$key\s*=.*$"
  if ($text -match $pattern) {
    $text = [regex]::Replace($text, $pattern, "$key = $value")
  } else {
    if ($text.Length -gt 0 -and -not $text.EndsWith("`n")) { $text += "`n" }
    $text += "$key = $value`n"
  }
  [IO.File]::WriteAllText($path, $text, (New-Object Text.UTF8Encoding $false))
}

# A setting's value in both copies (the default where a copy has none) and whether they match.
function Current([string]$key, [string]$default) {
  $values = @($copies | ForEach-Object { $v = Read-Setting $_ $key; if ($null -eq $v) { $default } else { $v } })
  [pscustomobject]@{ Value = $values[0]; Same = ($values[0] -eq $values[1]) }
}

$form = New-Object Windows.Forms.Form
$form.Text = 'Crackdown Settings'
$form.FormBorderStyle = 'FixedDialog'; $form.MaximizeBox = $false; $form.StartPosition = 'CenterScreen'
$form.ClientSize = New-Object Drawing.Size(460, 690)
$form.Font = New-Object Drawing.Font('Segoe UI', 10)

$tabs = New-Object Windows.Forms.TabControl
$tabs.Location = New-Object Drawing.Point(8, 8); $tabs.Size = New-Object Drawing.Size(444, 570)
$form.Controls.Add($tabs)
function Add-Page([string]$name) {
  $p = New-Object Windows.Forms.TabPage; $p.Text = $name; $p.UseVisualStyleBackColor = $true
  $tabs.TabPages.Add($p); $script:page = $p
}

$rowStep = 58
function Add-Label([string]$label, [string]$hint, [int]$top) {
  $l = New-Object Windows.Forms.Label
  $l.Text = $label; $l.Location = New-Object Drawing.Point(12, $top); $l.AutoSize = $true
  $script:page.Controls.Add($l)
  $h = New-Object Windows.Forms.Label
  $h.Text = $hint; $h.ForeColor = [Drawing.Color]::DimGray; $h.Font = New-Object Drawing.Font('Segoe UI', 8.5)
  $h.Location = New-Object Drawing.Point(12, ($top + 22)); $h.AutoSize = $true
  $script:page.Controls.Add($h)
}

function Add-Box([int]$top, [string[]]$items, [int]$index) {
  $box = New-Object Windows.Forms.ComboBox
  $box.DropDownStyle = 'DropDownList'; $box.Location = New-Object Drawing.Point(262, ($top - 2)); $box.Width = 160
  foreach ($i in $items) { [void]$box.Items.Add($i) }
  $box.SelectedIndex = [Math]::Max(0, $index)
  $script:page.Controls.Add($box)
  return $box
}

function Option-Text([int]$c, [int]$normal, [string]$unit) {
  if ($c -eq $normal) { "$c$unit (normal)" } elseif ($c -eq 2500) { 'Nuclear' } else { "$c$unit" }
}

# A number setting written to both copies, shown as "150%" and so on.
function Add-Row([string]$label, [string]$hint, [int]$top, [string]$key, [int[]]$options = $choices, [int]$normal = 100, [string]$unit = '%') {
  Add-Label $label $hint $top
  $cur = Current $key "$normal"
  $index = [array]::IndexOf($options, [int]$cur.Value); if ($index -lt 0) { $index = [array]::IndexOf($options, $normal) }
  $box = Add-Box $top ($options | ForEach-Object { Option-Text $_ $normal $unit }) $index
  return [pscustomobject]@{ Box = $box; Key = $key; Options = [string[]]$options; Quote = $false; Mismatch = -not $cur.Same }
}

# Any other setting written to both copies: $values as stored, $names as shown. -Quote stores it as a string.
function Add-Choice([string]$label, [string]$hint, [int]$top, [string]$key, [string[]]$values, [string[]]$names, [string]$default, [switch]$Quote) {
  Add-Label $label $hint $top
  $cur = Current $key $default
  $index = [array]::IndexOf($values, "$($cur.Value)"); if ($index -lt 0) { $index = [array]::IndexOf($values, $default) }
  $box = Add-Box $top $names $index
  return [pscustomobject]@{ Box = $box; Key = $key; Options = $values; Quote = [bool]$Quote; Mismatch = -not $cur.Same }
}

# launcher.ini
$ini = @{ players = '2'; screen = 'two' }
if (Test-Path $iniPath) {
  foreach ($line in [IO.File]::ReadAllLines($iniPath)) { if ($line -match '^\s*([a-z0-9_]+)\s*=\s*(\S+)') { $ini[$Matches[1]] = $Matches[2] } }
}

# ---- Game: the game world. Both players must use the same values. ----
Add-Page 'Game'
$t = 14
$rows = @(
  (Add-Row 'Pedestrians' 'How many people walk the streets' $t 'crackdown_crowd_density'),
  (Add-Row 'Pedestrian limit' 'Most people alive at once (experimental above 1500)' ($t += $rowStep) 'crackdown_crowd_cap' @(1500, 3000, 4500, 6000) 1500 '')
)

$trafficOptions = @(25, 50, 75, 100, 150, 200, 250, 300, 400, 500, 750, 1000)
Add-Label 'Traffic' 'How many cars drive the streets' ($t += $rowStep)
if (-not $ini.traffic) { $ini.traffic = if ($ini.solo_traffic) { $ini.solo_traffic } else { '100' } }
$trafficIndex = [array]::IndexOf($trafficOptions, [int]$ini.traffic); if ($trafficIndex -lt 0) { $trafficIndex = 3 }
$trafficBox = Add-Box $t ($trafficOptions | ForEach-Object { Option-Text $_ 100 '%' }) $trafficIndex

$carOptions = @('32', '64', '128', '255')
Add-Label 'Most cars' 'Cars the city can hold (255 needs a strong PC)' ($t += $rowStep)
if (-not $ini.cars) {  # no choice saved yet: show what copy A uses
  $built = Read-Setting $copies[0] 'crackdown_vehicle_instances'
  $ini.cars = if ($built -and [int]$built -ge 255) { '255' } elseif ($built -and [int]$built -ge 128) { '128' } elseif ($built -and [int]$built -ge 64) { '64' } else { '32' }
}
$carsIndex = [array]::IndexOf($carOptions, $ini.cars); if ($carsIndex -lt 0) { $carsIndex = 0 }
$carsBox = Add-Box $t @('32 (normal)', '64', '128', '255') $carsIndex

$rows += @(
  (Add-Row 'Explosions' 'How far blasts reach and how hard they throw' ($t += $rowStep) 'crackdown_explosion_size' @(50, 100, 200, 300, 500, 1000, 2500)),
  (Add-Row 'Gang aggression' 'How fast gangs hunt you, and how long' ($t += $rowStep) 'crackdown_gang_aggression' @(100, 150, 200, 300, 500, 1000)),
  (Add-Choice 'Agency heat' 'Killing civilians brings Peacekeeper squads' ($t += $rowStep) 'crackdown_agency_heat' @('false', 'true') @('Original', 'On') 'true'),
  (Add-Choice 'Gang heat stars' 'Heat shown as stars at the top right' ($t += $rowStep) 'crackdown_show_gang_stars' @('false', 'true') @('Hidden', 'Shown') 'true'),
  (Add-Choice 'Skip intro' 'Start at the title screen' ($t += $rowStep) 'crackdown_skip_intro' @('false', 'true') @('Off', 'On') 'false')
)

# ---- Screen: players, monitors and the window. ----
Add-Page 'Screen'
$t = 14
Add-Label 'Players' '1 player, or 2 players in co-op' $t
$playersBox = Add-Box $t @('1 Player', '2 Players') $(if ($ini.players -eq '1') { 0 } else { 1 })

Add-Label 'Screen (2 players)' 'Each player on a monitor, or one shared' ($t += $rowStep)
$screenBox = Add-Box $t @('Two monitors', 'Split screen') $(if ($ini.screen -eq 'split') { 1 } else { 0 })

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
function Monitor-Index([string]$value, [int]$fallback) {
  $n = 0
  if ([int]::TryParse("$value", [ref]$n) -and $n -ge 1 -and $n -le $screens.Count) { $n - 1 } else { $fallback }
}
Add-Label 'Player 1 monitor' 'Also used for 1 player and split screen' ($t += $rowStep)
$p1Box = Add-Box $t $monitorNames (Monitor-Index $ini.p1_monitor 0)
Add-Label 'Player 2 monitor' 'Used with two monitors' ($t += $rowStep)
$p2Box = Add-Box $t $monitorNames (Monitor-Index $ini.p2_monitor ([Math]::Min(1, $screens.Count - 1)))

$displayOptions = @('fullscreen', '1280x720', '1600x900', '1920x1080', '2560x1440')
Add-Label 'Display' 'Fullscreen, or a window (not split screen)' ($t += $rowStep)
$displayIndex = [array]::IndexOf($displayOptions, "$($ini.display)"); if ($displayIndex -lt 0) { $displayIndex = 0 }
$displayBox = Add-Box $t @('Fullscreen', 'Window 1280x720', 'Window 1600x900', 'Window 1920x1080', 'Window 2560x1440') $displayIndex

$rows += @(
  (Add-Choice 'Frame rate (1 player)' 'Co-op always runs at the console''s 30' ($t += $rowStep) 'crackdown_frame_rate' @('30', '60', '90', '120', '144', '165', '240', '0') @('30 FPS (Original)', '60 FPS (Recommended)', '90 FPS', '120 FPS', '144 FPS', '165 FPS', '240 FPS', 'Unlimited') '60'),
  (Add-Choice 'FPS in window title' 'Shows the frame rate in the title bar' ($t += $rowStep) 'crackdown_show_fps' @('false', 'true') @('Off', 'On') 'true'),
  (Add-Choice 'Frame counter' 'Frame rate in the corner (F2 while playing)' ($t += $rowStep) 'crackdown_show_frame_counter' @('false', 'true') @('Hidden', 'Shown') 'false')
)

# ---- Graphics: the same for both players. ----
Add-Page 'Graphics'
$t = 14
# resolution_scale: the game draws at 1 to 4 times its own picture (1280x720 at 16:9). Kept in launcher.ini.
$sharpOptions = @('1', '2', '3', '4')
Add-Label 'Render resolution' 'Higher is sharper and much harder on the GPU' $t
$sharpNow = if ("$($ini.render_scale)" -match '^[1-4]$') { $ini.render_scale } else { Read-Setting $copies[0] 'resolution_scale' }
$sharpIndex = [array]::IndexOf($sharpOptions, "$sharpNow"); if ($sharpIndex -lt 0) { $sharpIndex = 0 }
$sharpBox = Add-Box $t @('Original (720p)', '2x (1440p)', '3x (4K)', '4x (5K)') $sharpIndex

$rows += @(
  (Add-Choice 'Upscaling' 'AMD FSR 1 scales to the screen sharper' ($t += $rowStep) 'present_effect' @('bilinear', 'fsr', 'cas') @('Bilinear', 'AMD FSR 1', 'AMD CAS (sharpen)') 'bilinear' -Quote),
  (Add-Choice 'Anti-aliasing' 'Smooths jagged edges. Extreme is softer' ($t += $rowStep) 'swap_post_effect' @('none', 'fxaa', 'fxaa_extreme') @('Off', 'FXAA', 'FXAA Extreme') 'none' -Quote),
  (Add-Choice 'Internal render' 'Draws lower, then scales up: faster, softer' ($t += $rowStep) 'internal_render_scale' @('100', '75', '50') @('100% Native', '75% Performance', '50% Low-end') '100'),
  (Add-Choice 'Multisampling' 'Try 4x only if you see graphics problems' ($t += $rowStep) 'crackdown_msaa_compatibility' @('false', 'true') @('2x MSAA', '4x MSAA (Compatibility)') 'false'),
  (Add-Choice 'Texture filtering' 'Keeps textures sharp at an angle' ($t += $rowStep) 'anisotropic_override' @('-1', '0', '2', '3', '4', '5') @('Game', 'Off', '2x', '4x', '8x', '16x') '3'),
  (Add-Choice 'VSync' 'On stops tearing; Off for G-Sync/FreeSync' ($t += $rowStep) 'd3d12_allow_variable_refresh_rate_and_tearing' @('false', 'true') @('On', 'Off') 'true'),
  (Add-Choice 'Presentation' 'Letterbox keeps the shape; Stretch fills' ($t += $rowStep) 'present_letterbox' @('true', 'false') @('Letterbox', 'Stretch') 'true'),
  (Add-Choice 'HD textures (4K pack)' 'Sharper, but much heavier' ($t += $rowStep) 'texture_replace' @('false', 'true') @('Off', 'On') 'false')
)

function Update-Mode {
  $two = $playersBox.SelectedIndex -eq 1
  $split = $two -and $screenBox.SelectedIndex -eq 1
  $screenBox.Enabled = $two
  $p2Box.Enabled = $two -and -not $split -and $screens.Count -gt 1
  $displayBox.Enabled = -not $split
}
$playersBox.Add_SelectedIndexChanged({ Update-Mode })
$screenBox.Add_SelectedIndexChanged({ Update-Mode })
Update-Mode

$status = New-Object Windows.Forms.Label
$status.Location = New-Object Drawing.Point(12, 586); $status.Size = New-Object Drawing.Size(436, 48)
$status.Font = New-Object Drawing.Font('Segoe UI', 8.5)
if ($rows | Where-Object Mismatch) {
  $status.ForeColor = [Drawing.Color]::DarkRed
  $status.Text = 'Player 1 and Player 2 had different values. Saving makes them match.'
} else {
  $status.ForeColor = [Drawing.Color]::DimGray
  $status.Text = "Both players always get the same Game and Graphics settings.`nTakes effect the next time the games start."
}
$form.Controls.Add($status)

function Save-All {
  foreach ($row in $rows) {
    $value = $row.Options[$row.Box.SelectedIndex]
    if ($row.Quote) { $value = "`"$value`"" }
    foreach ($path in $copies) { Write-Setting $path $row.Key $value }
  }
  Write-Setting $iniPath 'players' $(if ($playersBox.SelectedIndex -eq 0) { '1' } else { '2' })
  Write-Setting $iniPath 'screen' $(if ($screenBox.SelectedIndex -eq 1) { 'split' } else { 'two' })
  Write-Setting $iniPath 'traffic' $trafficOptions[$trafficBox.SelectedIndex]
  Write-Setting $iniPath 'cars' $carOptions[$carsBox.SelectedIndex]
  $p2 = $p2Box.SelectedIndex
  if ($p2 -eq $p1Box.SelectedIndex -and $screens.Count -gt 1) { $p2 = if ($p1Box.SelectedIndex -eq 0) { 1 } else { 0 } }
  Write-Setting $iniPath 'p1_monitor' ($p1Box.SelectedIndex + 1)
  Write-Setting $iniPath 'p2_monitor' ($p2 + 1)
  Write-Setting $iniPath 'display' $displayOptions[$displayBox.SelectedIndex]
  Write-Setting $iniPath 'render_scale' $sharpOptions[$sharpBox.SelectedIndex]
}

$save = New-Object Windows.Forms.Button
$save.Text = 'Save'; $save.Location = New-Object Drawing.Point(12, 642); $save.Size = New-Object Drawing.Size(110, 34)
$save.Add_Click({
  Save-All
  $status.ForeColor = [Drawing.Color]::DarkGreen
  $running = @(Get-Process crackdown -ErrorAction SilentlyContinue).Count -gt 0
  $status.Text = if ($running) { 'Saved. Restart the games to use it.' } else { 'Saved.' }
})
$form.Controls.Add($save)

$start = New-Object Windows.Forms.Button
$start.Text = 'Save and start'; $start.Location = New-Object Drawing.Point(136, 642); $start.Size = New-Object Drawing.Size(312, 34)
$start.Add_Click({
  if (@(Get-Process crackdown -ErrorAction SilentlyContinue).Count -gt 0) {
    $answer = [Windows.Forms.MessageBox]::Show('Crackdown is already running. Close it and start again with these settings?',
      'Crackdown Settings', 'YesNo', 'Question')
    if ($answer -ne 'Yes') { return }
  }
  Save-All
  Start-Process powershell -WindowStyle Hidden -ArgumentList @('-NoProfile', '-ExecutionPolicy', 'Bypass', '-File',
    "`"$(Join-Path $root 'Start-Crackdown.ps1')`"")
  $form.Close()
})
$form.Controls.Add($start)
$form.AcceptButton = $start

[void]$form.ShowDialog()
