param(
    [Parameter(Mandatory=$true)][string]$Guest,
    [Parameter(Mandatory=$true)][string]$ResultName,
    [int]$MaxSeconds = 55
)

$ErrorActionPreference = 'Stop'
$cupRetro = (Resolve-Path -LiteralPath (Join-Path $PSScriptRoot 'retroarch-test/RetroArch-Win64/retroarch.exe')).Path
$cupProfile = (Resolve-Path -LiteralPath (Join-Path $PSScriptRoot 'retroarch-profile')).Path
$cupGuest = (Resolve-Path -LiteralPath $Guest).Path
$cupCore = Join-Path $cupProfile 'core/rpcs3_libretro.dll'
$cupConfig = Join-Path $cupProfile 'retroarch-probe.cfg'
$cupLog = Join-Path $cupProfile "$ResultName-frontend.log"
$cupNativeLog = Join-Path $cupProfile 'system/rpcs3/rpcs3_detailed.log'
$cupTtyPath = Join-Path $cupProfile 'system/rpcs3/log/TTY.log'
$cupResultPath = Join-Path $cupProfile "$ResultName-tty.log"
if (Get-Process -Name retroarch -ErrorAction SilentlyContinue | Where-Object { $_.Path -eq $cupRetro }) {
    throw 'A test emulator is already running'
}
if (Test-Path -LiteralPath $cupTtyPath) { Clear-Content -LiteralPath $cupTtyPath }
$cupLaunchArgs = @('--config',('"' + $cupConfig + '"'),'--verbose','--log-file',('"' + $cupLog + '"'),'-L',('"' + $cupCore + '"'),('"' + $cupGuest + '"'))
$cupEmuProcess = Start-Process -WindowStyle Hidden -FilePath $cupRetro -WorkingDirectory $cupProfile -ArgumentList $cupLaunchArgs -PassThru -RedirectStandardOutput (Join-Path $cupProfile "$ResultName-stdout.txt") -RedirectStandardError (Join-Path $cupProfile "$ResultName-stderr.txt")
$cupStopAt = [DateTime]::UtcNow.AddSeconds($MaxSeconds)
while (-not $cupEmuProcess.HasExited -and [DateTime]::UtcNow -lt $cupStopAt) {
    if ((Test-Path -LiteralPath $cupTtyPath) -and (Select-String -LiteralPath $cupTtyPath -Pattern '^\[host\] exit|Abort called|TRAP:|startup failure' -Quiet)) { break }
    Start-Sleep -Milliseconds 750
}
# A closed window lets RetroArch unload the core, which writes out the emulator's whole log; a kill loses its tail.
if (-not $cupEmuProcess.HasExited) { [void]$cupEmuProcess.CloseMainWindow(); [void]$cupEmuProcess.WaitForExit(15000) }
if (-not $cupEmuProcess.HasExited) { $cupEmuProcess.Kill(); $cupEmuProcess.WaitForExit() }
if (Test-Path -LiteralPath $cupTtyPath) {
    Copy-Item -LiteralPath $cupTtyPath -Destination $cupResultPath -Force
    Get-Content -LiteralPath $cupResultPath -Tail 16
}
if (Test-Path -LiteralPath $cupNativeLog) {
    Copy-Item -LiteralPath $cupNativeLog -Destination (Join-Path $cupProfile "$ResultName-ps3.log") -Force
    Select-String -LiteralPath $cupNativeLog -Pattern 'fatal|access violation|stopping emulation|PPU segmentation|verification failed|sys_process_exit' | Select-Object -Last 10 | ForEach-Object Line
}
if ((Test-Path -LiteralPath $cupResultPath) -and (Select-String -LiteralPath $cupResultPath -SimpleMatch 'T64 ok: 148 checks, 0 wrong' -Quiet) -and (Select-String -LiteralPath $cupResultPath -SimpleMatch 'T64 done' -Quiet)) { exit 0 }
exit 1
