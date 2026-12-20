@echo off
setlocal
set "DIR=%~dp0"
if exist "%DIR%RainbowSix3\RainbowSix3.exe" set "DIR=%~dp0RainbowSix3\"
if not exist "%DIR%RainbowSix3.exe" set "DIR=%~dp0out\build\release\"
if not exist "%DIR%RainbowSix3.exe" (
    echo Build Rainbow Six 3 first.
    exit /b 1
)
rem Show a connected cable and both independent menu choices.
set "RS3_SYSTEM_LINK=1"
start "" /d "%DIR%." "%DIR%RainbowSix3.exe"
