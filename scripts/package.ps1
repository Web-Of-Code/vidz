# Gathers only what Vidz needs to run into build\stage, then builds the installer.
$root = Split-Path $PSScriptRoot -Parent
$build = Join-Path $root 'build'
$stage = Join-Path $build 'stage'
$deploy = 'C:\Qt\6.8.3\msvc2022_64\bin\windeployqt.exe'

if (Test-Path $stage) { [System.IO.Directory]::Delete($stage, $true) }
New-Item -ItemType Directory -Force $stage | Out-Null
Copy-Item (Join-Path $build 'vidz.exe') $stage

$vc = 'C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat'
cmd /c "`"$vc`" >nul && `"$deploy`" --release --no-translations --no-opengl-sw --no-compiler-runtime --qmldir `"$root\qml`" `"$stage\vidz.exe`"" 2>&1 | Out-Null
if ($LASTEXITCODE -ne 0) { throw 'windeployqt failed' }

# The C++ runtime goes beside the app, so that it runs on a PC without it installed.
$redist = Get-ChildItem 'C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Redist\MSVC' -Directory |
  Sort-Object Name -Descending | ForEach-Object { Join-Path $_.FullName 'x64\Microsoft.VC143.CRT' } | Where-Object { Test-Path $_ } | Select-Object -First 1
if (-not $redist) { throw 'The C++ runtime files were not found' }
Copy-Item (Join-Path $redist '*.dll') $stage

# These only serve Qt's Direct3D 12 mode, and Vidz runs on Direct3D 11.
foreach ($unused in 'dxcompiler.dll', 'dxil.dll') {
  $file = Join-Path $stage $unused
  if (Test-Path $file) { [System.IO.File]::Delete($file) }
}

# Only the libraries Vidz links to: this skips FFmpeg's large filter and device parts.
foreach ($pattern in 'avcodec-*.dll', 'avformat-*.dll', 'avutil-*.dll', 'swscale-*.dll', 'swresample-*.dll', 'onnxruntime.dll', 'DirectML.dll') {
  Copy-Item (Join-Path $build $pattern) $stage
}
New-Item -ItemType Directory -Force (Join-Path $stage 'models') | Out-Null
Copy-Item (Join-Path $build 'models\rvm_mobilenetv3_fp32.onnx') (Join-Path $stage 'models')
Copy-Item (Join-Path $root 'installer\THIRD_PARTY.txt') $stage
# Captions, the transcript and Enhance voice run these scripts with the WhisperX environment, from beside vidz.exe.
New-Item -ItemType Directory -Force (Join-Path $stage 'scripts') | Out-Null
Copy-Item (Join-Path $root 'scripts\transcribe_words.py') (Join-Path $stage 'scripts')
Copy-Item (Join-Path $root 'scripts\enhance_audio.py') (Join-Path $stage 'scripts')

# Vidz has its own look, so Qt's other interface styles are never loaded.
$controls = Join-Path $stage 'qml\QtQuick\Controls'
foreach ($style in 'Fusion', 'Imagine', 'Material', 'Universal', 'FluentWinUI3', 'Windows') {
  $folder = Join-Path $controls $style
  if (Test-Path $folder) { [System.IO.Directory]::Delete($folder, $true) }
}
Get-ChildItem $stage -Recurse -Include *.pdb, *.qmltypes | ForEach-Object { [System.IO.File]::Delete($_.FullName) }

$megabytes = [math]::Round((Get-ChildItem $stage -Recurse -File | Measure-Object Length -Sum).Sum / 1MB)
"stage size: $megabytes MB"
Get-ChildItem $stage -File | Sort-Object Length -Descending | Select-Object -First 8 Name, @{ n = 'MB'; e = { [math]::Round($_.Length / 1MB) } } | Format-Table -AutoSize

$compilers = @("$env:LOCALAPPDATA\Programs\Inno Setup 6\ISCC.exe", "${env:ProgramFiles(x86)}\Inno Setup 6\ISCC.exe", "$env:ProgramFiles\Inno Setup 6\ISCC.exe")
$iscc = $compilers | Where-Object { Test-Path $_ } | Select-Object -First 1
if (-not $iscc) { throw 'Inno Setup is not installed' }
& $iscc /Q (Join-Path $root 'installer\vidz.iss')
if ($LASTEXITCODE -ne 0) { throw 'The installer failed to build' }
Get-ChildItem (Join-Path $root 'dist') -Filter *.exe | Select-Object Name, @{ n = 'MB'; e = { [math]::Round($_.Length / 1MB) } } | Format-Table -AutoSize
