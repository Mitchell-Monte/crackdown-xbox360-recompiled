# Makes copy B (Player 2) from copy A (Player 1) for local co-op.
# Copy A must already have the game installed (run A\crackdown.exe once and install from your disc image).
# B shares A's game files through a directory junction, so it takes no extra space; everything else is copied.
# Safe to run again: it refreshes B's program files and settings and keeps B's saves and logs.
param([switch]$Quiet)  # -Quiet: no message boxes (prints instead)
$ErrorActionPreference = 'Stop'
$root = $PSScriptRoot
$a = Join-Path $root 'A'
$b = Join-Path $root 'B'

function Fail([string]$message) {
  if ($Quiet) { Write-Error $message; exit 1 }
  Add-Type -AssemblyName System.Windows.Forms
  [void][Windows.Forms.MessageBox]::Show($message, 'Crackdown co-op setup', 'OK', 'Error')
  exit 1
}

if (-not (Test-Path (Join-Path $a 'crackdown.exe'))) { Fail "Copy A is missing: $a\crackdown.exe" }
if (-not (Test-Path (Join-Path $a 'game\default.xex'))) {
  Fail "Copy A has no game installed yet.`n`nRun A\crackdown.exe, install the game from your disc image, close it, then run this again."
}
# The co-op fixes and the city mods are made for Title Update 6; without it both games run the original disc version
# with none of them, and the two copies must run the same version.
$tu6 = Join-Path $a 'user_data\title_update\4D5307DC\Default.xexp'
if (-not (Test-Path $tu6)) {
  Fail "Copy A has no Title Update 6.`n`nRun A\crackdown.exe (hold Shift if the launcher does not open), go to the DLC page and install your Title Update 6 package, close the game, then run this again."
}
if (Get-Process crackdown -ErrorAction SilentlyContinue | Where-Object { $_.Path -and $_.Path.StartsWith($root, [StringComparison]::OrdinalIgnoreCase) }) {
  Fail 'Close Crackdown first.'
}

New-Item -ItemType Directory -Force $b, (Join-Path $b 'user_data'), (Join-Path $a 'user_data') | Out-Null

# Program files: everything in A except the game, saves, logs and caches.
$skip = @('game', 'user_data', 'logs', 'build', 'cache')
Get-ChildItem $a -Force | Where-Object { $skip -notcontains $_.Name } | ForEach-Object {
  Copy-Item $_.FullName (Join-Path $b $_.Name) -Recurse -Force
}

# Title Update 6 (about 2 MB) and any DLC (user_data\0000000000000000, about 100 MB): copied from A, so both
# copies run the same game version and content.
foreach ($content in 'title_update', '0000000000000000') {
  $from = Join-Path $a "user_data\$content"
  if (-not (Test-Path $from)) { continue }
  $to = Join-Path $b "user_data\$content"
  if (Test-Path $to) { Remove-Item $to -Recurse -Force }
  Copy-Item $from $to -Recurse -Force
}

# Game files: a junction to A's.
$game = Join-Path $b 'game'
if (Test-Path $game) {
  $item = Get-Item $game -Force
  if (-not $item.LinkType) { Fail "B\game already exists as a real folder. Delete it and run this again." }
} else {
  cmd /c mklink /J "`"$game`"" "`"$(Join-Path $a 'game')`"" | Out-Null
}

# Sets key = value in a toml file (strings must carry their quotes).
function Set-Toml([string]$path, [string]$key, [string]$value) {
  $text = if (Test-Path $path) { [IO.File]::ReadAllText($path) } else { '' }
  $pattern = "(?m)^\s*$([regex]::Escape($key))\s*=.*$"
  if ($text -match $pattern) { $text = [regex]::Replace($text, $pattern, "$key = $value") }
  else {
    if ($text.Length -gt 0 -and -not $text.EndsWith("`n")) { $text += "`n" }
    $text += "$key = $value`n"
  }
  [IO.File]::WriteAllText($path, $text, (New-Object Text.UTF8Encoding $false))
}

# System Link: each copy is its own console on this PC. B gets its own profile.
foreach ($copy in $a, $b) {
  Set-Toml (Join-Path $copy 'crackdown.toml') 'systemlink' '"local"'
  Set-Toml (Join-Path $copy 'crackdown.toml') 'systemlink_peers' '2'
}
Set-Toml (Join-Path $a 'crackdown.toml') 'systemlink_instance' '1'
Set-Toml (Join-Path $b 'crackdown.toml') 'systemlink_instance' '2'
Set-Toml (Join-Path $b 'crackdown.toml') 'profile_xuid' '"B13EBABEBABEBA02"'
Set-Toml (Join-Path $b 'crackdown.toml') 'profile_name' '"Player 2"'

# Player settings: controller and the co-op defaults. Both copies must use the same world settings.
foreach ($pair in @(@('A', '0'), @('B', '1'))) {
  $toml = Join-Path $root "$($pair[0])\user_data\settings.toml"
  Set-Toml $toml 'crackdown_controller' $pair[1]
  Set-Toml $toml 'crackdown_launcher' 'false'
  Set-Toml $toml 'crackdown_skip_intro' 'true'
  Set-Toml $toml 'crackdown_crowd_coop_box' 'true'
}
# World settings B must share with A (the car settings decide how many cars both games build).
$keys = 'crackdown_crowd_density', 'crackdown_explosion_size', 'crackdown_crowd_cap', 'texture_replace',
  'crackdown_traffic_density', 'crackdown_vehicle_instances', 'crackdown_traffic_cars', 'crackdown_object_pool_scale',
  'crackdown_traffic_radius', 'crackdown_gpu_ring_mb'
$aSettings = Join-Path $a 'user_data\settings.toml'
$aText = if (Test-Path $aSettings) { [IO.File]::ReadAllText($aSettings) } else { '' }
foreach ($key in $keys) {
  if ($aText -match "(?m)^\s*$key\s*=\s*(\S+)") { Set-Toml (Join-Path $b 'user_data\settings.toml') $key $Matches[1] }
}

if ($Quiet) { 'Co-op is set up.'; exit 0 }
Add-Type -AssemblyName System.Windows.Forms
[void][Windows.Forms.MessageBox]::Show("Co-op is set up.`n`nPlayer 1 = copy A, controller 1. Player 2 = copy B, controller 2.`nStart with ""Start Co-op.bat"" or ""Co-op Settings.bat"".",
  'Crackdown co-op setup', 'OK', 'Information')
