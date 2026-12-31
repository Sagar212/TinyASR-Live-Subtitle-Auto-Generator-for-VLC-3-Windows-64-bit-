# install.ps1 — Install TinyASR VLC plugin DLL and register worker path
param(
    [string]$VlcDir = "C:\Program Files\VideoLAN\VLC"
)

$ErrorActionPreference = "Stop"
$Root = Split-Path -Parent $PSScriptRoot

if (-not (Test-Path (Join-Path $VlcDir "vlc.exe"))) {
    throw "VLC not found at $VlcDir. Pass -VlcDir <path>."
}

$PluginDll = Join-Path $Root "vlc-plugin\build\libtinyasr_plugin.dll"
if (-not (Test-Path $PluginDll)) {
    throw "Plugin DLL not found at $PluginDll. Run scripts\build.ps1 first."
}

$WorkerExe = Join-Path $Root "target\release\vlc-tinyasr-worker.exe"
if (-not (Test-Path $WorkerExe)) {
    throw "Worker executable not found at $WorkerExe. Run scripts\build.ps1 first."
}

foreach ($f in @("models\model.tzf", "models\silero_vad.onnx")) {
    if (-not (Test-Path (Join-Path $Root $f))) {
        throw "Required model missing: $f. Run scripts\download_models.ps1 first."
    }
}

$Target = Join-Path $VlcDir "plugins\audio_filter\libtinyasr_plugin.dll"
Copy-Item -Force $PluginDll $Target

$CfgDir = Join-Path $env:LOCALAPPDATA "TinyASR-VLC"
New-Item -ItemType Directory -Force -Path $CfgDir | Out-Null
Set-Content -Path (Join-Path $CfgDir "worker_path.txt") -Value $WorkerExe -Encoding ASCII

& (Join-Path $VlcDir "vlc-cache-gen.exe") (Join-Path $VlcDir "plugins")
Write-Host "Installed VLC audio filter to: $Target" -ForegroundColor Green
Write-Host "Registered worker path: $WorkerExe" -ForegroundColor Green
