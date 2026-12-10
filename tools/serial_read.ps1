# Read ESP32 serial output for a few seconds.
# Usage: .\serial_read.ps1 [-Port COM7] [-Baud 115200] [-Seconds 10] [-Reset]
# -Reset pulses EN via RTS (CP2102 auto-reset circuit) so boot output is captured.
param([string]$Port = "COM7", [int]$Baud = 115200, [int]$Seconds = 10, [switch]$Reset)

$sp = New-Object System.IO.Ports.SerialPort $Port, $Baud, "None", 8, "One"
$sp.DtrEnable = $false
$sp.RtsEnable = $false
$sp.Open()
try {
    if ($Reset) {
        $sp.RtsEnable = $true; Start-Sleep -Milliseconds 120; $sp.RtsEnable = $false
    }
    $end = (Get-Date).AddSeconds($Seconds)
    while ((Get-Date) -lt $end) {
        $s = $sp.ReadExisting()
        if ($s) { [Console]::Write($s) }
        Start-Sleep -Milliseconds 50
    }
} finally {
    $sp.Close()
}
