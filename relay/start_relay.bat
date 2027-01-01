@echo off
rem Double-click to start the relay for the Satisfactory CYD display.
rem Leave this window open while you play. Close it to stop the relay.
cd /d "%~dp0"
where py >nul 2>nul
if %errorlevel%==0 (
    py -3 frm_relay.py %*
) else (
    python frm_relay.py %*
)
pause
