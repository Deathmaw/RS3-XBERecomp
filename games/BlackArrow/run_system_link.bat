@echo off
setlocal
set "DIR=%~dp0out\build\release"
if not exist "%DIR%\BlackArrow.exe" goto missing
if not exist "%DIR%\BlackArrow.dll" goto missing
start "" /d "%DIR%" "%DIR%\BlackArrow.exe" --instance 1
start "" /d "%DIR%" "%DIR%\BlackArrow.exe" --instance 2
exit /b 0
:missing
echo Build Black Arrow first using build.bat.
exit /b 1
