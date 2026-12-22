@echo off
setlocal EnableExtensions

set "VS_BUILD=C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat"
set "CMAKE=C:\Program Files\Microsoft Visual Studio\2022\Community\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe"
set "NINJA=C:\Program Files\Microsoft Visual Studio\2022\Community\Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja\ninja.exe"

if not exist "%VS_BUILD%" (
    echo [build] vcvars64.bat not found: "%VS_BUILD%"
    exit /b 1
)
if not exist "%CMAKE%" (
    echo [build] cmake.exe not found: "%CMAKE%"
    exit /b 1
)
if not exist "%NINJA%" (
    echo [build] ninja.exe not found: "%NINJA%"
    exit /b 1
)

call "%VS_BUILD%" >nul
if errorlevel 1 (
    echo [build] Failed to initialize MSVC x64 environment
    exit /b 1
)

set "ROOT=%~dp0"
set "BUILD_DIR=%ROOT%build"

echo [build] Configuring CampusDesk host ^(Release, Ninja^)...
"%CMAKE%" -S "%ROOT%." -B "%BUILD_DIR%" -G Ninja ^
    -DCMAKE_BUILD_TYPE=Release ^
    -DCMAKE_MAKE_PROGRAM="%NINJA%" ^
    -DCMAKE_C_COMPILER=cl ^
    -DCMAKE_CXX_COMPILER=cl
if errorlevel 1 (
    echo [build] CMake configure failed
    exit /b 1
)

echo [build] Building campusdesk_host...
"%CMAKE%" --build "%BUILD_DIR%" --config Release
if errorlevel 1 (
    echo [build] Build failed
    exit /b 1
)

echo [build] Done: %BUILD_DIR%\campusdesk_host.exe
exit /b 0
