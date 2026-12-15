param(
    [Parameter(Mandatory=$true)][string]$Guest,
    [Parameter(Mandatory=$true)][string]$GameData,
    [ValidateRange(1,100000)][int]$Frames = 60,
    [ValidateRange(1,3600)][int]$MaxSeconds = 120,
    [string]$Config = '',
    [string]$ReferenceRoot = '',
    [switch]$Test64,
    [switch]$SeedReferenceSave,
    # PPU LLVM recompiler, for timings. The first run of an ELF compiles for many minutes.
    [switch]$Llvm,
    [ValidatePattern('^[a-zA-Z0-9_.-]*$')][string]$Bot = '',
    [ValidatePattern('^[a-zA-Z0-9_.-]*$')][string]$InputReplay = '',
    [string]$Rpcs3 = 'D:\Programas\rpcs3-v0.0.43-20641-c05ef180_win64_msvc'
)

$ErrorActionPreference = 'Stop'
if ($Bot -and $InputReplay) { throw 'Choose either a bot or an input replay, not both.' }
$repo = (Resolve-Path (Join-Path $PSScriptRoot '../..')).Path
$guestPath = (Resolve-Path -LiteralPath $Guest).Path
$dataPath = (Resolve-Path -LiteralPath $GameData).Path
foreach ($folder in @('audio', 'ctex', 'fonts', 'objects')) {
    if (-not (Test-Path -LiteralPath (Join-Path $dataPath $folder) -PathType Container)) {
        throw "Incomplete GameData: $folder missing in $dataPath"
    }
}
if (Get-Process -Name rpcs3 -ErrorAction SilentlyContinue) { throw 'Close the existing RPCS3 instance before running a boot probe.' }
if (-not $Config) { $Config = Join-Path $repo 'work/rpcs3-cuphead-vulkan.yml' }
$configPath = (Resolve-Path -LiteralPath $Config).Path
$out = (New-Item -ItemType Directory -Path (Join-Path $repo "work/ps3-native-boot/$([Guid]::NewGuid())") -Force).FullName
$boot = Join-Path $out 'cuphead-ppu.elf'
Copy-Item -LiteralPath $guestPath -Destination $boot
# Only the staged assets are shared. Save files and logs are private to this run.
New-Item -ItemType Junction -Path (Join-Path $out 'GameData') -Target $dataPath | Out-Null
New-Item -ItemType Directory -Path (Join-Path $out 'save') | Out-Null
if ($ReferenceRoot) {
    $reference = (Resolve-Path -LiteralPath $ReferenceRoot).Path
    foreach ($name in @('env.txt', 'learned', 'input', 'screenshot.txt')) {
        $source = Join-Path $reference $name
        if (Test-Path -LiteralPath $source) { Copy-Item -LiteralPath $source -Destination (Join-Path $out $name) -Recurse }
    }
    if ($SeedReferenceSave) {
        $seed = Join-Path $reference 'save.before-tour'
        if (-not (Test-Path -LiteralPath $seed -PathType Container)) { throw "Missing reference save fixture: $seed" }
        Get-ChildItem -LiteralPath $seed -Force | ForEach-Object { Copy-Item -LiteralPath $_.FullName -Destination (Join-Path $out 'save') -Recurse }
    }
} elseif ($SeedReferenceSave -or $Bot -or $InputReplay) { throw 'ReferenceRoot is required for save/input fixtures.' }
# Use the original WASM virtual paths to test the native argument translation.
$argsLine = "--frames $Frames -- run --console 1 --data /GameData --save /save --seed 360"
if ($Test64) { $argsLine += ' --test64 1' }
if ($Bot) {
    if (-not (Test-Path -LiteralPath (Join-Path $out "input/$Bot") -PathType Leaf)) { throw "Missing reference bot fixture: $Bot" }
    $argsLine += " --bot /input/$Bot"
}
if ($InputReplay) {
    if (-not (Test-Path -LiteralPath (Join-Path $out "input/$InputReplay") -PathType Leaf)) { throw "Missing input replay fixture: $InputReplay" }
    $argsLine += " --input /input/$InputReplay"
}
Set-Content -LiteralPath (Join-Path $out 'args.txt') -Encoding Ascii -Value $argsLine
# Interpreter by default: avoid lengthy PPU recompilation and keep the ABI probe independent of the JIT.
$yaml = Get-Content -LiteralPath $configPath -Raw
if ($yaml -notmatch '(?m)^  PPU Decoder:') { throw 'RPCS3 configuration has no PPU Decoder field.' }
$decoder = if ($Llvm) { 'Recompiler (LLVM)' } else { 'Interpreter (static)' }
$yaml = $yaml -replace '(?m)^  PPU Decoder:.*$', "  PPU Decoder: $decoder"
$runConfig = Join-Path $out 'config.yml'
Set-Content -LiteralPath $runConfig -Encoding Ascii -Value $yaml
Write-Output "Boot artifacts: $out"
Write-Output "Guest SHA256: $((Get-FileHash -LiteralPath $boot -Algorithm SHA256).Hash)"
& (Join-Path $PSScriptRoot 'run_rpcs3_probe.ps1') -Guest $boot -ResultName 'boot' -Rpcs3 $Rpcs3 -Config $runConfig -ResultDir $out -MaxSeconds $MaxSeconds
$runnerStatus = $LASTEXITCODE
$tty = Join-Path $out 'boot-tty.log'
if (-not (Test-Path -LiteralPath $tty)) { Write-Output 'FAIL: no TTY log'; exit 1 }
$log = Get-Content -LiteralPath $tty -Raw
$exitMatch = [regex]::Match($log, '(?m)^\[host\] exit (\d+) after (\d+) frames; bad lists (\d+)')
if ($log -match '(?m)^CRASH |Unhandled exception|Abort called|TRAP:') { Write-Output 'FAIL: guest reported an exception or abort'; exit 1 }
if ($Test64) {
    # The managed test program can terminate the process before returning to the
    # native host's frame summary. Require an actual successful LV2 exit then.
    $testExit = $exitMatch.Success -and $exitMatch.Groups[1].Value -eq '0' -and $exitMatch.Groups[2].Value -eq '0'
    $emulatorLog = Join-Path $out 'boot-rpcs3.log'
    if (-not $exitMatch.Success -and (Test-Path -LiteralPath $emulatorLog)) {
        $exits = @(Select-String -LiteralPath $emulatorLog -Pattern '_sys_process_exit\(status=(\d+),' -AllMatches)
        if ($exits.Count -eq 1 -and $exits[0].Matches.Count -eq 1 -and $exits[0].Matches[0].Groups[1].Value -eq '0') {
            $testExit = $true
        }
    }
    if ($testExit -and
        $log -match 'T64 done: the test build stops here' -and $log -match '(?m)^T64 ok: [1-9]\d* checks, 0 wrong\r?$') {
        Write-Output 'PASS: Test64 completed before gameplay; inspect the individual differential checks in TTY.'
        exit 0
    }
    Write-Output "FAIL or INCONCLUSIVE: Test64 did not prove completion with zero wrong checks; inspect $tty."
    exit 1
}
if ($exitMatch.Success -and $exitMatch.Groups[1].Value -eq '0' -and
    [long]$exitMatch.Groups[2].Value -ge $Frames -and $exitMatch.Groups[3].Value -eq '0') {
    Write-Output "PASS: guest completed $($exitMatch.Groups[2].Value) host frame callbacks with zero bad lists (visual/gameplay validation separate)."
    exit 0
}
Write-Output "INCONCLUSIVE: requested frame loop not completed (runner status $runnerStatus); inspect $tty."
exit 1
