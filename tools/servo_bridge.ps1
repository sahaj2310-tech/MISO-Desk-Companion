# Local bridge for the robot control page: holds the ESP32 serial port and serves the page at http://localhost:8765/
# so the browser never needs Chrome's serial-port dialog.
# Usage:  powershell -ExecutionPolicy Bypass -File tools\servo_bridge.ps1 [-Page miso_app.html] [-Port COM7] [-HttpPort 8765] [-Open]
# Close this window (or press "Release COM7" on the page) to free the port for uploads.
param([string]$Page = "miso_app.html", [string]$Port = "COM7", [int]$Baud = 115200, [int]$HttpPort = 8765, [switch]$Open)

$ErrorActionPreference = "Stop"
$url = "http://localhost:$HttpPort/"
$page = Join-Path (Split-Path $PSScriptRoot -Parent) $Page
try { $Host.UI.RawUI.WindowTitle = "MISO bridge ($Port) - close this window to release the port" } catch {}

$listener = New-Object System.Net.HttpListener
$listener.Prefixes.Add($url)
try { $listener.Start() } catch {
    Write-Host "Port $HttpPort is already in use - the bridge is probably running already. Opening the page."
    if ($Open) { Start-Process $url }
    Start-Sleep -Seconds 4
    exit
}

$sp = New-Object System.IO.Ports.SerialPort $Port, $Baud, "None", 8, "One"
$sp.DtrEnable = $false   # keep the board from resetting when the port opens
$sp.RtsEnable = $false
$sp.Encoding = [System.Text.Encoding]::UTF8   # Korean answers in both directions (the default is ASCII: Korean became "?")

$script:log = New-Object System.Text.StringBuilder
$script:logBase = 0

function Add-Log([string]$s) {
    [void]$script:log.Append($s)
    if ($script:log.Length -gt 100000) {
        $cut = $script:log.Length - 50000
        [void]$script:log.Remove(0, $cut)
        $script:logBase += $cut
    }
}
function Open-Port {
    if ($sp.IsOpen) { return $true }
    try { $sp.Open(); Write-Host "[bridge] $Port open"; return $true } catch { return $false }
}
function Read-Serial {
    if (-not $sp.IsOpen) { return }
    try { $s = $sp.ReadExisting() } catch { try { $sp.Close() } catch {}; Write-Host "[bridge] lost $Port"; return }
    if ($s) { Add-Log $s; Write-Host -NoNewline $s }
}
function Send-Reply($ctx, [int]$code, [string]$type, [string]$body) {
    $bytes = [System.Text.Encoding]::UTF8.GetBytes($body)
    $res = $ctx.Response
    $res.StatusCode = $code
    $res.ContentType = $type
    $res.Headers.Add("Cache-Control", "no-store")
    $res.ContentLength64 = $bytes.Length
    $res.OutputStream.Write($bytes, 0, $bytes.Length)
    $res.Close()
}

[void](Open-Port)
if (-not $sp.IsOpen) { Write-Host "[bridge] $Port not available yet (unplugged, or open in the Serial Monitor). Will keep trying." }
Write-Host "[bridge] page: $url"
if ($Open) { Start-Process $url }

$running = $true
try {
    while ($running) {
        $task = $listener.GetContextAsync()
        while (-not $task.AsyncWaitHandle.WaitOne(100)) { Read-Serial }
        $ctx = $task.Result
        $req = $ctx.Request
        Read-Serial

        # Only this page may send commands: reject other websites (Origin) and require our header on POSTs
        $origin = $req.Headers["Origin"]
        if ($origin -and $origin -ne $url.TrimEnd('/')) { Send-Reply $ctx 403 "text/plain" "forbidden"; continue }
        if ($req.HttpMethod -eq "POST" -and $req.Headers["X-Bridge"] -ne "1") { Send-Reply $ctx 403 "text/plain" "forbidden"; continue }

        try {
            switch ($req.Url.AbsolutePath) {
                "/" {
                    Send-Reply $ctx 200 "text/html; charset=utf-8" ([System.IO.File]::ReadAllText($page, [System.Text.Encoding]::UTF8))
                }
                "/log" {
                    [void](Open-Port)
                    $since = 0L; [void][long]::TryParse($req.QueryString["since"], [ref]$since)
                    $total = $script:logBase + $script:log.Length
                    if ($since -gt $total) { $since = $script:logBase }          # bridge restarted
                    $start = [Math]::Max($since, $script:logBase) - $script:logBase
                    $text = $script:log.ToString([int]$start, $script:log.Length - [int]$start)
                    $json = @{ next = $total; text = $text; port = $Port; portOpen = $sp.IsOpen } | ConvertTo-Json -Compress
                    Send-Reply $ctx 200 "application/json" $json
                }
                "/cmd" {
                    $cmd = (New-Object System.IO.StreamReader($req.InputStream, [System.Text.Encoding]::UTF8)).ReadToEnd()
                    # up to 1200 characters: an AI answer for MISO's screen and the phone's voice is up to ~570 bytes
                    if ($cmd.Length -eq 0 -or $cmd.Length -gt 1200) { Send-Reply $ctx 400 "text/plain" "bad command"; break }
                    if (-not (Open-Port)) { Send-Reply $ctx 503 "text/plain" "$Port not available (unplugged, or open in another program)"; break }
                    try { $sp.Write($cmd); Send-Reply $ctx 200 "text/plain" "ok" }
                    catch { try { $sp.Close() } catch {}; Send-Reply $ctx 503 "text/plain" "write failed: $($_.Exception.Message)" }
                }
                "/quit" {
                    Send-Reply $ctx 200 "text/plain" "bridge stopped, $Port released"
                    $running = $false
                }
                default { Send-Reply $ctx 404 "text/plain" "not found" }
            }
        } catch {
            try { Send-Reply $ctx 500 "text/plain" $_.Exception.Message } catch {}
        }
    }
} finally {
    try { $sp.Close() } catch {}
    try { $listener.Stop() } catch {}
    Write-Host "`n[bridge] stopped, $Port released"
}
