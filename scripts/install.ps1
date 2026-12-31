# install.ps1 — Install TinyASR worker, Lua extension, and optional C plugin into VLC
param(
    [string]$VlcDir = "C:\Program Files\VideoLAN\VLC"
)

$ErrorActionPreference = "Stop"
$Root = Split-Path -Parent $PSScriptRoot

if (-not (Test-Path (Join-Path $VlcDir "vlc.exe"))) {
    throw "VLC not found at $VlcDir. Pass -VlcDir <path>."
}

$ExtDir = Join-Path $env:APPDATA "vlc\lua\extensions"
New-Item -ItemType Directory -Force -Path $ExtDir | Out-Null
Copy-Item -Force (Join-Path $Root "vlc-plugin\tinyasr_sub.lua") (Join-Path $ExtDir "tinyasr_sub.lua")
Write-Host "Installed Lua extension to: $ExtDir\tinyasr_sub.lua" -ForegroundColor Green

$PluginDll = Join-Path $Root "vlc-plugin\build\Release\libtinyasr_plugin.dll"
if (Test-Path $PluginDll) {
    $Target = Join-Path $VlcDir "plugins\audio_filter\libtinyasr_plugin.dll"
    Copy-Item -Force $PluginDll $Target
    & (Join-Path $VlcDir "vlc-cache-gen.exe") (Join-Path $VlcDir "plugins")
    Write-Host "Installed VLC audio filter to: $Target" -ForegroundColor Green
} else {
    Write-Host "C plugin DLL not found (build with -VlcSdkDir first). Skipping DLL install." -ForegroundColor Yellow
}

$WorkerExe = Join-Path $Root "target\release\vlc-tinyasr-worker.exe"
if (Test-Path $WorkerExe) {
    Write-Host "Worker ready at: $WorkerExe" -ForegroundColor Green
}
