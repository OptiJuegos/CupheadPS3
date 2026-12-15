param(
    [Parameter(Mandatory=$true)][string]$Variant,
    # the runtime's other cores, the trace builds and the old -fno-branch-count-reg copies (build_ps3_probe.py makes those now)
    [string[]]$Exclude = @('srt_core.o', 'srt_core_abi.o', 'srt_core_trace.o', 'srt_wasi_trace.o', 'ch360_imports_trace.o',
                           'ps3_headless_trace.o', 'ctr_safe_m6_player.s0000000023.o', 'ctr_safe_m6_player.s0000000030.o',
                           'ctr_safe_m6_player.s0000000052.o'),
    # the process heap's large blocks by caller (ps3_heap_census.c): malloc and its kin wrapped by the linker
    [switch]$HeapCensus
)

$ErrorActionPreference = 'Stop'
$cupRepo = (Resolve-Path -LiteralPath (Join-Path $PSScriptRoot '../..')).Path
$env:PS3DK = (Resolve-Path -LiteralPath (Join-Path $cupRepo 'tools/ps3-sdk-v0.34.0-windows-x86_64')).Path
$cupPpu = Join-Path $env:PS3DK 'ppu/bin'
$cupTools = Join-Path $env:PS3DK 'bin'
$cupObjDir = Join-Path $cupRepo 'work/ps3-headless'
$cupInputs = @(Get-ChildItem -LiteralPath $cupObjDir -Filter '*.o' -Name | Where-Object { $_ -notin $Exclude } | ForEach-Object { Join-Path $cupObjDir $_ })
$cupRawElf = Join-Path $cupObjDir "test64-$Variant.elf"
$cupProbeDir = Join-Path $cupRepo 'work/ps3-probe/ps3-test64'
$cupCandidate = Join-Path $cupProbeDir "cuphead-ps3-test64-$Variant.elf"
$cupLinkFlags = @('-Wl,--no-multi-toc')
# -u: the census reaches the C library's functions through weak references, which take nothing from an archive
if ($HeapCensus) { $cupLinkFlags += '-Wl,--wrap=malloc,--wrap=calloc,--wrap=realloc,--wrap=free,-u,malloc,-u,calloc,-u,realloc,-u,free' }
& (Join-Path $cupPpu 'powerpc64-ps3-elf-gcc.exe') @cupInputs @cupLinkFlags -lgcm_cmd -lgcm_sys -lsysutil -lio -laudio_stub -lpthread -lm -o $cupRawElf
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
& (Join-Path $cupPpu 'powerpc64-ps3-elf-strip.exe') $cupRawElf -o $cupCandidate
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
& (Join-Path $cupTools 'sprxlinker.exe') $cupCandidate
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
$cupAbiLog = Join-Path $cupObjDir "abi-$Variant.log"
& (Join-Path $cupTools 'abi-verify.exe') check $cupCandidate *> $cupAbiLog
$cupAbiStatus = $LASTEXITCODE
if ($cupAbiStatus -ne 0) { Select-String -LiteralPath $cupAbiLog -Pattern '^\s*FAIL'; exit $cupAbiStatus }
'ABI checks passed: ' + (Select-String -LiteralPath $cupAbiLog -Pattern '^\s*PASS').Count
exit 0
