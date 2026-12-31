# build.ps1 — Build vlc-tinyasr-worker (Rust release, AVX2-optimized)
param(
    [switch]$Release = $true,
    [string]$VlcSdkDir = ""
)

$ErrorActionPreference = "Stop"
$Root = Split-Path -Parent $PSScriptRoot
Push-Location $Root

try {
    Write-Host "=== Building Rust TinyASR worker ===" -ForegroundColor Cyan
    $env:RUSTFLAGS = "-C target-feature=+avx2"
    if ($Release) {
        cargo build --release -p vlc-tinyasr-worker
        $Bin = Join-Path $Root "target\release\vlc-tinyasr-worker.exe"
    } else {
        cargo build -p vlc-tinyasr-worker
        $Bin = Join-Path $Root "target\debug\vlc-tinyasr-worker.exe"
    }
    Write-Host "Worker binary: $Bin" -ForegroundColor Green

    if ($VlcSdkDir -and (Test-Path $VlcSdkDir)) {
        Write-Host "=== Building VLC C audio filter plugin ===" -ForegroundColor Cyan
        $BuildDir = Join-Path $Root "vlc-plugin\build"
        cmake -S (Join-Path $Root "vlc-plugin") -B $BuildDir -DVLC_SDK_DIR="$VlcSdkDir"
        cmake --build $BuildDir --config Release
    } else {
        Write-Host "Skipping VLC C plugin build (pass -VlcSdkDir <path> with VLC 3.0.x SDK and CMake installed)." -ForegroundColor Yellow
    }
} finally {
    Pop-Location
}
