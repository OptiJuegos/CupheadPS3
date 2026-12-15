param(
    [Parameter(Mandatory=$true)][string]$PlayerObject,
    [Parameter(Mandatory=$true)][string]$RuntimeObjects,
    [string]$Python = 'python',
    [switch]$PlayerObjectAlreadyCompact,
    [switch]$HeapCensus
)

$ErrorActionPreference = 'Stop'
$repo = (Resolve-Path (Join-Path $PSScriptRoot '../..')).Path
$player = (Resolve-Path -LiteralPath $PlayerObject).Path
$runtime = (Resolve-Path -LiteralPath $RuntimeObjects).Path
$sdk = Join-Path $repo 'tools/ps3-sdk-v0.34.0-windows-x86_64'
$env:PS3DK = $env:PS3SDK = $env:PS3DEV = $sdk
$ppu = Join-Path $sdk 'ppu/bin'
$rewriter = Join-Path $repo 'src/csharpc/tools/ps3-abi/rewrite.py'
$out = (New-Item -ItemType Directory -Path (Join-Path $repo "work/ps3-native-link/$([Guid]::NewGuid())") -Force).FullName

function Invoke-Tool([string]$Exe, [string[]]$Arguments) {
    & $Exe @Arguments
    if ($LASTEXITCODE -ne 0) { throw "$(Split-Path -Leaf $Exe) failed ($LASTEXITCODE). Logs and objects are in $out." }
}

Invoke-Tool $Python @('-B', (Join-Path $PSScriptRoot 'build_ps3_probe.py'), '--native-ppu')
$compact = Join-Path $out 'player-compact.o'
if ($PlayerObjectAlreadyCompact) {
    # The integrated csharpc PS3 emitter already rewrites descriptors. The final SDK
    # ABI verification remains mandatory; do not attempt a second conversion.
    Copy-Item -LiteralPath $player -Destination $compact
    @{ input = $player; mode = 'already-compact'; sha256 = (Get-FileHash -LiteralPath $player -Algorithm SHA256).Hash } |
        ConvertTo-Json | Set-Content (Join-Path $out 'player-abi-conversion.json')
} else {
    Invoke-Tool $Python @('-B', $rewriter, $player, $compact) | Set-Content (Join-Path $out 'player-abi-conversion.json')
}
$entry = Join-Path $out 'player-entry.o'
Invoke-Tool "$ppu/ppu-objcopy.exe" @('--redefine-sym', 'main=ch360_player_main', $compact, $entry)

$libc = Join-Path $sdk 'ppu/powerpc64-ps3-elf/lib/lp64/libc.a'
Push-Location $out
try {
    Invoke-Tool "$ppu/ppu-ar.exe" @('x', $libc, 'a-setjmp.o')
    Invoke-Tool $Python @('-B', $rewriter, '--sdk-setjmp', 'a-setjmp.o', 'setjmp-compact.o') |
        Set-Content 'setjmp-abi-conversion.json'
} finally { Pop-Location }

$anchor = (Get-Item -LiteralPath (Join-Path $runtime 'ps3_gc_tls.c.o')).FullName
$pinvoke = Join-Path $out 'pinvoke-compact.o'
$nativeSource = Join-Path $repo 'src/csharpc/src/runtime'
Invoke-Tool "$ppu/ppu-gcc.exe" @('-O2', '-std=c11', '-mlp64', '-mminimal-toc', '-fno-omit-frame-pointer',
    '-funwind-tables', '-fexceptions', '-DCSHARPC_TARGET_PS3=1', '-DCSHARPC_PS3_COMPACT_DESCRIPTORS=1',
    '-I', $nativeSource, '-c', (Join-Path $nativeSource 'pinvoke.c'), '-o', $pinvoke)
$objects = @($anchor) + @(Get-ChildItem -LiteralPath $runtime -Filter '*.c.o' |
        Where-Object { $_.Name -notin @('ps3_gc_tls.c.o', 'pinvoke.c.o') } | ForEach-Object FullName) + @($pinvoke)
$objects += @(Get-ChildItem -LiteralPath (Join-Path $repo 'work/ps3-native-host') -Filter '*.o' | ForEach-Object FullName)
$raw = Join-Path $out 'cuphead-ppu-raw.elf'
$guest = Join-Path $out 'cuphead-ppu.elf'
$map = Join-Path $out 'cuphead-ppu.map'
# No .eh_frame_hdr (1.2 MB of the player): libgcc finds frames through the tables crtbegin registers, and nothing
# reads the header (no PT_GNU_EH_FRAME, no dl_iterate_phdr).
$link = @('-mlp64', '-mminimal-toc', '-Wl,--no-multi-toc', '-Wl,--no-eh-frame-hdr', "-Wl,-Map,$map") + $objects + @(
    (Join-Path $out 'setjmp-compact.o'), $entry, '-lgcm_cmd', '-lgcm_sys', '-lsysutil', '-lio', '-laudio_stub',
    '-lpthread', '-llv2_stub', '-lm', '-o', $raw)
if ($HeapCensus) {
    $link += '-Wl,--wrap=malloc,--wrap=calloc,--wrap=realloc,--wrap=free,--wrap=aligned_alloc,-u,malloc,-u,calloc,-u,realloc,-u,free,-u,aligned_alloc'
}
Invoke-Tool "$ppu/ppu-gcc.exe" $link
if (Invoke-Tool "$ppu/ppu-nm.exe" @('-u', $raw)) { throw "Unexpected undefined symbols in $raw" }
Invoke-Tool "$ppu/ppu-strip.exe" @($raw, '-o', $guest)
Invoke-Tool "$sdk/bin/sprxlinker.exe" @($guest)
# sprxlinker restores the TOC only after direct calls into .sceStub.text, not through ld long-branch stubs.
Invoke-Tool $Python @('-B', (Join-Path $repo 'src/csharpc/tools/ps3-abi/stub_toc.py'), $guest) | Set-Content (Join-Path $out 'stub-toc.json')
Invoke-Tool "$sdk/bin/abi-verify.exe" @('check', $guest) | Set-Content (Join-Path $out 'abi-verify.log')
Write-Output $guest
Write-Output $map
