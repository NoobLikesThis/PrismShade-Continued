@echo off
setlocal enabledelayedexpansion
title PrismShade - attach to the Roblox already running
cd /d "%~dp0out\launcher\target\release"

rem Same elevation dance as run-live-elevated.cmd: Roblox refuses a handle to a
rem non-elevated caller, so we relaunch through the normal Windows prompt.
net session >nul 2>&1
if not errorlevel 1 goto elevated
powershell -NoProfile -Command "Start-Process -FilePath '%~f0' -Verb RunAs"
exit /b
:elevated

rem A stray click in this window would put the console into QuickEdit select mode,
rem which blocks every write and makes the window look frozen while it still runs.
if exist "%~dp0disable-quickedit.ps1" powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0disable-quickedit.ps1" >nul 2>&1

if not exist "logs" mkdir "logs" >nul 2>&1

rem Attaches to whatever client is open RIGHT NOW.  Nothing is killed and nothing
rem is restarted, so this is the safe move when a launcher window has stalled.
rem tasklist prints one CSV row per match, so token 2 of the first row is the PID.
rem With no match the 'INFO: no tasks' line has no comma and leaves LIVE undefined.
set "LIVE="
for /f "tokens=2 delims=," %%P in ('tasklist /fi "IMAGENAME eq RobloxPlayerBeta.exe" /fo csv /nh 2^>nul') do (
    if not defined LIVE set "LIVE=%%~P"
)
if not defined LIVE (
    echo.
    echo   No Roblox client is running.
    echo   Use run-live-elevated.cmd to start one, or open Roblox yourself first.
    goto hold
)

echo.
echo   attaching to the client already open: PID !LIVE!
echo   nothing is killed, nothing is restarted.
echo   the host window is bounded to ~15 seconds, so this always returns.
echo.

set "PRISMSHADE_BODY_STAGE=23"
set "PRISMSHADE_PATCH_SWAPCHAIN=1"
rem A stamp, not just the PID: a host still holding this client's previous log
rem makes the redirect fail, and findstr then prints that earlier run's verdict
rem as though it belonged to this attach.
set "OUTLOG=logs\depth-!LIVE!-live-!RANDOM!.log"

".\prismshade-injector.exe" external !LIVE! 450 > "!OUTLOG!" 2>&1
set "HOSTEXIT=!errorlevel!"

echo   --- verdict ---
findstr /c:"attach ok" /c:"stop-early" /c:"inline-om armed" /c:"om build-only" /c:"capture live" /c:"stub armed" /c:"stub map-attempt" /c:"entry-runtime-stage" /c:"depth=" /c:"result frames" /c:"stop-after" "!OUTLOG!"

echo.
echo   --- every stage line ---
findstr /c:"stage" "!OUTLOG!"

echo.
tasklist /fi "IMAGENAME eq RobloxPlayerBeta.exe" 2>nul | findstr /i "RobloxPlayerBeta" >nul
if errorlevel 1 (
    echo   ROBLOX IS GONE - it crashed during the test.
) else (
    echo   ROBLOX IS ALIVE - the client survived the attach.
)
echo   host exit=!HOSTEXIT!  log=!OUTLOG!

:hold
echo.
echo   Window closes itself in 30 seconds.
ping -n 31 127.0.0.1 >nul
exit /b 0
