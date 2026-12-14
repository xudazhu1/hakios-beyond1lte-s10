# capture-live.ps1 -- record the phone's serial port until told to stop.
#
# Runs indefinitely (or for -Seconds) and reconnects every time the USB serial port comes back, so a reboot is
# captured from its first line.  Everything is written to -Out as it arrives (AutoFlush), so stopping at any moment
# keeps what was recorded so far.
#
# Stop it at any time by creating the stop file (it is removed on start, so an old one never stops a new run):
#     New-Item -ItemType File D:\project\hakios\usb-console.stop
# Ctrl+C in a console window also stops it and closes the log cleanly.
#
# NOTE: the parameter is $PortName and the port object is $sp on purpose.  PowerShell variable names are
# case-insensitive, so a parameter $Port and an object $port are the same variable and silently overwrite each other.
#
# -FromOpen: wait for the port without a limit, and count -Seconds from the moment it is first opened (so a run can
# be started before the phone is flashed and still capture the boot, instead of spending its 40 s on an absent port).
param(
    [string]$PortName = 'COM6',
    [string]$Out = 'D:\project\hakios\usb-console-live.txt',
    [int]$Seconds = 0,
    [switch]$FromOpen
)
$ErrorActionPreference = 'Continue'
$stopFile = 'D:\project\hakios\usb-console.stop'
if (Test-Path $stopFile) { Remove-Item $stopFile -Force }

$sw = New-Object System.IO.StreamWriter($Out, $false, [System.Text.Encoding]::UTF8)
$sw.AutoFlush = $true
$clock = [System.Diagnostics.Stopwatch]::StartNew()
$openedAt = $null
$sp = $null
try {
    while ($true) {
        if (Test-Path $stopFile) {
            $sw.WriteLine("`n=== stopped by $stopFile at $([math]::Round($clock.Elapsed.TotalSeconds,1))s ===")
            break
        }
        $sinceOpen = if ($null -ne $openedAt) { $clock.Elapsed.TotalSeconds - $openedAt } else { -1 }
        if ($Seconds -gt 0 -and ((-not $FromOpen -and $clock.Elapsed.TotalSeconds -ge $Seconds) -or
                                   ($FromOpen -and $sinceOpen -ge $Seconds))) {
            $sw.WriteLine("`n=== stopped after $Seconds s ===")
            break
        }
        if ($null -eq $sp) {
            if ([System.IO.Ports.SerialPort]::GetPortNames() -contains $PortName) {
                try {
                    $sp = New-Object System.IO.Ports.SerialPort
                    $sp.PortName = $PortName
                    $sp.BaudRate = 115200
                    $sp.Parity = [System.IO.Ports.Parity]::None
                    $sp.DataBits = 8
                    $sp.StopBits = [System.IO.Ports.StopBits]::One
                    $sp.ReadTimeout = 200
                    $sp.Open()
                    if ($null -eq $openedAt) { $openedAt = $clock.Elapsed.TotalSeconds }
                    $sw.WriteLine("`n=== $PortName opened at $([math]::Round($clock.Elapsed.TotalSeconds,1))s ===")
                } catch { $sp = $null }
            }
            if ($null -eq $sp) { Start-Sleep -Milliseconds 100; continue }
        }
        try {
            $chunk = $sp.ReadExisting()
            if ($chunk.Length -gt 0) { $sw.Write($chunk) }
        } catch {
            try { $sp.Close() } catch { }
            $sp = $null
            $sw.WriteLine("`n=== $PortName lost at $([math]::Round($clock.Elapsed.TotalSeconds,1))s ===")
        }
        Start-Sleep -Milliseconds 20
    }
} finally {
    if ($sp) { try { $sp.Close() } catch { } }
    try { $sw.Flush(); $sw.Close() } catch { }
}
"recorded to $Out"
