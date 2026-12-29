@echo off
setlocal enabledelayedexpansion
cd /d "%~dp0"

set "WDK_ROOT=C:\Program Files (x86)\Windows Kits\10"
set "WDK_VER=10.0.26100.0"
set "KM_INC=%WDK_ROOT%\Include\%WDK_VER%\km"
set "KM_CRT=%WDK_ROOT%\Include\%WDK_VER%\km\crt"
set "SH_INC=%WDK_ROOT%\Include\%WDK_VER%\shared"
set "KM_LIB=%WDK_ROOT%\Lib\%WDK_VER%\km\x64"
set "SIGNTOOL=%WDK_ROOT%\bin\%WDK_VER%\x64\signtool.exe"
set "INF2CAT=%WDK_ROOT%\bin\%WDK_VER%\x86\Inf2Cat.exe"
set "CERT_SHA1=0F4F4F2A92CF8243191BFAD52E7426F5B3AA7E76"

set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%VSWHERE%" (
    echo [ERROR] vswhere.exe not found.
    exit /b 1
)
set "VSINSTALL="
for /f "usebackq tokens=*" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSINSTALL=%%i"
if "!VSINSTALL!"=="" (
    echo [ERROR] MSVC x64 Build Tools not found.
    exit /b 1
)
call "!VSINSTALL!\VC\Auxiliary\Build\vcvars64.bat" >nul
if errorlevel 1 (
    echo [ERROR] Failed to initialize MSVC x64 environment.
    exit /b 1
)

set "OUT_DIR=%~dp0pkg"
set "OBJ_DIR=%~dp0obj"
if exist "%OBJ_DIR%" rmdir /s /q "%OBJ_DIR%"
if exist "%OUT_DIR%" rmdir /s /q "%OUT_DIR%"
mkdir "%OBJ_DIR%"
mkdir "%OUT_DIR%"

echo [1/4] Compiling mr3audio.sys (WDK %WDK_VER% x64)...
set "CFLAGS=/nologo /c /kernel /utf-8 /O2 /Oi /GS /Gy /W3 /WX /Zc:wchar_t- /GR- /EHs-c- /D_AMD64_ /DAMD64 /D_WIN64 /DNTDDI_VERSION=0x0A00000C /D_WIN32_WINNT=0x0A00 /DPOOL_ZERO_DOWN_LEVEL_SUPPORT /I"%KM_INC%" /I"%KM_CRT%" /I"%SH_INC%" /I"%~dp0..\shared" /I"%~dp0.""

cl !CFLAGS! /Fo"%OBJ_DIR%\guids.obj" "%~dp0guids.cpp"
if errorlevel 1 exit /b 1
cl !CFLAGS! /Fo"%OBJ_DIR%\usb_engine.obj" "%~dp0usb_engine.cpp"
if errorlevel 1 exit /b 1
cl !CFLAGS! /Fo"%OBJ_DIR%\wavert.obj" "%~dp0wavert.cpp"
if errorlevel 1 exit /b 1
cl !CFLAGS! /Fo"%OBJ_DIR%\adapter.obj" "%~dp0adapter.cpp"
if errorlevel 1 exit /b 1

echo [2/4] Linking mr3audio.sys...
link /nologo /DRIVER /SUBSYSTEM:NATIVE,10.00 /MACHINE:X64 /ENTRY:GsDriverEntry /OPT:REF /OPT:ICF /INTEGRITYCHECK /NODEFAULTLIB /OUT:"%OUT_DIR%\mr3audio.sys" /LIBPATH:"%KM_LIB%" "%OBJ_DIR%\guids.obj" "%OBJ_DIR%\usb_engine.obj" "%OBJ_DIR%\wavert.obj" "%OBJ_DIR%\adapter.obj" ntoskrnl.lib hal.lib wmilib.lib portcls.lib stdunk.lib usbd.lib usbdex.lib wdmsec.lib libcntpr.lib BufferOverflowFastFailK.lib
if errorlevel 1 exit /b 1

copy /y "%~dp0mr3audio.inf" "%OUT_DIR%\mr3audio.inf" >nul

echo [3/4] Generating mr3audio.cat via Inf2Cat...
"%INF2CAT%" /driver:"%OUT_DIR%" /os:10_X64 /uselocaltime
if errorlevel 1 exit /b 1

echo [4/4] Signing mr3audio.sys and mr3audio.cat...
"%SIGNTOOL%" sign /v /sm /sha1 %CERT_SHA1% /fd SHA256 "%OUT_DIR%\mr3audio.sys"
if errorlevel 1 exit /b 1
"%SIGNTOOL%" sign /v /sm /sha1 %CERT_SHA1% /fd SHA256 "%OUT_DIR%\mr3audio.cat"
if errorlevel 1 exit /b 1

rmdir /s /q "%OBJ_DIR%" >nul 2>&1
echo [SUCCESS] Built and signed kernel package: %OUT_DIR%\mr3audio.sys
exit /b 0
