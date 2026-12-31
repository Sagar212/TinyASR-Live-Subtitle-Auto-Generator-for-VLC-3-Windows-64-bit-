# uninstall.ps1 — Remove installed TinyASR VLC plugin, config, legacy Lua script, and temp file
param(
    [string]$VlcDir = "C:\Program Files\VideoLAN\VLC"
)

$ErrorActionPreference = "Stop"

Stop-Process -Name vlc -Force -ErrorAction SilentlyContinue
Stop-Process -Name vlc-tinyasr-worker -Force -ErrorAction SilentlyContinue

$PluginDll = Join-Path $VlcDir "plugins\audio_filter\libtinyasr_plugin.dll"
if (Test-Path $PluginDll) {
    Remove-Item -Force $PluginDll
    & (Join-Path $VlcDir "vlc-cache-gen.exe") (Join-Path $VlcDir "plugins")
    Write-Host "Removed VLC audio filter: $PluginDll" -ForegroundColor Green
}

$CfgDir = Join-Path $env:LOCALAPPDATA "TinyASR-VLC"
if (Test-Path $CfgDir) {
    Remove-Item -Recurse -Force $CfgDir
    Write-Host "Removed worker config: $CfgDir" -ForegroundColor Green
}

$ExtFile = Join-Path $env:APPDATA "vlc\lua\extensions\tinyasr_sub.lua"
if (Test-Path $ExtFile) {
    Remove-Item -Force $ExtFile
    Write-Host "Removed legacy Lua extension: $ExtFile" -ForegroundColor Green
}

$TempSub = Join-Path $env:TEMP "vlc_tinyasr_live.txt"
if (Test-Path $TempSub) {
    Remove-Item -Force $TempSub
    Write-Host "Removed temp subtitle file: $TempSub" -ForegroundColor Green
}
