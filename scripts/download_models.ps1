# download_models.ps1 — Download TinyASR model files into models/
param(
    [string]$Language = "en"
)

$ErrorActionPreference = "Stop"
$Root = Split-Path -Parent $PSScriptRoot
$ModelsDir = Join-Path $Root "models"
New-Item -ItemType Directory -Force -Path $ModelsDir | Out-Null

Write-Host "=== TinyASR Model Setup ===" -ForegroundColor Cyan
Write-Host "Language requested: $Language"
Write-Host "Target directory:   $ModelsDir"
Write-Host ""
Write-Host "TinyASR INT4 models (.tzf) and silero_vad.onnx are hosted by dkaraush/tinyasr." -ForegroundColor Yellow
Write-Host "Visit https://github.com/dkaraush/tinyasr/releases or https://huggingface.co/dkaraush/tinyasr" -ForegroundColor Yellow
Write-Host "Download:"
Write-Host "  1. <lang>.tzf (rename or pass via --model)"
Write-Host "  2. silero_vad.onnx (pass via --vad)"
Write-Host "and place both files in: $ModelsDir"
