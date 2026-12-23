# Reads and writes the settings.toml of a copy, for the scripts next to this file. The keys are the port's current names
# (crackdown.x, ui.x, gpu.x); a file from an older version may still hold the old name of a setting, which is read when the
# new one is missing and replaced on the next write.
$script:OldNames = @{
  'crackdown.resolution_scale' = 'resolution_scale'
  'ui.fullscreen' = 'fullscreen'; 'ui.monitor' = 'monitor'; 'ui.window_width' = 'window_width'; 'ui.window_height' = 'window_height'
  'gpu.anisotropic_override' = 'anisotropic_override'
  'gpu.d3d12.allow_tearing' = 'd3d12_allow_variable_refresh_rate_and_tearing'
  'gpu.xenos.present_letterbox' = 'present_letterbox'
  'gpu.xenos.swap_post_effect' = 'swap_post_effect'
  'gpu.xenos.internal_render_scale' = 'internal_render_scale'
  'kernel.local_player_1_name' = 'local_player_1_name'
}
function Get-OldName([string]$key) {
  if ($script:OldNames.ContainsKey($key)) { return $script:OldNames[$key] }
  $key -replace '^crackdown\.', 'crackdown_'
}

# Each line with the full name of the setting on it ('' for any other line), following [table] headers.
function Get-TomlLines([string]$path) {
  if (-not (Test-Path -LiteralPath $path)) { return }
  $table = ''
  foreach ($line in [IO.File]::ReadAllLines($path)) {
    $name = ''; $value = ''
    if ($line -match '^\s*\[+\s*([^\]\s]+)\s*\]') { $table = $Matches[1] }
    elseif ($line -match '^\s*([A-Za-z0-9_.-]+)\s*=\s*("[^"]*"|''[^'']*''|[^#\s]+)') {
      $name = if ($table) { "$table.$($Matches[1])" } else { $Matches[1] }
      $value = $Matches[2].Trim('"', "'")
    }
    [pscustomobject]@{ Line = $line; Name = $name; Value = $value; Table = $table }
  }
}

function Read-Toml([string]$path, [string]$key) {
  $old = Get-OldName $key; $found = $null
  foreach ($entry in @(Get-TomlLines $path)) {
    if ($entry.Name -eq $key) { return $entry.Value }
    if ($entry.Name -eq $old) { $found = $entry.Value }
  }
  $found
}

# Sets one setting and leaves every other line alone. $value is written as is, so strings must carry their quotes.
function Set-Toml([string]$path, [string]$key, [string]$value) {
  $old = Get-OldName $key
  $lines = [Collections.Generic.List[string]]::new(); $firstTable = -1; $placed = $false
  foreach ($entry in @(Get-TomlLines $path)) {
    if ($entry.Name -eq $key -or $entry.Name -eq $old) {
      if (-not $placed) {
        # In its own [table] the line keeps the short name it has there.
        $short = if ($entry.Table -and $entry.Name -eq $key) { $key.Substring($entry.Table.Length + 1) } else { $key }
        $lines.Add("$short = $value"); $placed = $true
      }
      continue
    }
    if ($firstTable -lt 0 -and $entry.Line -match '^\s*\[') { $firstTable = $lines.Count }
    $lines.Add($entry.Line)
  }
  if (-not $placed) {
    # Beside a [crackdown] table a flat crackdown.x key is not valid TOML, so the setting goes into the deepest table that
    # holds its scope; otherwise it is a flat key above the first table.
    $at = -1; $short = $key; $scope = $key
    while ($at -lt 0 -and $scope.Contains('.')) {
      $scope = $scope.Substring(0, $scope.LastIndexOf('.'))
      $header = "^\s*\[\s*$([regex]::Escape($scope))\s*\]"
      for ($i = 0; $i -lt $lines.Count; $i++) {
        if ($lines[$i] -match $header) { $at = $i + 1; $short = $key.Substring($scope.Length + 1); break }
      }
    }
    if ($at -lt 0) { $at = if ($firstTable -ge 0) { $firstTable } else { $lines.Count } }
    $lines.Insert($at, "$short = $value")
  }
  New-Item -ItemType Directory -Force (Split-Path $path) | Out-Null
  [IO.File]::WriteAllText($path, ($lines -join "`n") + "`n", (New-Object Text.UTF8Encoding $false))
}
