@echo off
chcp 65001 >nul
cd /d "%~dp0.."
echo M5 soak test - 72 hours
echo.
python tools\soak.py --port COM3 --out .tmp\soak --hours 72
echo.
echo [soak] exited, press any key to close
pause >nul
