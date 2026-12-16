@echo off
rem Builds MouseBattery.exe with clang (LLVM-MinGW), without the C runtime.
setlocal
where clang >nul 2>nul || (
    echo clang not found. Install LLVM-MinGW: winget install MartinStorsjo.LLVM-MinGW.UCRT
    exit /b 1
)
clang -std=c11 -Os -Wall -Wextra -Wno-missing-field-initializers -fno-ident ^
    -ffreestanding -fno-stack-protector -mno-stack-arg-probe ^
    -fno-asynchronous-unwind-tables -fno-unwind-tables ^
    -nostdlib -mwindows -s -Wl,-e,entry -Wl,--gc-sections -Wl,--no-insert-timestamp ^
    -o MouseBattery.exe src\main.c ^
    -lkernel32 -luser32 -lgdi32 -lshell32 -ladvapi32 -limm32 -lhid -lsetupapi
if errorlevel 1 exit /b 1
echo OK: MouseBattery.exe
