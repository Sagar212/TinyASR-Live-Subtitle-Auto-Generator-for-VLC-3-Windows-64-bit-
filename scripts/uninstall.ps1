# uninstall.ps1 — Remove installed TinyASR VLC extension and audio filter plugin
param(
    [string]$VlcDir = "C:\Program Files\VideoLAN\VLC"
)

$ErrorActionPreference = "Stop"

$ExtFile = Join-Path $env:APPDATA "vlc\lua\extensions\tinyasr_sub.lua"
if (Test-Path $ExtFile) {
    Remove-Item -Force $ExtFile
    Write-Host "Removed Lua extension: $ExtFile" -ForegroundColor Green
}

$PluginDll = Join-Path $VlcDir "plugins\audio_filter\libtinyasr_plugin.dll"
if (Test-Path $PluginDll) {
    Remove-Item -Force $PluginDll
    & (Join-Path $VlcDir "vlc-cache-gen.exe") (Join-Path $VlcDir "plugins")
    Write-Host "Removed VLC audio filter: $PluginDll" -ForegroundColor Green
}
