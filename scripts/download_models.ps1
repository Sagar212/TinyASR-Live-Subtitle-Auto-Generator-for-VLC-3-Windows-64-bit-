# download_models.ps1 — Download TinyASR model files from TelegramMessenger/TinyASR on Hugging Face
param(
    [string]$ModelPack = "en-ru-uk"
)

$ErrorActionPreference = "Stop"
[Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12
$Root = Split-Path -Parent $PSScriptRoot
$ModelsDir = Join-Path $Root "models"
New-Item -ItemType Directory -Force -Path $ModelsDir | Out-Null

function Decompress-Gzip($src, $dst) {
    $in = [System.IO.File]::OpenRead($src)
    $gz = New-Object System.IO.Compression.GzipStream($in, [System.IO.Compression.CompressionMode]::Decompress)
    $out = [System.IO.File]::Create($dst)
    try { $gz.CopyTo($out) } finally { $out.Close(); $gz.Close(); $in.Close() }
}

$VadGz = Join-Path $ModelsDir "silero_vad.onnx.gz"
$VadOut = Join-Path $ModelsDir "silero_vad.onnx"
Write-Host "Downloading silero_vad.onnx.gz..." -ForegroundColor Cyan
Invoke-WebRequest -Uri "https://huggingface.co/TelegramMessenger/TinyASR/resolve/main/models/silero_vad.onnx.gz" -OutFile $VadGz -UseBasicParsing
Decompress-Gzip $VadGz $VadOut
Remove-Item $VadGz -Force
Write-Host "Saved: $VadOut ($((Get-Item $VadOut).Length) bytes)" -ForegroundColor Green

$AsrGz = Join-Path $ModelsDir "$ModelPack.tzf.gz"
$AsrOut = Join-Path $ModelsDir "model.tzf"
Write-Host "Downloading $ModelPack.tzf.gz..." -ForegroundColor Cyan
Invoke-WebRequest -Uri "https://huggingface.co/TelegramMessenger/TinyASR/resolve/main/models/$ModelPack.tzf.gz" -OutFile $AsrGz -UseBasicParsing
Decompress-Gzip $AsrGz $AsrOut
Remove-Item $AsrGz -Force
Write-Host "Saved: $AsrOut ($((Get-Item $AsrOut).Length) bytes)" -ForegroundColor Green
