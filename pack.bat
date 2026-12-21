@echo off
rem Packs an already linked ELF as an installable PKG for real hardware (HEN/CFW), without compiling or linking.
rem
rem   pack.bat                  work\pkg\Cuphead-PS3-full.pkg from build.bat's last ELF, GameData inside
rem   pack.bat lite             work\pkg\Cuphead-PS3-lite.pkg, the EBOOT only (GameData goes over FTP to
rem                             /dev_hdd0/game/CUPH00001/USRDIR/GameData, with
rem                             work\pkg\packs instead of its ctex and audio folders)
rem   pack.bat update           work\pkg\Cuphead-PS3-update.pkg, the EBOOT and the packs, over an installed 1.0
rem   pack.bat full ELF         the same from another ELF (full, lite or update), such as a native link's cuphead-ppu.elf
rem
rem Needs Python 3 on PATH with the cryptography package (pip install cryptography).
setlocal
set "ROOT=%~dp0"
set "GAMEDATA=%ROOT%work\ps3-probe\ps3-test64\GameData"
set "OUTDIR=%ROOT%work\pkg"
set "ELF=%ROOT%work\ps3-probe\ps3-test64\cuphead-ps3-test64-pkg.elf"
if not "%~2"=="" set "ELF=%~f2"
set "DATA_SWITCH=-WithData"
if /i "%~1"=="lite" set "DATA_SWITCH="
if /i "%~1"=="update" set "DATA_SWITCH=-Update"

if not exist "%ELF%" (
    echo No ELF at %ELF%: run build.bat first, or pass one.
    exit /b 1
)
if not exist "%GAMEDATA%\PLAYER.DAT" (
    echo No converted game data at %GAMEDATA%.
    exit /b 1
)

echo == Packing %ELF%
powershell -NoProfile -ExecutionPolicy Bypass -File "%ROOT%src\ps3\make_pkg_ps3.ps1" -Elf "%ELF%" -GameData "%GAMEDATA%" -OutDir "%OUTDIR%" %DATA_SWITCH%
if errorlevel 1 exit /b 1
endlocal
