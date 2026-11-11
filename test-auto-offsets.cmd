@echo off
setlocal enabledelayedexpansion
title PrismShade - auto-offsets test
cd /d "%~dp0out\launcher\target\release"

rem The host is manifest-requireAdministrator.  Started from a normal prompt it
rem re-launches itself through UAC, and the redirect below is lost with it, so
rem elevate this script first and let the host inherit it.
net session >nul 2>&1
if not errorlevel 1 goto elevated
powershell -NoProfile -Command "Start-Process -FilePath '%~f0' -Verb RunAs"
exit /b
:elevated

if not exist "%~dp0logs" mkdir "%~dp0logs"
set "LOG=%~dp0logs\auto-offsets-%RANDOM%.log"
set "CACHE=%LOCALAPPDATA%\PrismShade\offsets"

set "PID="
for /f "tokens=2 delims=," %%P in ('tasklist /fi "IMAGENAME eq RobloxPlayerBeta.exe" /fo csv /nh 2^>nul') do set "PID=%%~P"
if not defined PID (
    echo.
    echo   No Roblox client is running.  Start it, join any experience, run this again.
    goto done
)

rem Keep this test read-only on the client: the stub map is the one step that can
rem take a client down, and it is not the step under test here.
echo ready> "depth-stub.off"

echo.
echo   client pid = %PID%
echo.
echo   [1/3] cache cleared - the host should harvest its own offsets
if exist "%CACHE%" rmdir /s /q "%CACHE%"
"prismshade-injector.exe" external %PID% 3 > "%LOG%" 2>&1
findstr /c:"EXTERNAL offsets" "%LOG%"

echo.
echo   [2/3] cache populated - the host should read it instead of dumping
"prismshade-injector.exe" external %PID% 3 >> "%LOG%" 2>&1
findstr /c:"EXTERNAL offsets" "%LOG%"

echo.
echo   [3/3] cached entry
if exist "%CACHE%" (dir /b /s "%CACHE%\offsets.json") else (echo   none)
type "%CACHE%\*\offsets.json" 2>nul

del "depth-stub.off" >nul 2>&1

:done
echo.
echo   log = %LOG%
echo.
echo   Expect a miss/harvested line in [1/3] and a hit line in [2/3].
