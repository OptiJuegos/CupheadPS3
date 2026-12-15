@echo off
rem Builds the native (csharpc) PS3 player and packs it as an installable PKG for real hardware (HEN/CFW).
rem
rem   build_native.bat        compile, link, work\pkg-native\Cuphead-PS3-full.pkg with GameData inside
rem   build_native.bat lite   work\pkg-native\Cuphead-PS3-lite.pkg, the EBOOT only (GameData goes over FTP to
rem                           /dev_hdd0/game/CUPH00001/USRDIR/GameData)
rem
rem The inputs below are the ones of the last verified boss tour (player-b1c17647, runtime-floor25).
rem Change them here when a newer compiler, IL, roots or runtime is the good one.
setlocal
set "ROOT=%~dp0"
set "NATIVE_COMPILER=%ROOT%work\csharpc-probe\compiler-gen\csharpc.dll"
set "NATIVE_IL=%ROOT%work\cuphead-managed\integral12-recent\ps3-il-final"
set "NATIVE_ROOTS=%ROOT%work\ps3-reflection-sharing\bosses-20261212\roots-bosses-trim.tsv"
set "NATIVE_RUNTIME=%ROOT%work\ps3-reflection-sharing\bosses-20261212\runtime-floor25"
set "NATIVE_OPT=z"
set "GAMEDATA=%ROOT%work\ps3-probe\ps3-test64\GameData"
set "OUTDIR=%ROOT%work\pkg-native"
set "DATA_SWITCH=-WithData"
if /i "%~1"=="lite" set "DATA_SWITCH="
set "SCRIPTS=%ROOT%src\ps3"

rem Each script prints its result path last: the compile gives player.o, the link gives the ELF then the map.
powershell -NoProfile -ExecutionPolicy Bypass -Command ^
  "$ErrorActionPreference = 'Stop';" ^
  "Write-Host '== Compiling';" ^
  "& (Join-Path $env:SCRIPTS 'build_ps3_native_player.ps1') -Compiler $env:NATIVE_COMPILER -IlDirectory $env:NATIVE_IL -ReflectionRootFile $env:NATIVE_ROOTS -Optimization $env:NATIVE_OPT | Tee-Object -Variable compiled | Out-Host;" ^
  "Write-Host '== Linking';" ^
  "& (Join-Path $env:SCRIPTS 'link_ps3_native.ps1') -PlayerObject $compiled[-1] -RuntimeObjects $env:NATIVE_RUNTIME -PlayerObjectAlreadyCompact | Tee-Object -Variable linked | Out-Host;" ^
  "Write-Host '== Packing';" ^
  "$pack = @{ Elf = $linked[-2]; GameData = $env:GAMEDATA; OutDir = $env:OUTDIR; WithData = [bool]$env:DATA_SWITCH };" ^
  "& (Join-Path $env:SCRIPTS 'make_pkg_ps3.ps1') @pack; if ($LASTEXITCODE) { exit $LASTEXITCODE }"
if errorlevel 1 exit /b 1
endlocal
