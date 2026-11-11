@echo off
setlocal
title PrismShade - OM trampoline only (no debug register)
cd /d "%~dp0"

set "REL=%~dp0out\launcher\target\release"
set "FLAG=%REL%\prismshade-om-buildonly.flag"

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

rem Clear every other switch so this run tests exactly one thing.
for %%F in (prismshade-no-thunks.flag prismshade-no-sample.flag prismshade-no-clone.flag prismshade-direct-thunk.flag prismshade-no-flip.flag prismshade-inline-om.flag prismshade-no-inline.flag prismshade-om-buildonly.flag) do (
    if exist "%REL%\%%F" del "%REL%\%%F" >nul 2>&1
)

if not exist "%REL%\logs\old" mkdir "%REL%\logs\old" >nul 2>&1
if exist "%REL%\logs\depth-*.log" move /y "%REL%\logs\depth-*.log" "%REL%\logs\old\" >nul 2>&1

echo 1> "%FLAG%"
echo   Switch written: %FLAG%
echo.

set "EXE=%REL%\prismshade-windows-launcher.exe"
if not exist "%EXE%" (
    echo   Launcher not found: %EXE%
    pause
    exit /b 1
)

echo   Opening the launcher. Approve the Windows prompt, then click Start.
echo   This window detects the crash by itself.
echo.
start "" "%EXE%"

set /a waited=0
:waitStart
tasklist /fi "IMAGENAME eq RobloxPlayerBeta.exe" 2>nul | findstr /i "RobloxPlayerBeta" >nul
if not errorlevel 1 goto running
set /a waited+=2
if %waited% GEQ 150 (
    echo   No Roblox started after two and a half minutes.
    goto cleanup
)
ping -n 3 127.0.0.1 >nul
goto waitStart

:running
echo   Roblox is up. Watching.
set /a alive=0
:waitEnd
findstr /c:"alive=0" "%REL%\logs\depth-*.log" >nul 2>&1
if not errorlevel 1 goto finished
tasklist /fi "IMAGENAME eq RobloxPlayerBeta.exe" 2>nul | findstr /i "RobloxPlayerBeta" >nul
if errorlevel 1 goto finished
set /a alive+=2
if %alive% GEQ 900 goto finished
ping -n 3 127.0.0.1 >nul
goto waitEnd

:finished
echo.
echo   Run over. What the depth host recorded:
call "%~dp0check-depth.cmd" /p

:cleanup
del "%FLAG%" >nul 2>&1
