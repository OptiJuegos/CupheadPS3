param(
    # the linked, stripped ELF (link_ps3_probe.ps1's output)
    [Parameter(Mandatory=$true)][string]$Elf,
    # the converted game data (GameData: PLAYER.DAT, objects, ctex, audio, fonts)
    [Parameter(Mandatory=$true)][string]$GameData,
    # folder for the stage folders and the packages
    [Parameter(Mandatory=$true)][string]$OutDir,
    # GameData inside the package; otherwise it goes over FTP
    [switch]$WithData,
    # the packs only, over an installed game: everything its loose textures and clips are replaced by
    [switch]$Update,
    # a diagnostic log for each run: USRDIR/<Log>-001.log, -002.log...
    [string]$Log
)

$ErrorActionPreference = 'Stop'
$titleId = 'CUPH00001'
$version = '01.12'   # what the XMB shows as the game's version
$contentId = "UP0001-$($titleId)_00-0000000000000000"
$sdkBin = Join-Path $PSScriptRoot '../../tools/ps3-sdk-v0.34.0-windows-x86_64/bin'
$variant = if ($WithData) { 'full' } elseif ($Update) { 'update' } else { 'lite' }
$stage = Join-Path $OutDir "stage-$variant"
$usrDir = Join-Path $stage 'USRDIR'
$pkg = Join-Path $OutDir "Cuphead-PS3-$variant.pkg"

New-Item -ItemType Directory -Force -Path (Join-Path $usrDir 'save') | Out-Null

& (Join-Path $sdkBin 'sfo.exe') -f --title 'Cuphead OptiProjects V1.1' --appid $titleId (Join-Path $sdkBin 'sfo.xml') (Join-Path $stage 'PARAM.SFO')
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
foreach ($key in 'APP_VER', 'VERSION') {
    & (Join-Path $sdkBin 'sfo.exe') set --out (Join-Path $stage 'PARAM.SFO') (Join-Path $stage 'PARAM.SFO') "$key=$version"
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
}
Copy-Item -LiteralPath (Join-Path $PSScriptRoot 'ICON0.PNG') -Destination $stage -Force
Copy-Item -LiteralPath (Join-Path $PSScriptRoot 'intro-textures.txt') -Destination $usrDir -Force
python -B (Join-Path $PSScriptRoot 'make_preload_profiles.py') $GameData $usrDir | Set-Content -LiteralPath (Join-Path $OutDir 'preload-coverage.txt') -Encoding ascii
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

$packs = Join-Path $OutDir 'packs'
python -B (Join-Path $PSScriptRoot 'make_packs.py') $GameData $packs | Out-Host
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

# NPDRM ties the SELF to its file name: it is written as EBOOT.BIN directly
& (Join-Path $sdkBin 'make_self_npdrm.exe') $Elf (Join-Path $usrDir 'EBOOT.BIN') $contentId
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

# the GC and engine cache settings measured on the retail memory budget (env.txt), and a frame limit
# the game never reaches (the host's default stops after 1200 frames)
Set-Content -LiteralPath (Join-Path $usrDir 'env.txt') -Encoding ascii -Value @(
    'DOTNET_GCSegmentSize=400000', 'CH360_BLOCK_BUDGET_MB=2', 'CH360_TREE_BUDGET_MB=2')
$logArgs = if ($Log) { "--log $Log " } else { '' }
Set-Content -LiteralPath (Join-Path $usrDir 'args.txt') -Encoding ascii -NoNewline -Value `
    "--frames 2000000000 $logArgs-- run --console 1 --data /GameData --save /save"

$stageData = Join-Path $usrDir 'GameData'
if ($WithData) {
    # /MIR copies only what changed since the last package; the textures and clips go in their packs
    foreach ($loose in 'ctex', 'audio') {
        $old = Join-Path $stageData $loose
        if (Test-Path -LiteralPath $old) { Remove-Item -LiteralPath $old -Recurse -Force }
    }
    robocopy $GameData $stageData /MIR /XD ctex audio /XF '*.PAK' AUDIOINFO.BIN /NFL /NDL /NJH /NP | Out-Host
    if ($LASTEXITCODE -ge 8) { exit $LASTEXITCODE }
}
if ($Update) {
    robocopy $GameData $stageData PLAYER.DAT readahead.txt /NFL /NDL /NJH /NP | Out-Host
    if ($LASTEXITCODE -ge 8) { exit $LASTEXITCODE }
}
if ($WithData -or $Update) {
    robocopy $packs $stageData '*.PAK' AUDIOINFO.BIN /NFL /NDL /NJH /NP | Out-Host
    if ($LASTEXITCODE -ge 8) { exit $LASTEXITCODE }
}

# make_pkg.py, not the SDK's pkg.exe: that one stops writing past 2 GB
python (Join-Path $PSScriptRoot 'make_pkg.py') $contentId $stage $pkg
exit $LASTEXITCODE
