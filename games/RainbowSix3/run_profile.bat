@echo off
rem Starts the built game with the per second performance log (XBE_PERF, "perf:" lines) and the sampling profiler
rem (XBE_PROFILE, "profile:" lines: the busiest threads' hot functions every 10 s) on, in run_log.txt
set XBE_PERF=1
set XBE_PROFILE=10
cd /d "%~dp0out\build\release"
echo RUN_STARTED %date% %time% > "%~dp0run_log.txt"
"%~dp0out\build\release\RainbowSix3.exe" >> "%~dp0run_log.txt" 2>&1
echo RUN_EXIT %errorlevel% %date% %time% >> "%~dp0run_log.txt"
