@echo off
setlocal enabledelayedexpansion
cd /d "%~dp0"

echo [1/3] Locating a C++ compiler...
set "GXX="
where g++ >nul 2>&1
if !errorlevel! equ 0 set "GXX=g++"
if "!GXX!"=="" if exist "C:\Program Files\mingw64\bin\g++.exe" set "GXX=C:\Program Files\mingw64\bin\g++.exe"
if "!GXX!"=="" if exist "C:\msys64\mingw64\bin\g++.exe" set "GXX=C:\msys64\mingw64\bin\g++.exe"
if "!GXX!"=="" if exist "C:\msys64\ucrt64\bin\g++.exe" set "GXX=C:\msys64\ucrt64\bin\g++.exe"

if not "!GXX!"=="" goto :build_mingw

set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%VSWHERE%" (
    echo [ERROR] MinGW-w64 g++ was not found and Visual Studio Build Tools is not installed.
    echo         Install MinGW-w64 ^(g++ 8.1+^) or the MSVC x64 build tools.
    exit /b 1
)
set "VSINSTALL="
for /f "usebackq tokens=*" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSINSTALL=%%i"
if "!VSINSTALL!"=="" (
    echo [ERROR] Visual Studio was found but the MSVC x64 C++ tools are missing.
    exit /b 1
)
call "!VSINSTALL!\VC\Auxiliary\Build\vcvars64.bat" >nul
if errorlevel 1 (
    echo [ERROR] Failed to initialize the MSVC x64 environment.
    exit /b 1
)
goto :build_msvc

:build_mingw
echo [2/3] Building with MinGW g++: !GXX!
if exist moonriver3_asio.dll.new del /q moonriver3_asio.dll.new
"!GXX!" -m64 -std=gnu++17 -O2 -shared -static -Wall -D_WIN32_WINNT=0x0601 -D__USE_MINGW_ANSI_STDIO=1 -o moonriver3_asio.dll.new dawn_asio.cpp dawn_asio.def -I. -lwinmm -ladvapi32 -luser32 -lole32 -luuid -lavrt
if errorlevel 1 (
    echo [ERROR] MinGW build failed.
    exit /b 1
)
where strip >nul 2>&1
if !errorlevel! equ 0 strip --strip-unneeded moonriver3_asio.dll.new >nul 2>&1
goto :install_binary

:build_msvc
echo [2/3] Building with MSVC x64...
set "BUILD_DIR=%~dp0build_tmp"
if exist "%BUILD_DIR%" rmdir /s /q "%BUILD_DIR%"
mkdir "%BUILD_DIR%"
pushd "%BUILD_DIR%"
cl /nologo /utf-8 /MT /O2 /LD /W3 /D_CRT_SECURE_NO_WARNINGS /I"%~dp0." "%~dp0dawn_asio.cpp" /Fe:moonriver3_asio.dll /link /DEF:"%~dp0dawn_asio.def" winmm.lib advapi32.lib user32.lib ole32.lib uuid.lib avrt.lib
set "BUILD_ERR=!errorlevel!"
popd
if not "!BUILD_ERR!"=="0" (
    echo [ERROR] MSVC build failed.
    rmdir /s /q "%BUILD_DIR%" >nul 2>&1
    exit /b 1
)
if exist moonriver3_asio.dll.new del /q moonriver3_asio.dll.new
copy /y "%BUILD_DIR%\moonriver3_asio.dll" moonriver3_asio.dll.new >nul
rmdir /s /q "%BUILD_DIR%" >nul 2>&1
if not exist moonriver3_asio.dll.new (
    echo [ERROR] Build output was not produced.
    exit /b 1
)

:install_binary
echo [3/3] Replacing moonriver3_asio.dll...
move /y moonriver3_asio.dll.new moonriver3_asio.dll >nul 2>&1
if errorlevel 1 (
    set "STAMP=%RANDOM%"
    if exist moonriver3_asio.dll ren moonriver3_asio.dll "moonriver3_asio_old_!STAMP!.dll" >nul 2>&1
    move /y moonriver3_asio.dll.new moonriver3_asio.dll >nul 2>&1
)
if not exist moonriver3_asio.dll (
    echo [ERROR] Could not replace moonriver3_asio.dll. Close ASIO hosts using it and retry.
    exit /b 1
)
echo [SUCCESS] Build completed: moonriver3_asio.dll
exit /b 0
