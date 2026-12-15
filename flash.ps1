# ============================================================================
# ESP32_KKOS: portable build & flash script
# ============================================================================
# Requires arduino-cli in PATH (or pass -CliPath <path>) and esp32 core 2.0.9.
#
# Examples:
#   .\flash.ps1                    # build only
#   .\flash.ps1 -Upload            # build + flash (auto-detect port)
#   .\flash.ps1 -Upload -Port COM5
#   .\flash.ps1 -Upload -SelfTest  # + self-test / serial key input
# ============================================================================
param(
    [string]$Port = "",
    [switch]$Upload,
    [switch]$SelfTest,
    [string]$CliPath = "arduino-cli"
)

$ErrorActionPreference = "Stop"

$sketch = Join-Path $PSScriptRoot "ESP32_KKOS"
# Serial goes to UART0. Do not add CDCOnBoot=cdc: it moves Serial to native USB.
$fqbn = "esp32:esp32:esp32s3:FlashSize=16M,PSRAM=opi,PartitionScheme=huge_app"

$defs = "-DWT_RAW_TX"
if ($SelfTest) {
    $defs += " -DWT_RAW_SELFTEST"
}

if (-not (Get-Command $CliPath -ErrorAction SilentlyContinue)) {
    Write-Host "arduino-cli not found: $CliPath" -ForegroundColor Red
    Write-Host "Install it or pass -CliPath <full path>." -ForegroundColor Yellow
    exit 1
}

if ($Upload -and -not $Port) {
    $ports = [System.IO.Ports.SerialPort]::GetPortNames()
    if ($ports.Count -eq 0) {
        Write-Host "No serial ports found. Connect the board or pass -Port." -ForegroundColor Red
        exit 1
    }
    $Port = $ports[0]
    Write-Host "Using port $Port" -ForegroundColor Yellow
}

Write-Host "== sketch: $sketch ==" -ForegroundColor Cyan
Write-Host "== compile ($defs) ==" -ForegroundColor Cyan

& $CliPath compile --warnings all --fqbn $fqbn `
    --build-property "compiler.cpp.extra_flags=$defs" `
    --build-property "compiler.c.elf.extra_flags=-Wl,--allow-multiple-definition" `
    $sketch

if ($LASTEXITCODE -ne 0) {
    Write-Host "Compile failed: $LASTEXITCODE" -ForegroundColor Red
    exit $LASTEXITCODE
}

if ($Upload) {
    Write-Host "== upload $Port ==" -ForegroundColor Cyan
    & $CliPath upload --port $Port --fqbn $fqbn $sketch
    if ($LASTEXITCODE -ne 0) {
        Write-Host "Upload failed: $LASTEXITCODE" -ForegroundColor Red
        exit $LASTEXITCODE
    }
    Write-Host "Done." -ForegroundColor Green
}
