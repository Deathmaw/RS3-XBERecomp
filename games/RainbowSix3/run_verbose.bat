@echo off
rem Starts the built game with info and warning lines in the log too (files not found, kernel calls the runtime
rem doesn't handle, ...). Slower and a much longer run_log.txt: use it to find why something fails.
set "XBE_LOG=info"
call "%~dp0run_game.bat"
