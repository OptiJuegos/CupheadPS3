@echo off
rem Builds the PS3 ELF and packs it as an installable PKG for real hardware (HEN/CFW).
rem
rem   build.bat          compile, link, work\pkg\Cuphead-PS3-full.pkg with GameData inside
rem   build.bat lite     work\pkg\Cuphead-PS3-lite.pkg, the EBOOT only (GameData goes over FTP to
rem                      /dev_hdd0/game/CUPH00001/USRDIR/GameData, with
rem                      work\pkg\packs instead of its ctex and audio folders)
rem
rem Needs Python 3 on PATH with the cryptography package (pip install cryptography). Everything else is in the repository: tools\ (PS3 SDK), src\, and
rem work\managed\c (the translated player), work\ps3-probe\ps3-test64\GameData (converted data).
setlocal
set "ROOT=%~dp0"
set "GAMEDATA=%ROOT%work\ps3-probe\ps3-test64\GameData"

echo == Compiling
python "%ROOT%src\ps3\build_ps3_probe.py" --jobs %NUMBER_OF_PROCESSORS%
if errorlevel 1 exit /b 1

rem The player's data segments belong to its translation: GameData takes the copy w2c2's stage wrote with it.
copy /y "%ROOT%work\managed\c\PLAYER.DAT" "%GAMEDATA%\PLAYER.DAT" >nul
if errorlevel 1 exit /b 1
rem Each scene's sprite pages in first-draw order and the warm-start levels: the host reads them ahead (a first
rem draw without them read its page in the frame, 50-70 ms).
xcopy /y /q /i "%ROOT%src\cuphead360\console\learned\*.txt" "%GAMEDATA%\learned\" >nul
if errorlevel 1 exit /b 1
copy /y "%ROOT%src\cuphead360\console\readahead.txt" "%GAMEDATA%\readahead.txt" >nul
if errorlevel 1 exit /b 1

echo == Linking
powershell -NoProfile -ExecutionPolicy Bypass -File "%ROOT%src\ps3\link_ps3_probe.ps1" -Variant pkg
if errorlevel 1 exit /b 1

call "%ROOT%pack.bat" %1
if errorlevel 1 exit /b 1
endlocal
