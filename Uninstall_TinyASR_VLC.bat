@echo off
title TinyASR VLC Live Subtitles - Uninstaller

net session >nul 2>&1
if %errorlevel% neq 0 (
    powershell -NoProfile -Command "Start-Process '%~f0' -Verb RunAs"
    exit /b
)

echo === Uninstalling TinyASR Live Subtitles for VLC ===
taskkill /F /IM vlc.exe >nul 2>&1
taskkill /F /IM vlc-tinyasr-worker.exe >nul 2>&1
timeout /t 1 /nobreak >nul

set "VLC_DIR=C:\Program Files\VideoLAN\VLC"
set "DST=%VLC_DIR%\plugins\audio_filter\libtinyasr_plugin.dll"
set "CFG_DIR=%LOCALAPPDATA%\TinyASR-VLC"
set "LEGACY_LUA=%APPDATA%\vlc\lua\extensions\tinyasr_sub.lua"
set "TEMP_SUB=%TEMP%\vlc_tinyasr_live.txt"

if exist "%DST%" (
    del /F /Q "%DST%"
    "%VLC_DIR%\vlc-cache-gen.exe" "%VLC_DIR%\plugins"
    echo Removed VLC audio filter plugin: %DST%
) else (
    echo Plugin DLL not currently installed.
)

if exist "%CFG_DIR%" (
    rmdir /S /Q "%CFG_DIR%"
    echo Removed worker configuration: %CFG_DIR%
)

if exist "%LEGACY_LUA%" (
    del /F /Q "%LEGACY_LUA%"
    echo Removed legacy Lua extension: %LEGACY_LUA%
)

if exist "%TEMP_SUB%" (
    del /F /Q "%TEMP_SUB%"
    echo Removed temp subtitle file: %TEMP_SUB%
)

echo.
echo Uninstall complete. You may also uncheck TinyASR under VLC Tools - Preferences - All - Audio - Filters.
pause
