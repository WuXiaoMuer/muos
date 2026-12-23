@echo off
setlocal
cd /d "%~dp0"

rem Build + package an i386 ISO release into release\.
rem   release.bat           build ISO, verify, package
rem   release.bat nobuild   package the current artifacts
rem   release.bat noverify  skip automated verification
rem   release.bat help

set "SW="
if /i "%~1"=="help" goto usage
if /i "%~1"=="-h" goto usage
if /i "%~1"=="--help" goto usage
if /i "%~1"=="nobuild" set "SW=%SW% -NoBuild"
if /i "%~2"=="nobuild" set "SW=%SW% -NoBuild"
if /i "%~1"=="noverify" set "SW=%SW% -NoVerify"
if /i "%~2"=="noverify" set "SW=%SW% -NoVerify"

echo ========================================
echo   MuOS Release Package
echo ========================================
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0release.ps1" %SW%
if errorlevel 1 (
    echo.
    echo [FAILED] release not created.
    pause
    exit /b 1
)
exit /b 0

:usage
echo Usage: release.bat [nobuild] [noverify]
echo   Builds muos.iso and writes an i386 ISO, a source bundle and SHA-256 sums.
echo   Outputs are created under release\ and existing files are left untouched.
echo   nobuild  package the existing build without rebuilding
echo   noverify skip automated verification
exit /b 0
