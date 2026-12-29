@echo off
setlocal
cd /d "%~dp0"

fltmc >nul 2>&1
if errorlevel 1 (
    echo [ERROR] This script must be run as Administrator.
    if /i not "%~1"=="/nopause" pause
    exit /b 1
)

echo Unregistering MOONDROP MOONRIVER 3 ASIO driver...
if exist "%~dp0moonriver3_asio.dll" (
    regsvr32 /u /s "%~dp0moonriver3_asio.dll"
)

reg delete "HKCU\Software\ASIO\MOONDROP MOONRIVER 3 ASIO" /f >nul 2>&1
reg delete "HKLM\Software\ASIO\MOONDROP MOONRIVER 3 ASIO" /f >nul 2>&1
reg delete "HKLM\Software\WOW6432Node\ASIO\MOONDROP MOONRIVER 3 ASIO" /f >nul 2>&1
reg delete "HKCU\Software\MOONDROP MOONRIVER 3 ASIO" /f >nul 2>&1

echo Done. The USB device binding was not changed by this script.
if /i not "%~1"=="/nopause" pause
exit /b 0
