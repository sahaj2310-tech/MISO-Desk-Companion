# Send text to the ESP32 over serial and show the reply.
# Usage: .\serial_send.ps1 -Text "h" [-Port COM7] [-Baud 115200] [-Seconds 2]
param([Parameter(Mandatory)][string]$Text, [string]$Port = "COM7", [int]$Baud = 115200, [int]$Seconds = 2)

$sp = New-Object System.IO.Ports.SerialPort $Port, $Baud, "None", 8, "One"
$sp.DtrEnable = $false
$sp.RtsEnable = $false
$sp.Open()
try {
    $sp.Write($Text)
    $end = (Get-Date).AddSeconds($Seconds)
    while ((Get-Date) -lt $end) {
        $s = $sp.ReadExisting()
        if ($s) { [Console]::Write($s) }
        Start-Sleep -Milliseconds 50
    }
} finally {
    $sp.Close()
}
