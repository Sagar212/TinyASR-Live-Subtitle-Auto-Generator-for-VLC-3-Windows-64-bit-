@echo off
title TinyASR VLC Live Subtitles - Installer

:: Request Administrator rights automatically if not already elevated
net session >nul 2>&1
if %errorlevel% neq 0 (
    echo Requesting Administrator permission to install into VLC...
    powershell -NoProfile -Command "Start-Process '%~f0' -Verb RunAs"
    exit /b
)

echo === Installing TinyASR Live Subtitles for VLC 3 (64-bit) ===
taskkill /F /IM vlc.exe >nul 2>&1
taskkill /F /IM vlc-tinyasr-worker.exe >nul 2>&1
timeout /t 1 /nobreak >nul

set "ROOT=%~dp0"
set "SRC=%ROOT%vlc-plugin\build\libtinyasr_plugin.dll"
set "WORKER=%ROOT%target\release\vlc-tinyasr-worker.exe"
set "MODEL=%ROOT%models\model.tzf"
set "VAD=%ROOT%models\silero_vad.onnx"
set "VLC_DIR=C:\Program Files\VideoLAN\VLC"
set "DST=%VLC_DIR%\plugins\audio_filter\libtinyasr_plugin.dll"
set "CFG_DIR=%LOCALAPPDATA%\TinyASR-VLC"

if not exist "%SRC%" (
    echo ERROR: Plugin DLL not found at: %SRC%
    pause
    exit /b 1
)
if not exist "%WORKER%" (
    echo ERROR: Worker executable not found at: %WORKER%
    pause
    exit /b 1
)
if not exist "%MODEL%" (
    echo ERROR: TinyASR model missing at: %MODEL%
    echo Place model.tzf in the models\ folder or run scripts\download_models.ps1.
    pause
    exit /b 1
)
if not exist "%VAD%" (
    echo ERROR: Silero VAD model missing at: %VAD%
    echo Place silero_vad.onnx in the models\ folder or run scripts\download_models.ps1.
    pause
    exit /b 1
)
if not exist "%VLC_DIR%\vlc.exe" (
    echo ERROR: 64-bit VLC 3.0.x not found at: %VLC_DIR%
    pause
    exit /b 1
)

copy /Y "%SRC%" "%DST%"
if %errorlevel% neq 0 (
    echo ERROR: Failed to copy plugin DLL. Make sure VLC is closed.
    pause
    exit /b 1
)

:: Record worker path so the plugin finds it automatically from any folder
if not exist "%CFG_DIR%" mkdir "%CFG_DIR%"
>"%CFG_DIR%\worker_path.txt" echo %WORKER%

"%VLC_DIR%\vlc-cache-gen.exe" "%VLC_DIR%\plugins"
echo.
echo SUCCESS! TinyASR Live Subtitles plugin installed.
echo Worker path registered: %WORKER%
echo Open VLC and play any video - subtitles start automatically!
echo (Enable TinyASR once in: Tools - Preferences - All - Audio - Filters)
pause
