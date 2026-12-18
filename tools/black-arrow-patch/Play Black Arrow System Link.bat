@echo off
setlocal
cd /d "%~dp0"
if not exist "RS3Launcher.exe" goto missing
if not exist "BlackArrow\BlackArrow.exe" goto missing
if not exist "compiler\BlackArrow.lib" goto missing
set "RS3_SYSTEM_LINK=1"
start "" /d "%~dp0BlackArrow" "%~dp0BlackArrow\BlackArrow.exe"
exit /b 0
:missing
echo Extract the patch into the original RS3Recomp-0.9 folder beside RS3Launcher.exe.
pause
exit /b 1
