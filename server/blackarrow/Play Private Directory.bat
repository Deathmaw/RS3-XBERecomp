@echo off
setlocal
cd /d "%~dp0"
set "RS3_LIVE_SERVER="
set /p "RS3_LIVE_SERVER=Private directory IPv4 address (Enter to cancel): "
if not defined RS3_LIVE_SERVER exit /b 0
if exist "BlackArrow\BlackArrow.exe" (
    start "" /d "%~dp0BlackArrow" "%~dp0BlackArrow\BlackArrow.exe"
) else (
    echo Extract this patch beside RS3Launcher.exe first.
    pause
)
