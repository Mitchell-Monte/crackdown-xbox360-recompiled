# Builds the co-op release folder and zip from a Release build of this repository plus the launcher scripts in this
# folder. Local only: it never uploads anything. The package holds no game files, saves, logs or personal settings;
# a final scan fails the build if any file is game data or names a private path.
#   powershell -File coop\Make-CoopPackage.ps1 [-Build build-release] [-Out dist]
param(
  [string]$Build = (Join-Path (Split-Path $PSScriptRoot -Parent) 'build-release'),
  [string]$Out = (Join-Path (Split-Path $PSScriptRoot -Parent) 'dist'),
  [string]$Version = ''
)
$ErrorActionPreference = 'Stop'
$repo = Split-Path $PSScriptRoot -Parent
$coop = $PSScriptRoot
if (-not $Version) {
  $cmake = [IO.File]::ReadAllText((Join-Path $repo 'CMakeLists.txt'))
  if ($cmake -notmatch 'project\(crackdown VERSION ([0-9.]+)') { throw 'No project version in CMakeLists.txt' }
  $Version = "v$($Matches[1])-coop"
}
$name = "Crackdown-Coop-$Version"
$stage = Join-Path $Out $name
if (Test-Path $stage) { Remove-Item $stage -Recurse -Force }
$a = Join-Path $stage 'A'
New-Item -ItemType Directory -Force $a, (Join-Path $a 'licenses') | Out-Null

# Program files for copy A. Setup Co-op.bat makes B from A on the player's PC.
. (Join-Path $repo 'tools\build-common.ps1')
. (Join-Path $repo 'tools\rexruntime-patch.ps1')
$runtime = @(Get-RexglueStagedNames 'Release' (Get-RexglueLayout $repo 'Release'))
foreach ($item in @('crackdown.exe', 'trg-updater.exe') + $runtime + @('crackdown.toml', 'glyphs', 'assets')) {
  $source = Join-Path $Build $item
  if (-not (Test-Path $source)) { throw "Missing in the build: $source" }
  Copy-Item $source (Join-Path $a $item) -Recurse -Force
}
Copy-Item (Join-Path $repo 'packaging\fonts') (Join-Path $a 'fonts') -Recurse -Force
Copy-Item (Join-Path $repo 'LICENSE') $a
Copy-Item (Join-Path $repo 'packaging\licenses\*') (Join-Path $a 'licenses')
$readme = [IO.File]::ReadAllText((Join-Path $repo 'packaging\README.txt')).Replace('@VERSION@', $Version)
[IO.File]::WriteAllText((Join-Path $a 'README.txt'), $readme, (New-Object Text.UTF8Encoding $false))
[IO.File]::WriteAllText((Join-Path $a 'version.txt'), $Version, (New-Object Text.UTF8Encoding $false))

# Launcher scripts and docs.
$scripts = 'Start Co-op.bat', 'Start Split Screen.bat', 'Start Solo.bat', 'Relaunch Co-op.bat', 'Co-op Settings.bat',
  'Co-op Settings.ps1', 'Setup Co-op.bat', 'Setup-Coop.ps1', 'CoopToml.ps1', 'CoopMenu.ps1', 'Start-Crackdown.ps1', 'HOW TO PLAY.txt'
foreach ($item in $scripts) { Copy-Item (Join-Path $coop $item) (Join-Path $stage $item) -Force }
[IO.File]::WriteAllText((Join-Path $stage 'launcher.ini'), "players = 2`r`nscreen = two`r`ntraffic = 100`r`ncars = 128`r`nsplit_cores = 0`r`n",
  (New-Object Text.UTF8Encoding $false))

# Scan: no game data, no private paths or names.
$bad = @()
$gameNames = '\.(xex|xexp|iso|xcp|stfs|god|str|xwb|xzp|bik|sav|log|dmp|pdb)$|^image_|default\.xex|\.pak$|texture_pack|video_pack'
# The user name and the folders this build came from, so no local path leaks into the package.
$repoParent = Split-Path (Split-Path $PSScriptRoot -Parent) -Parent
$folder = Split-Path $repoParent -Leaf  # as part of a path: the name alone can be an ordinary word
$words = @($env:USERNAME, "\$folder\", "/$folder/", $env:CRACKDOWN_PRIVATE_WORDS, 'C:\Users\', 'C:/Users/') |
  Where-Object { $_ -and $_.Length -ge 4 }
$latin1 = [Text.Encoding]::GetEncoding(28591)
Get-ChildItem $stage -Recurse -File | ForEach-Object {
  if ($_.Name -match $gameNames) { $bad += "game or private file: $($_.FullName)" }
  $bytes = [IO.File]::ReadAllBytes($_.FullName)
  $head = $latin1.GetString($bytes, 0, [Math]::Min(4, $bytes.Length))
  if ('XEX2', 'LIVE', 'PIRS', 'CON ' -contains $head) { $bad += "Xbox 360 file: $($_.FullName)" }
  $text = $latin1.GetString($bytes)
  $wide = [Text.Encoding]::Unicode
  foreach ($word in $words) {
    if ($text.IndexOf($word, [StringComparison]::OrdinalIgnoreCase) -ge 0 -or
        $text.IndexOf($latin1.GetString($wide.GetBytes($word)), [StringComparison]::OrdinalIgnoreCase) -ge 0) {
      $bad += "'$word' in $($_.FullName)"
    }
  }
}
if ($bad) { $bad | ForEach-Object { Write-Warning $_ }; throw "Package scan failed ($($bad.Count) problems); nothing zipped." }

$zip = Join-Path $Out "$name.zip"
if (Test-Path $zip) { Remove-Item $zip -Force }
Compress-Archive -Path $stage -DestinationPath $zip -CompressionLevel Optimal
$size = [math]::Round((Get-Item $zip).Length / 1MB, 1)
$hash = (Get-FileHash $zip -Algorithm SHA256).Hash
[IO.File]::WriteAllText("$zip.sha256", "$hash  $name.zip`r`n", (New-Object Text.UTF8Encoding $false))
"Package: $zip ($size MB), SHA-256 $hash, scan clean"
