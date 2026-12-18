@echo off
setlocal
set "DIR=%~dp0"
if not exist "%DIR%BlackArrow.exe" set "DIR=%~dp0out\build\release\"
if not exist "%DIR%BlackArrow.exe" (
    echo Build Black Arrow first.
    exit /b 1
)
rem Show a connected cable and both independent menu choices.
set "RS3_SYSTEM_LINK=1"
set "RS3_LIVE_PREVIEW=1"
start "" /d "%DIR%." "%DIR%BlackArrow.exe"
