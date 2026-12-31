@echo off
title TinyASR VLC Live Subtitles - Uninstaller

net session >nul 2>&1
if %errorlevel% neq 0 (
    powershell -NoProfile -Command "Start-Process '%~f0' -Verb RunAs"
    exit /b
)

taskkill /F /IM vlc.exe >nul 2>&1
taskkill /F /IM vlc-tinyasr-worker.exe >nul 2>&1
timeout /t 1 /nobreak >nul

set "VLC_DIR=C:\Program Files\VideoLAN\VLC"
set "DST=%VLC_DIR%\plugins\audio_filter\libtinyasr_plugin.dll"

if exist "%DST%" (
    del /F /Q "%DST%"
    "%VLC_DIR%\vlc-cache-gen.exe" "%VLC_DIR%\plugins"
    echo Removed TinyASR plugin from VLC.
) else (
    echo Plugin not currently installed.
)
pause
