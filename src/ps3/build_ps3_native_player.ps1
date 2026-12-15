param(
    [Parameter(Mandatory=$true)][string]$Compiler,
    [Parameter(Mandatory=$true)][string]$IlDirectory,
    [ValidateSet('0','1','2','3','s','z')][string]$Optimization = '0',
    [ValidateRange(1,32)][int]$Jobs = 2,
    [string]$ReflectionRootFile,
    # Generational collector: heap write barriers; link with a runtime built with -DCSRT_GC_NURSERY_DEFAULT.
    [switch]$GcNursery
)

$ErrorActionPreference = 'Stop'
$root = (Resolve-Path (Join-Path $PSScriptRoot '../..')).Path
$compilerPath = (Resolve-Path -LiteralPath $Compiler).Path
$il = (Resolve-Path -LiteralPath $IlDirectory).Path
$player = Join-Path $il 'Cuphead360.Player.dll'
$deps = Join-Path $il 'Cuphead360.Player.deps.json'
foreach ($required in @($player, $deps, (Join-Path $il 'Assembly-CSharp.dll'))) {
    if (-not (Test-Path -LiteralPath $required -PathType Leaf)) { throw "Missing managed build input: $required" }
}

# The original NativeAOT/WASM project roots all patched references. A static
# reference walk alone misses assemblies accessed through Assembly.Load(name).
# Keep every staged app-local IL assembly in the closed world, not just the
# ones named in IL tokens. This does not imply all reflection targets are rooted.
$references = @(Get-ChildItem -LiteralPath $il -File -Filter '*.dll' | Where-Object Name -ne 'Cuphead360.Player.dll' | Sort-Object Name)
$refArgs = @(foreach ($reference in $references) { '-r'; $reference.FullName })
$output = (New-Item -ItemType Directory -Path (Join-Path $root "work/ps3-native-boot/player-$([Guid]::NewGuid())") -Force).FullName
$dotnet = (Get-Command dotnet -ErrorAction Stop).Source
$env:DOTNET_ROOT = Split-Path $dotnet
$env:CSHARPC_LIBLLVM = (Resolve-Path (Join-Path $root 'tools/llvm-18.1.8/bin/LLVM-C.dll')).Path
$env:CSHARPC_PS3_PYTHON = (Get-Command python -ErrorAction Stop).Source
$env:PS3DK = $env:PS3SDK = $env:PS3DEV = (Resolve-Path (Join-Path $root 'tools/ps3-sdk-v0.34.0-windows-x86_64')).Path
$env:CSHARPC_OPT_UNITS = '1'
$env:CSHARPC_CODEGEN_UNITS = '1'
$env:XDG_CACHE_HOME = Join-Path $output 'cache'
$inputs = @($compilerPath, $player, $deps) + @($references | ForEach-Object FullName)
$rootArgs = @()
if ($ReflectionRootFile) {
    $manifest = (Resolve-Path -LiteralPath $ReflectionRootFile).Path
    $inputs += $manifest
    $rootArgs = @('--reflection-root-file', $manifest)
}
$compilerDir = Split-Path $compilerPath
foreach ($name in @('Csharpc.CoreLib.dll', 'CsharpcUpstream.dll', 'CsharpcUpstream.map')) {
    $inputs += @(Get-ChildItem -LiteralPath $compilerDir -Recurse -File -Filter $name | ForEach-Object FullName)
}
$inputs | ForEach-Object { Get-FileHash -LiteralPath $_ -Algorithm SHA256 } | Export-Csv -NoTypeInformation (Join-Path $output 'inputs.csv')
$obj = Join-Path $output 'player.o'
$compilerArgs = @($compilerPath, '--corelib', 'il', "-O$Optimization", "-j$Jobs", '--hardening', 'none', '--target', 'powerpc64-ps3-elf', '--directpinvoke', 'ch360', '--emit', 'obj', '--verbose', '-o', $obj) + $refArgs + $rootArgs + @($player)
if ($GcNursery) { $compilerArgs += '--gc-nursery' }
$compilerArgs | ConvertTo-Json | Set-Content -Encoding UTF8 (Join-Path $output 'compiler-args.json')
Write-Output "Output: $output"
Write-Output "Explicit app-local IL references: $($references.Count)"
# Windows PowerShell treats native stderr as ErrorRecord even for informational
# messages; use the native process exit code to determine compilation success.
$oldPreference = $ErrorActionPreference
try {
    $ErrorActionPreference = 'Continue'
    & $dotnet @compilerArgs 2>&1 | Tee-Object -FilePath (Join-Path $output 'compile.log')
    $code = $LASTEXITCODE
} finally { $ErrorActionPreference = $oldPreference }
if ($code -ne 0) { throw "csharpc failed ($code); see $output/compile.log" }
if (-not (Test-Path -LiteralPath $obj -PathType Leaf)) { throw 'Compiler did not produce an object' }
Get-FileHash -LiteralPath $obj -Algorithm SHA256 | Format-List
Write-Output $obj
