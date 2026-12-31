@echo off
title TinyASR VLC Live Subtitles - Installer

:: Request Administrator rights automatically if not already elevated
net session >nul 2>&1
if %errorlevel% neq 0 (
    echo Requesting Administrator permission to install into VLC...
    powershell -NoProfile -Command "Start-Process '%~f0' -Verb RunAs"
    exit /b
)

echo === Installing TinyASR Live Subtitles for VLC ===
taskkill /F /IM vlc.exe >nul 2>&1
timeout /t 1 /nobreak >nul

set "SRC=%~dp0vlc-plugin\build\libtinyasr_plugin.dll"
set "VLC_DIR=C:\Program Files\VideoLAN\VLC"
set "DST=%VLC_DIR%\plugins\audio_filter\libtinyasr_plugin.dll"

if not exist "%SRC%" (
    echo ERROR: Plugin DLL not found at: %SRC%
    pause
    exit /b 1
)

if not exist "%VLC_DIR%\vlc.exe" (
    echo ERROR: VLC not found at: %VLC_DIR%
    pause
    exit /b 1
)

copy /Y "%SRC%" "%DST%"
if %errorlevel% neq 0 (
    echo ERROR: Failed to copy plugin DLL.
    pause
    exit /b 1
)

"%VLC_DIR%\vlc-cache-gen.exe" "%VLC_DIR%\plugins"
echo.
echo SUCCESS! TinyASR Live Subtitles plugin installed.
echo Open VLC and play any video - subtitles start automatically!
echo (Enable TinyASR once in: Tools - Preferences - All - Audio - Filters)
pause
