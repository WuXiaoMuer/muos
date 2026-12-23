@echo off
setlocal
cd /d "%~dp0" || exit /b 1
set "QEMU="
for %%Q in (qemu-system-i386.exe qemu-system-x86_64.exe) do (
    if not defined QEMU if exist "%ProgramFiles%\qemu\%%Q" set "QEMU=%ProgramFiles%\qemu\%%Q"
    if not defined QEMU if not "%%~$PATH:Q"=="" set "QEMU=%%~$PATH:Q"
)
if not defined QEMU (
    echo Install QEMU in Program Files\qemu or add its folder to PATH.
    pause
    exit /b 1
)
if not exist "muos.img" (
    if not exist "muos-template.img" (
        echo Extract the complete MuOS VM archive first.
        pause
        exit /b 1
    )
    copy /b /-y "muos-template.img" "muos.img" >nul || exit /b 1
)
"%QEMU%" -name MuOS -machine pc -m 256M -rtc base=localtime -boot c -drive file=muos.img,if=ide,index=0,format=raw -nic user,model=rtl8139 -usb -device AC97
if errorlevel 1 (
    pause
    exit /b 1
)
