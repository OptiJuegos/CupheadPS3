@echo off
rem Builds the 360convert folder (out\release\360convert, and out\release\360convert.zip of it): the official, signed
rem Python from python.org running the converter's sources, and the installed .NET runtime running its FMOD bank
rem library (converter\build_360convert.py says what goes in it). Ship that folder whole; players run its
rem 360convert.cmd.
rem Run from anywhere: cmd /c converter\build_360convert.cmd
rem
rem The PyInstaller 360convert.exe was a new, unsigned program, the kind antivirus engines and browsers flag (isaac360's
rem builds of it were, whatever their bootloader). The folder holds no program of ours.
rem Needs the 64-bit Python 3.13 from python.org (py -3.13) and the .NET 10 SDK.
setlocal
cd /d "%~dp0.."
py -3.13 converter\build_360convert.py %* || exit /b 1
