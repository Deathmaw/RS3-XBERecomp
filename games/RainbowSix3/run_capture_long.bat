@echo off
rem Frame capture as run_capture.bat, but F3 saves the next 300 frames (about 5 s): for a moment too quick to press
rem F3 on (the Abort screen: press F3 on the confirm box, then click OK)
set "XBE_CAPTURE_DIR=capture"
set "XBE_CAPTURE_FRAMES=300"
call "%~dp0run_game.bat"
