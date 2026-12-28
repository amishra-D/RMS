@echo off
setlocal
cd /d "%~dp0.."

set "EXE=core\LiveTrades\tests\sql_poller_test.exe"
set "ENV_FILE=C:\RMS\.env"

if not exist "%EXE%" (
  echo [ERROR] %EXE% not found. Run build.bat first.
  exit /b 1
)

:loop
echo [%date% %time%] Starting LiveTrades SQL Poller...
"%EXE%" --env "%ENV_FILE%" --polls 0 --interval-ms 50 --batch 256 --overlap 5 --retries 5 --connect-timeout 8 %*
set "RC=%ERRORLEVEL%"
echo [%date% %time%] Poller exited with code %RC%. Press Ctrl+C to stop, or restarting in 2s...
timeout /t 2 /nobreak >nul
goto loop