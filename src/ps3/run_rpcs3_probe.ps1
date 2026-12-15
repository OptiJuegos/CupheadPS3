param(
    [Parameter(Mandatory=$true)][string]$Guest,
    [Parameter(Mandatory=$true)][string]$ResultName,
    [string]$Rpcs3 = 'D:\Programas\rpcs3-v0.0.43-20641-c05ef180_win64_msvc',
    [string]$Config = 'E:\PS2 PORTS\CUPHEAD PS3\work\rpcs3-cuphead-vulkan.yml',
    [string]$ResultDir = 'E:\PS2 PORTS\CUPHEAD PS3\work\ps3-probe',
    [int]$MaxSeconds = 600,
    [string]$StopFile = ''   # a file the guest writes once the run has what it is for (frame.ppm)
)

# Standalone RPCS3 without its window: the libretro core pauses the emulator when RetroArch's frames stall
# (cellGcmInit, the first shaders) and can stay paused, so the RSX runs are checked here.
$ErrorActionPreference = 'Stop'
$cupExe = Join-Path $Rpcs3 'rpcs3.exe'
$cupTty = Join-Path $Rpcs3 'log\TTY.log'
$cupLog = Join-Path $Rpcs3 'log\RPCS3.log'
if (Get-Process -Name rpcs3 -ErrorAction SilentlyContinue | Where-Object { $_.Path -eq $cupExe }) { throw 'RPCS3 is already running' }
$cupGuest = (Resolve-Path -LiteralPath $Guest).Path
# The last run's TTY would end this one at once: RPCS3 empties it only when the guest starts.
if (Test-Path -LiteralPath $cupTty) { Remove-Item -LiteralPath $cupTty }
$cupProcess = Start-Process -FilePath $cupExe -WorkingDirectory $Rpcs3 -PassThru `
    -ArgumentList @('--no-gui', '--config', ('"' + $Config + '"'), ('"' + $cupGuest + '"'))
# RPCS3 keeps TTY.log open for writing: read it with shared access.
function Test-CupTtyEnd([string]$Path) {
    if (-not (Test-Path -LiteralPath $Path)) { return $false }
    try { $stream = [IO.File]::Open($Path, 'Open', 'Read', 'ReadWrite') } catch [IO.IOException] { return $false }   # held exclusively
    try { $text = (New-Object IO.StreamReader($stream)).ReadToEnd() } finally { $stream.Dispose() }
    return $text -match '(?m)^\[host\] exit|frames drawn|Abort called|TRAP:'
}
$cupStopAt = [DateTime]::UtcNow.AddSeconds($MaxSeconds)
while (-not $cupProcess.HasExited -and [DateTime]::UtcNow -lt $cupStopAt) {
    if ((Test-CupTtyEnd $cupTty) -or ($StopFile -and (Test-Path -LiteralPath $StopFile))) { break }
    Start-Sleep -Seconds 2
}
Start-Sleep -Seconds 2
if (-not $cupProcess.HasExited) { [void]$cupProcess.CloseMainWindow(); [void]$cupProcess.WaitForExit(10000) }
if (-not $cupProcess.HasExited) { $cupProcess.Kill(); $cupProcess.WaitForExit() }
foreach ($cupPair in @(@($cupTty, "$ResultName-tty.log"), @($cupLog, "$ResultName-rpcs3.log"))) {
    if (Test-Path -LiteralPath $cupPair[0]) { Copy-Item -LiteralPath $cupPair[0] -Destination (Join-Path $ResultDir $cupPair[1]) -Force }
}
$cupResult = Join-Path $ResultDir "$ResultName-tty.log"
if (Test-Path -LiteralPath $cupResult) { Get-Content -LiteralPath $cupResult -Tail 12 }
if ((Test-Path -LiteralPath $cupResult) -and (Select-String -LiteralPath $cupResult -Pattern '^\[host\] exit 0|frames drawn' -Quiet)) { exit 0 }
exit 1



