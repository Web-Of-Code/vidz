# Checks a directory of test exports against the original clip, using FFmpeg alone,
# so that a mistake in Vidz's own decoding or timing can't hide itself.
param([string]$Directory, [string]$Source)

$report = Get-Content (Join-Path $Directory 'report.txt')
$report | Where-Object { $_ -match '^(fps|export|cancel)' }

$fps = [double](($report | Where-Object { $_ -match '^fps=' }) -replace '^fps=(\S+).*', '$1')
$segments = $report | Where-Object { $_ -match '^segment' } | ForEach-Object {
  if ($_ -match 'start=(\d+) duration=(\d+) source_in=(\S+)') {
    [pscustomobject]@{ Start = [int]$Matches[1]; Duration = [int]$Matches[2]; SourceIn = [double]$Matches[3] }
  }
}
$last = $segments[-1]
$expected = $last.Start + $last.Duration

foreach ($name in 'h264_high.mp4', 'hevc_high.mp4', 'av1_high.mp4', 'h264_standard_720.mkv', 'h264_small.mp4') {
  $file = Join-Path $Directory $name
  "--- $name"
  if (-not (Test-Path $file)) { 'MISSING'; continue }
  $video = ffprobe -v error -select_streams v:0 -count_frames -show_entries stream=codec_name,width,height,pix_fmt,color_space,nb_read_frames,r_frame_rate -of csv=p=0 $file
  $audio = ffprobe -v error -select_streams a:0 -show_entries stream=codec_name,sample_rate,channels,duration,start_time -of csv=p=0 $file
  $format = ffprobe -v error -show_entries format=duration,bit_rate -of csv=p=0 $file
  "video: $video"
  "audio: $audio"
  "format: $format   expected_frames=$expected"
  # Decoding the whole file exposes corruption that a header check wouldn't.
  $errors = ffmpeg -v error -i $file -f null - 2>&1
  "decode errors: $(@($errors).Count)"

  # 720p is a different size, so only full-size exports compare directly.
  if ($name -like '*720*') { continue }
  foreach ($segment in $segments) {
    $sourceFrame = [math]::Round($segment.SourceIn * $fps)
    $from = $segment.Start
    $to = $segment.Start + $segment.Duration
    $sourceTo = $sourceFrame + $segment.Duration
    $filter = "[0:v]trim=start_frame=${from}:end_frame=$to,setpts=PTS-STARTPTS[a];[1:v]trim=start_frame=${sourceFrame}:end_frame=$sourceTo,setpts=PTS-STARTPTS[b];[a][b]psnr=stats_file=-"
    $lines = ffmpeg -hide_banner -i $file -i $Source -lavfi $filter -f null - 2>$null
    $values = $lines | Where-Object { $_ -match 'psnr_avg:(\S+)' } | ForEach-Object { if ($_ -match 'psnr_avg:(\S+)') { $Matches[1] } } | Where-Object { $_ -ne 'inf' } | ForEach-Object { [double]$_ }
    $stats = $values | Measure-Object -Average -Minimum
    "segment start=$from frames=$($stats.Count) psnr_avg=$([math]::Round($stats.Average, 1)) psnr_min=$([math]::Round($stats.Minimum, 1))"
  }
}
