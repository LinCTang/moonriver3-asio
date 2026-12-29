@echo off
setlocal
cd /d "%~dp0"

fltmc >nul 2>&1
if errorlevel 1 (
    echo [ERROR] This script must be run as Administrator.
    echo         Right-click install_asio.bat and choose "Run as administrator".
    if /i not "%~1"=="/nopause" pause
    exit /b 1
)

if not exist "%~dp0moonriver3_asio.dll" (
    echo [ERROR] moonriver3_asio.dll is missing. Run build_asio.bat first.
    if /i not "%~1"=="/nopause" pause
    exit /b 1
)
if not exist "%~dp0libusbK.dll" (
    echo [ERROR] libusbK.dll is missing. It must stay next to moonriver3_asio.dll.
    if /i not "%~1"=="/nopause" pause
    exit /b 1
)

echo Registering MOONDROP MOONRIVER 3 ASIO driver...
regsvr32 /s "%~dp0moonriver3_asio.dll"
if errorlevel 1 (
    echo [ERROR] regsvr32 failed. Check that the DLL is x64 and the folder is writable.
    if /i not "%~1"=="/nopause" pause
    exit /b 1
)

echo.
echo ============================================================
echo MOONDROP MOONRIVER 3 ASIO registered.
echo   Select "MOONDROP MOONRIVER 3 ASIO" in an ASIO host.
echo   The USB audio function MI_02 must be bound to libusbK
echo   (see README.md; HID interfaces 0/1 stay on Windows HID).
echo ============================================================
if /i not "%~1"=="/nopause" pause
exit /b 0
