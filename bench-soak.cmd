@echo off
setlocal enabledelayedexpansion
title PrismShade - bench soak (unattended, no UAC)
cd /d "%~dp0"

set "ROUNDS=%~1"
if "%ROUNDS%"=="" set "ROUNDS=3"

del /q "%~dp0bench-soak-report.txt" >nul 2>&1
for /l %%R in (1,1,%ROUNDS%) do (
    echo.
    echo   ===== round %%R of %ROUNDS% =====
    echo ===== round %%R %DATE% %TIME% ===== >> "%~dp0bench-soak-report.txt"
    call "%~dp0bench-no-uac.cmd" >nul
    rem bench-no-uac rewrites its own report every call, so each round is copied
    rem into a running report instead of being overwritten by the next one.
    type "%~dp0bench-no-uac-report.txt" >> "%~dp0bench-soak-report.txt"
)

echo.
echo   Soak finished. Full log: %~dp0bench-soak-report.txt
