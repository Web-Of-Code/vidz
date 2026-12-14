# Runs the Phase 0 matrix several times, appending results to benchmark_results.log.
# GPU state and per-process GPU use are sampled once a second so stalls can be explained.
param([int]$Repeats = 3, [string[]]$ExtraFiles = @())

$root = Split-Path $PSScriptRoot -Parent
$probe = Join-Path $root 'build\vidz_probe.exe'
$log = Join-Path $root 'benchmark_results.log'
$samples = Join-Path $root 'gpu_samples.log'
$processes = Join-Path $root 'gpu_processes.log'
$clips = Get-ChildItem (Join-Path $root 'testclips') -Filter *.mp4 | Sort-Object Name

$power = (Get-CimInstance Win32_Battery -ErrorAction SilentlyContinue).BatteryStatus
"--- $(Get-Date -Format s) repeats=$Repeats batteryStatus=$power (2 = on AC)" | Tee-Object -FilePath $log -Append

$query = 'timestamp,pstate,temperature.gpu,clocks.gr,clocks.mem,utilization.gpu,utilization.decoder,clocks_event_reasons.active'
$sampler = Start-Process nvidia-smi -PassThru -WindowStyle Hidden -ArgumentList @(
  "--query-gpu=$query", '--format=csv', '-l', '1', '-f', "`"$samples`"")
$processSampler = Start-Process nvidia-smi -PassThru -WindowStyle Hidden -ArgumentList @(
  'pmon', '-s', 'um', '-o', 'T', '-d', '1', '-f', "`"$processes`"")
try {
  for ($run = 1; $run -le $Repeats; $run++) {
    foreach ($clip in $clips) {
      foreach ($streams in 1, 3) {
        "run=$run started=$(Get-Date -Format HH:mm:ss)" | Tee-Object -FilePath $log -Append
        & $probe $clip.FullName --mode paced --streams $streams 2>&1 | Tee-Object -FilePath $log -Append
      }
    }
    foreach ($file in $ExtraFiles) {
      "run=$run started=$(Get-Date -Format HH:mm:ss)" | Tee-Object -FilePath $log -Append
      & $probe $file --mode paced --streams 1 2>&1 | Tee-Object -FilePath $log -Append
    }
  }
} finally {
  Stop-Process -Id $sampler.Id -ErrorAction SilentlyContinue
  Stop-Process -Id $processSampler.Id -ErrorAction SilentlyContinue
}
