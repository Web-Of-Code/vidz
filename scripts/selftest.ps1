# Runs the app's playback self-test on each file, sampling GPU state once a second.
param([string]$OutputDirectory, [string[]]$Files, [int]$Repeats = 1)

$root = Split-Path $PSScriptRoot -Parent
$exe = Join-Path $root 'build\vidz.exe'
$samples = Join-Path $OutputDirectory 'selftest_gpu.csv'
$query = 'timestamp,pstate,clocks.gr,clocks.mem,utilization.gpu,utilization.decoder'
$sampler = Start-Process nvidia-smi -PassThru -WindowStyle Hidden -ArgumentList @(
  "--query-gpu=$query", '--format=csv,noheader', '-l', '1', '-f', "`"$samples`"")
try {
  for ($run = 1; $run -le $Repeats; $run++) {
    for ($index = 0; $index -lt $Files.Count; $index++) {
      $report = Join-Path $OutputDirectory "selftest_${index}_$run.txt"
      "--- run=$run file=$($Files[$index]) started=$(Get-Date -Format HH:mm:ss)"
      $process = Start-Process $exe -PassThru -ArgumentList @('--self-test', "`"$report`"", "`"$($Files[$index])`"")
      if (-not $process.WaitForExit(240000)) {
        Stop-Process -Id $process.Id -Force
        'TIMEOUT'
      } else {
        "exit=$($process.ExitCode)"
      }
      Get-Content $report | Where-Object { $_ -notmatch '^progress' }
    }
  }
} finally {
  Stop-Process -Id $sampler.Id -ErrorAction SilentlyContinue
}
