@echo off
rem Diagnostics: starts the built game drawing on the game's own thread (no render thread), with frame capture on
set "XBE_SYNC_RENDER=1"
set "XBE_CAPTURE_DIR=capture"
call "%~dp0run_game.bat"
