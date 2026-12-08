# Runs bench.ps1 N times for one build and prints the median of the key numbers.
# Needs CRACKDOWN_BENCH_DIR (see bench.ps1); results go to CRACKDOWN_BENCH_OUT (default out\bench).
param([Parameter(Mandatory)] [string]$Label, [int]$Runs = 3, [string]$Build = (Join-Path (Split-Path $PSScriptRoot -Parent) 'build'), [switch]$Profile)
if (-not $env:CRACKDOWN_BENCH_DIR) { throw 'Set CRACKDOWN_BENCH_DIR to the folder of the installed Bench copy' }
$out = if ($env:CRACKDOWN_BENCH_OUT) { $env:CRACKDOWN_BENCH_OUT } else { Join-Path (Split-Path $PSScriptRoot -Parent) 'out\bench' }
$bench = Join-Path $env:CRACKDOWN_BENCH_DIR 'user_data\settings.toml'
$lines = Get-Content $bench | Where-Object { $_ -notmatch '^crackdown_bench_profile\s*=' }
$lines += "crackdown_bench_profile = $(if ($Profile) { 'true' } else { 'false' })"
[System.IO.File]::WriteAllLines($bench, $lines)
$keys = 'avg_fps', 'low1_fps', 'frame_ms_p50', 'frame_ms_p99', 'work_ms_p50', 'spikes_over_16_7ms', 'spikes_over_33_3ms', 'gpu_util_avg'
$all = @{}
for ($i = 1; $i -le $Runs; $i++) {
  $l = "$Label-$i"
  & "$PSScriptRoot\bench.ps1" -Label $l -Build $Build -NoDeploy:($i -gt 1) | Out-Null
  $f = Join-Path $out "$l.txt"
  if (-not (Test-Path $f)) { "run ${i}: NO RESULT"; continue }
  $kv = @{}
  Get-Content $f | ForEach-Object { if ($_ -match '^(\w+)=(.*)$') { $kv[$Matches[1]] = $Matches[2] } }
  "run ${i}: avg $($kv.avg_fps) low1 $($kv.low1_fps) p50 $($kv.frame_ms_p50) gpu $($kv.gpu_util_avg)"
  foreach ($k in $keys) { if ($kv.ContainsKey($k)) { if (-not $all[$k]) { $all[$k] = @() }; $all[$k] += [double]$kv[$k] } }
}
$summary = "== $Label median of ${Runs}:"
foreach ($k in $keys) {
  if ($all[$k]) { $s = $all[$k] | Sort-Object; $summary += " $k=$($s[[int][Math]::Floor($s.Count / 2)])" }
}
$summary
Add-Content (Join-Path $out 'summary.txt') "$(Get-Date -Format 'yyyy-MM-dd HH:mm') $summary"
