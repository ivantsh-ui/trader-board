# Flash the 3.49" firmware onto the board from Windows.
#
# WHY WINDOWS AND NOT WSL
# -----------------------
# The board is plugged into the Windows host, and this machine has no
# usbipd, so WSL cannot attach the USB device. Python 3.14 is present on
# Windows, so the flash runs there against the COM port directly. The
# firmware itself is built in WSL; this script only ships and writes it.
#
# USAGE (from Windows PowerShell)
#   .\flash-touch349.ps1 -Image C:\path\to\firmware.bin
#   .\flash-touch349.ps1 -Image ... -Port COM3
#
# The image must be a MERGED factory image (bootloader + partition table +
# app in one file) -- see build-touch349.sh, which produces it.

param(
  [Parameter(Mandatory = $true)][string]$Image,
  [string]$Port = "",
  [int]$Baud = 921600
)

$ErrorActionPreference = "Stop"

if (-not (Test-Path $Image)) {
  Write-Host "No such image: $Image" -ForegroundColor Red
  exit 1
}

# --- find the board ---
if ($Port -eq "") {
  $ports = Get-CimInstance Win32_SerialPort | Select-Object -ExpandProperty DeviceID
  if (-not $ports) {
    Write-Host "No serial port found." -ForegroundColor Red
    Write-Host "Plug the board in with a DATA-capable USB-C cable, then hold BOOT and tap RESET."
    Write-Host "If the board shows up as 'USB Serial Device (COMx)' it is ready."
    exit 1
  }
  Write-Host "Serial ports: $($ports -join ', ')"
  if ($ports.Count -eq 1) { $Port = $ports[0] } else { $Port = $ports[0] }
  Write-Host "Using $Port (override with -Port if this is wrong)"
}

Write-Host "Flashing $Image to $Port ..." -ForegroundColor Cyan
py -3 -m esptool --chip esp32s3 --port $Port --baud $Baud write_flash 0x0 $Image
if ($LASTEXITCODE -ne 0) {
  Write-Host "Flash FAILED (exit $LASTEXITCODE)" -ForegroundColor Red
  Write-Host "If it failed at 'Connecting...', hold BOOT while tapping RESET and re-run."
  exit 1
}

Write-Host "Flashed OK. The board will reboot into the new firmware." -ForegroundColor Green
Write-Host "Serial log: py -3 -m serial.tools.miniterm $Port 115200"
