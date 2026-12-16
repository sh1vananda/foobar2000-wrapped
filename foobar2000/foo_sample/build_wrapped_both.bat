@echo off
setlocal enabledelayedexpansion

:: 1. Find the latest Visual Studio installation
set "VS_PATH="
if exist "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvarsall.bat" set "VS_PATH=C:\Program Files\Microsoft Visual Studio\2022\Community"
if exist "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvarsall.bat" set "VS_PATH=C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools"
if exist "C:\Program Files (x86)\Microsoft Visual Studio\18\BuildTools\VC\Auxiliary\Build\vcvarsall.bat" set "VS_PATH=C:\Program Files (x86)\Microsoft Visual Studio\18\BuildTools"

if "%VS_PATH%"=="" (
    echo [ERROR] Could not find Visual Studio Build Tools or Community!
    exit /b 1
)

echo [INFO] Found VS at: %VS_PATH%

:: 2. Build x86 version
echo.
echo [INFO] Building x86 (32-bit) version...
call "%VS_PATH%\VC\Auxiliary\Build\vcvarsall.bat" x86
msbuild foo_sample.sln /p:Configuration=Release /p:Platform=x86 /t:foo_wrapped /m
if %ERRORLEVEL% NEQ 0 (
    echo [ERROR] x86 build failed.
    exit /b 1
)

:: 3. Build x64 version
echo.
echo [INFO] Building x64 (64-bit) version...
:: We need to call vcvarsall again for x64 to reset environment
call "%VS_PATH%\VC\Auxiliary\Build\vcvarsall.bat" x64
msbuild foo_sample.sln /p:Configuration=Release /p:Platform=x64 /t:foo_wrapped /m
if %ERRORLEVEL% NEQ 0 (
    echo [ERROR] x64 build failed.
    exit /b 1
)

echo.
echo ============================================================
echo [SUCCESS] Both versions built successfully!
echo ============================================================
echo x86: c:\Users\cyber\Downloads\PROJECTS\foobar2000\foobar2000\Release_x86\foo_wrapped.dll
echo x64: c:\Users\cyber\Downloads\PROJECTS\foobar2000\foobar2000\Release_x64\foo_wrapped.dll
echo ============================================================
