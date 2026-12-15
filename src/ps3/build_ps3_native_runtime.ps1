param(
    # extra defines for the runtime, e.g. -DCSRT_ALLOC_PROFILE when profiling the GC
    [string[]]$Defines = @(),
    [ValidateRange(1,32)][int]$Jobs = $env:NUMBER_OF_PROCESSORS
)

# Compiles csharpc's runtime (src/csharpc/src/runtime) with the SDK's GCC into the objects link_ps3_native.ps1
# takes (-RuntimeObjects): the flags are csharpc's own for PS3 (Toolchain.Ps3RuntimeCFlags) plus the
# selective compaction the boss tour needs (CSRT_GC_COMPACT, ADR 0027). Objects are named <subdir>_<file>.c.o.
$ErrorActionPreference = 'Stop'
$root = (Resolve-Path (Join-Path $PSScriptRoot '../..')).Path
$sdk = Join-Path $root 'tools/ps3-sdk-v0.34.0-windows-x86_64'
$gcc = Join-Path $sdk 'ppu/bin/ppu-gcc.exe'
$sources = Join-Path $root 'src/csharpc/src/runtime'
$env:PS3DK = $env:PS3SDK = $env:PS3DEV = $sdk
$out = (New-Item -ItemType Directory -Path (Join-Path $root "work/ps3-native-runtime/$([Guid]::NewGuid())") -Force).FullName
$flags = @('-O2', '-std=gnu11', '-mlp64', '-mminimal-toc', '-fno-omit-frame-pointer', '-fno-stack-protector', '-funwind-tables',
    '-fexceptions', '-ffp-contract=off', '-DCSHARPC_TARGET_PS3=1', '-DCSRT_GC_COMPACT=1') + $Defines
$flags | ConvertTo-Json | Set-Content -Encoding UTF8 (Join-Path $out 'cflags.json')

# csharpc leaves windows-shims out of the runtime; ported .NET code (subdirectories) is built with -DNDEBUG as .NET ships it.
$files = @(Get-ChildItem -LiteralPath $sources -Recurse -File -Filter '*.c' | Where-Object { $_.Directory.Name -ne 'windows-shims' })
$compiles = foreach ($file in $files) {
    $ported = $file.DirectoryName -ne $sources
    $name = if ($ported) { "$($file.Directory.Name)_$($file.Name).o" } else { "$($file.Name).o" }
    Start-Job -ArgumentList $gcc, ($flags + @(if ($ported) { '-DNDEBUG' }) + @('-c', $file.FullName, '-o', (Join-Path $out $name))) -ScriptBlock {
        param($Gcc, $Arguments)
        $log = & $Gcc @Arguments 2>&1
        [pscustomobject]@{ Source = $Arguments[-3]; Code = $LASTEXITCODE; Log = ($log | Out-String) }
    }
    while ((Get-Job -State Running).Count -ge $Jobs) { Start-Sleep -Milliseconds 200 }
}
$results = $compiles | Wait-Job | Receive-Job
$compiles | Remove-Job
$failed = @($results | Where-Object Code -ne 0)
foreach ($result in $failed) { Write-Host "$($result.Source):`n$($result.Log)" }
if ($failed.Count -gt 0) { throw "$($failed.Count) runtime file(s) failed; objects are in $out" }
Write-Output "Runtime objects: $($files.Count)"
Write-Output $out
