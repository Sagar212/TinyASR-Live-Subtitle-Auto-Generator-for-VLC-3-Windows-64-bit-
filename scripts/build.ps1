# build.ps1 — Build vlc-tinyasr-worker (Rust release, AVX2) and libtinyasr_plugin.dll (MinGW-w64)
param(
    [switch]$Debug,
    [string]$VlcIncludeDir = ""
)

$ErrorActionPreference = "Stop"
$Root = Split-Path -Parent $PSScriptRoot
Push-Location $Root

try {
    Write-Host "=== Building Rust TinyASR worker ===" -ForegroundColor Cyan
    $env:RUSTFLAGS = "-C target-feature=+avx2"
    if ($Debug) {
        cargo build -p vlc-tinyasr-worker
        $Bin = Join-Path $Root "target\debug\vlc-tinyasr-worker.exe"
    } else {
        cargo build --release -p vlc-tinyasr-worker
        $Bin = Join-Path $Root "target\release\vlc-tinyasr-worker.exe"
    }
    Write-Host "Worker binary: $Bin" -ForegroundColor Green

    $Inc = if ($VlcIncludeDir) { $VlcIncludeDir } else { Join-Path $Root "vlc-sdk\vlc-3.0.24\include" }
    $BuildDir = Join-Path $Root "vlc-plugin\build"
    $VlcDll = "C:\Program Files\VideoLAN\VLC\libvlccore.dll"

    $Gcc = Get-Command x86_64-w64-mingw32-gcc -ErrorAction SilentlyContinue
    if (-not $Gcc) {
        $found = Get-ChildItem -Path "$env:LOCALAPPDATA\Microsoft\WinGet\Packages" -Recurse -Filter "x86_64-w64-mingw32-gcc.exe" -ErrorAction SilentlyContinue | Select-Object -First 1
        if ($found) {
            $env:PATH = "$($found.DirectoryName);$env:PATH"
            $Gcc = Get-Command x86_64-w64-mingw32-gcc -ErrorAction SilentlyContinue
        }
    }

    if ($Gcc -and (Test-Path $Inc)) {
        Write-Host "=== Building VLC C audio filter plugin (MinGW-w64) ===" -ForegroundColor Cyan
        New-Item -ItemType Directory -Force -Path $BuildDir | Out-Null
        if (-not (Test-Path (Join-Path $BuildDir "libvlccore.a")) -and (Test-Path $VlcDll)) {
            Push-Location $BuildDir
            gendef $VlcDll 2>$null
            dlltool -d libvlccore.def -l libvlccore.a -D libvlccore.dll
            Pop-Location
        }
        x86_64-w64-mingw32-gcc -shared -O2 -Wall -Wno-unused-parameter -static-libgcc -std=c11 `
            -D__PLUGIN__ -D_WIN32_WINNT=0x0A00 `
            -I"$Inc" -I"$Inc\vlc" `
            (Join-Path $Root "vlc-plugin\tinyasr_filter.c") `
            -L"$BuildDir" -lvlccore -lws2_32 `
            -o (Join-Path $BuildDir "libtinyasr_plugin.dll")
        if ($LASTEXITCODE -ne 0) { throw "VLC C plugin compilation failed ($LASTEXITCODE)" }
        Write-Host "Plugin DLL: $(Join-Path $BuildDir 'libtinyasr_plugin.dll')" -ForegroundColor Green
    } else {
        Write-Host "Skipping VLC C plugin build (MinGW-w64 gcc or VLC 3.0.x include dir not found)." -ForegroundColor Yellow
    }
} finally {
    Pop-Location
}
