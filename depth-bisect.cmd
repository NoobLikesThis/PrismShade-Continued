@echo off
setlocal enabledelayedexpansion
title PrismShade depth bisect (flip on, hook inert)
cd /d "%~dp0"

set "REL=%~dp0out\launcher\target\release"
set "LOGDIR=%REL%\logs"
set "F_CLONE=%REL%\prismshade-no-clone.flag"
set "F_DIRECT=%REL%\prismshade-direct-thunk.flag"
set "F_BARE=%REL%\prismshade-inline-om.flag"

echo.
echo   Closing old clients and depth hosts...
taskkill /F /IM overlay.exe                     >nul 2>&1
taskkill /F /IM prismshade-injector.exe         >nul 2>&1
taskkill /F /IM injector.exe                    >nul 2>&1
taskkill /F /IM RobloxPlayerBeta.exe            >nul 2>&1
taskkill /F /IM prismshade-windows-launcher.exe >nul 2>&1
ping -n 3 127.0.0.1 >nul

if not exist "%REL%" (
    echo   Release folder missing: %REL%
    pause
    exit /b 1
)

rem Clear every switch an earlier run may have left behind.
for %%F in (prismshade-no-thunks.flag prismshade-no-sample.flag prismshade-no-clone.flag prismshade-direct-thunk.flag prismshade-no-flip.flag prismshade-inline-om.flag) do (
    if exist "%REL%\%%F" del "%REL%\%%F" >nul 2>&1
)

if not exist "%LOGDIR%\old" mkdir "%LOGDIR%\old" >nul 2>&1
if exist "%LOGDIR%\depth-*.log" move /y "%LOGDIR%\depth-*.log" "%LOGDIR%\old\" >nul 2>&1

rem no-clone : no swapchain clone, no swapchain cave thunk
rem direct   : context clone slots point at the stub entry, no cave write
echo 1> "%F_CLONE%"
echo 1> "%F_DIRECT%"
echo 1> "%F_BARE%"
echo   Switches written:
echo     %F_CLONE%
echo     %F_DIRECT%
echo     %F_BARE%
echo.

set "EXE=%REL%\prismshade-windows-launcher.exe"
if not exist "%EXE%" (
    echo   Launcher not found: %EXE%
    pause
    exit /b 1
)

echo   Opening the launcher. Click Start in it, let Roblox load.
echo   This window detects the crash by itself and prints the result.
echo.
start "" "%EXE%"

set /a waited=0
:waitStart
tasklist /fi "IMAGENAME eq RobloxPlayerBeta.exe" 2>nul | findstr /i "RobloxPlayerBeta" >nul
if not errorlevel 1 goto running
set /a waited+=2
if !waited! GEQ 120 (
    echo   No Roblox started after two minutes - was Start clicked?
    goto cleanup
)
ping -n 3 127.0.0.1 >nul
goto waitStart

:running
echo   Roblox is up. Waiting for the depth host to finish or the client to go...
set /a alive=0
:waitEnd
findstr /c:"alive=0" "%LOGDIR%\depth-*.log" >nul 2>&1
if not errorlevel 1 goto finished
tasklist /fi "IMAGENAME eq RobloxPlayerBeta.exe" 2>nul | findstr /i "RobloxPlayerBeta" >nul
if errorlevel 1 goto finished
set /a alive+=2
if !alive! GEQ 900 goto finished
ping -n 3 127.0.0.1 >nul
goto waitEnd

:finished
echo.
echo   Run over. What the depth host recorded:
call "%~dp0check-depth.cmd" /p
:cleanup
del "%F_CLONE%"  >nul 2>&1
del "%F_DIRECT%" >nul 2>&1
del "%F_BARE%"   >nul 2>&1
