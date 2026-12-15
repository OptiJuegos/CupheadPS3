param(
    # the linked, stripped ELF (link_ps3_probe.ps1's output)
    [Parameter(Mandatory=$true)][string]$Elf,
    # the converted game data (GameData: PLAYER.DAT, objects, ctex, audio, fonts)
    [Parameter(Mandatory=$true)][string]$GameData,
    # folder for the stage folders and the packages
    [Parameter(Mandatory=$true)][string]$OutDir,
    # GameData inside the package; otherwise it goes over FTP
    [switch]$WithData
)

$ErrorActionPreference = 'Stop'
$titleId = 'CUPH00001'
$contentId = "UP0001-$($titleId)_00-0000000000000000"
$sdkBin = Join-Path $PSScriptRoot '../../tools/ps3-sdk-v0.34.0-windows-x86_64/bin'
$variant = if ($WithData) { 'full' } else { 'lite' }
$stage = Join-Path $OutDir "stage-$variant"
$usrDir = Join-Path $stage 'USRDIR'
$pkg = Join-Path $OutDir "Cuphead-PS3-$variant.pkg"

New-Item -ItemType Directory -Force -Path (Join-Path $usrDir 'save') | Out-Null

& (Join-Path $sdkBin 'sfo.exe') -f --title 'Cuphead' --appid $titleId (Join-Path $sdkBin 'sfo.xml') (Join-Path $stage 'PARAM.SFO')
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
Copy-Item -LiteralPath (Join-Path $sdkBin 'ICON0.PNG') -Destination $stage -Force

# NPDRM ties the SELF to its file name: it is written as EBOOT.BIN directly
& (Join-Path $sdkBin 'make_self_npdrm.exe') $Elf (Join-Path $usrDir 'EBOOT.BIN') $contentId
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

# the GC and engine cache settings measured on the retail memory budget (env.txt), and a frame limit
# the game never reaches (the host's default stops after 1200 frames)
Set-Content -LiteralPath (Join-Path $usrDir 'env.txt') -Encoding ascii -Value @(
    'DOTNET_GCSegmentSize=400000', 'CH360_BLOCK_BUDGET_MB=2', 'CH360_TREE_BUDGET_MB=2')
Set-Content -LiteralPath (Join-Path $usrDir 'args.txt') -Encoding ascii -NoNewline -Value `
    '--frames 2000000000 -- run --console 1 --data /GameData --save /save'

if ($WithData) {
    # /MIR copies only what changed since the last package
    robocopy $GameData (Join-Path $usrDir 'GameData') /MIR /NFL /NDL /NJH /NP | Out-Host
    if ($LASTEXITCODE -ge 8) { exit $LASTEXITCODE }
}

# make_pkg.py, not the SDK's pkg.exe: that one stops writing past 2 GB
python (Join-Path $PSScriptRoot 'make_pkg.py') $contentId $stage $pkg
exit $LASTEXITCODE
