# Automated benchmark run on the Bench copy (never touches A/B): copies a build's binaries in, starts the game, the
# in-game bench mode (crackdown_bench_seconds) drives menus + gameplay and writes bench_result.txt, then exits.
# Results land in $env:CRACKDOWN_BENCH_OUT (default: out\bench in the repository) as <Label>.txt (+ .csv). Kills only
# the Bench process on timeout. The Bench copy is a separate installed copy of the game: set CRACKDOWN_BENCH_DIR (or
# pass -BenchDir) to its folder.
param(
  [Parameter(Mandatory)] [string]$Label,
  [string]$Build = (Join-Path (Split-Path $PSScriptRoot -Parent) 'build'),
  [string]$BenchDir = $env:CRACKDOWN_BENCH_DIR,
  [int]$TimeoutSec = 330,
  [switch]$ColdCache,   # delete the Bench shader cache first
  [switch]$NoDeploy
)
if (-not $BenchDir) { throw 'Set CRACKDOWN_BENCH_DIR or pass -BenchDir: the folder of the installed Bench copy' }
$bench = $BenchDir
$out = if ($env:CRACKDOWN_BENCH_OUT) { $env:CRACKDOWN_BENCH_OUT } else { Join-Path (Split-Path $PSScriptRoot -Parent) 'out\bench' }
New-Item -ItemType Directory -Force $out | Out-Null
function Get-BenchProc { Get-CimInstance Win32_Process -Filter "Name='crackdown.exe'" | Where-Object { $_.ExecutablePath -like "$bench\*" } }
Get-BenchProc | ForEach-Object { Stop-Process -Id $_.ProcessId -Force }
Start-Sleep 2
if (-not $NoDeploy) {
  foreach ($f in 'crackdown.exe', 'crackdown.pdb', 'rexruntimerd.dll', 'rexgpu-xenosrd.dll', 'rexruntime.dll', 'rexgpu-xenos.dll', 'amd_fidelityfx_dx12drel.dll', 'amd_fidelityfx_dx12.dll') {
    $src = Join-Path $Build $f
    if (Test-Path $src) { Copy-Item $src "$bench\$f" -Force }
  }
}
if ($ColdCache) { Remove-Item "$bench\user_data\cache\shaders" -Recurse -Force -ErrorAction SilentlyContinue }
Remove-Item "$bench\bench_result.txt", "$bench\bench_result.txt.csv" -ErrorAction SilentlyContinue
Add-Type -AssemblyName System.Drawing
Add-Type @"
using System; using System.Runtime.InteropServices;
public class BW { [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr h, out RECT r);
public struct RECT { public int L, T, R, B; } }
"@ -ErrorAction SilentlyContinue
function Save-Shot([System.Diagnostics.Process]$proc, [string]$file) {
  try {
    $proc.Refresh(); $r = New-Object BW+RECT; [BW]::GetWindowRect($proc.MainWindowHandle, [ref]$r) | Out-Null
    $w = $r.R - $r.L; $h = $r.B - $r.T; if ($w -le 0) { return }
    $bmp = New-Object System.Drawing.Bitmap $w, $h; $g = [System.Drawing.Graphics]::FromImage($bmp)
    $g.CopyFromScreen($r.L, $r.T, 0, 0, $bmp.Size)
    (New-Object System.Drawing.Bitmap $bmp, ([int]($w / 2)), ([int]($h / 2))).Save($file)
  } catch {}
}
$start = Get-Date
$p = Start-Process -FilePath "$bench\crackdown.exe" -WorkingDirectory $bench -PassThru
$inWorld = $null; $shots = 0; $gpu = [System.Collections.Generic.List[int]]::new(); $lastGpu = Get-Date
while (-not $p.HasExited -and ((Get-Date) - $start).TotalSeconds -lt $TimeoutSec) {
  Start-Sleep 2
  if (-not $inWorld) {
    $cur = Get-ChildItem (Join-Path $bench "logs") -Filter "crackdown_*.log" | Sort-Object LastWriteTime | Select-Object -Last 1
    if ($cur -and $cur.LastWriteTime -gt $start -and (Select-String $cur.FullName -Pattern 'BENCH\] in the world' -Quiet)) { $inWorld = Get-Date }
  } else {
    if (((Get-Date) - $inWorld).TotalSeconds -gt 15 -and ((Get-Date) - $lastGpu).TotalSeconds -ge 2) {
      $lastGpu = Get-Date; $u = & nvidia-smi --query-gpu=utilization.gpu --format=csv,noheader,nounits 2>$null; if ($u) { $gpu.Add([int]$u) }
    }
  }
  if ($inWorld -and $shots -lt 2 -and ((Get-Date) - $inWorld).TotalSeconds -gt (25 + 30 * $shots)) {
    Save-Shot $p "$out\$Label-$shots.png"; $shots++
  }
}
$elapsed = [int]((Get-Date) - $start).TotalSeconds
if (-not $p.HasExited) { Get-BenchProc | ForEach-Object { Stop-Process -Id $_.ProcessId -Force }; "TIMEOUT after $elapsed s" }
$log = Get-ChildItem "$bench\logs\crackdown_*.log" | Sort-Object LastWriteTime | Select-Object -Last 1
if (Test-Path "$bench\bench_result.txt") {
  Copy-Item "$bench\bench_result.txt" "$out\$Label.txt" -Force
  Copy-Item "$bench\bench_result.txt.csv" "$out\$Label.csv" -Force
  if ($gpu.Count) { $g = [int](($gpu | Measure-Object -Average).Average); Add-Content "$out\$Label.txt" "gpu_util_avg=$g" }
  if (Test-Path "$bench\bench_result.txt.profile.txt") { Move-Item "$bench\bench_result.txt.profile.txt" "$out\$Label.profile.txt" -Force }
  $pos = Select-String $log.FullName -Pattern 'BENCH\] player at' | ForEach-Object { ($_.Line -split 'player at ')[1] }
  Add-Content "$out\$Label.txt" ("positions=" + ($pos -join ' | '))
  "== $Label ($elapsed s)"
  Get-Content "$out\$Label.txt"
} else {
  "NO RESULT ($Label, $elapsed s); log: $($log.FullName)"
  Select-String $log.FullName -Pattern 'BENCH|AUTOCOOP|GUEST_FAULT|HANG|error' | Select-Object -Last 15 | ForEach-Object { $_.Line.Substring(0, [Math]::Min(220, $_.Line.Length)) }
}
