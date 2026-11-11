@echo off
setlocal enabledelayedexpansion
title PrismShade - no-UAC bench (unattended)
cd /d "%~dp0windows\build-msvc\Release"

set "STUB=..\artifacts\PrismShadeDepthStub.dll"
set "REPORT=%~dp0bench-no-uac-report.txt"

echo PrismShade no-UAC bench > "%REPORT%"
echo started %DATE% %TIME% >> "%REPORT%"
echo. >> "%REPORT%"

set "PRISMSHADE_BODY_STAGE=23"
set "PRISMSHADE_PATCH_SWAPCHAIN=1"

for %%M in (full buildonly decode notrampoline) do (
    del /q *.flag >nul 2>&1
    if /i "%%M"=="buildonly"    echo 1> "prismshade-om-buildonly.flag"
    if /i "%%M"=="decode"       echo 1> "prismshade-decode-only.flag"
    if /i "%%M"=="notrampoline" echo 1> "prismshade-om-notrampoline.flag"

    echo ================================================================ >> "%REPORT%"
    echo mode %%M >> "%REPORT%"
    echo ================================================================ >> "%REPORT%"
    echo running...
    .\prismshade_map_bench.exe "%STUB%" 1 12 >> "%REPORT%" 2>&1
    echo bench exit=!errorlevel! >> "%REPORT%"
    echo. >> "%REPORT%"
)

del /q *.flag >nul 2>&1
echo finished %DATE% %TIME% >> "%REPORT%"
echo.
echo   Report written to:
echo   %REPORT%
echo.
type "%REPORT%"
