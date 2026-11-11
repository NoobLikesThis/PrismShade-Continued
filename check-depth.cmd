@echo off
setlocal enabledelayedexpansion
rem Summarises the newest depth log.  "check-depth /p" keeps the window open.
set "DIR=%~dp0out\launcher\target\release\logs"

if not exist "%DIR%" (
    echo    no logs directory at %DIR%
    exit /b 1
)

set "NEWEST="
for /f "delims=" %%F in ('dir /b /o-d "%DIR%\depth-*.log" 2^>nul') do (
    if not defined NEWEST set "NEWEST=%DIR%\%%F"
)

if not defined NEWEST (
    echo    no depth logs in %DIR%
    exit /b 1
)

set "STAMP=unknown"
for %%F in ("!NEWEST!") do set "STAMP=%%~tF"

echo    file:  !NEWEST!
echo    saved: !STAMP!

rem Which build wrote this file.  An old log reads exactly like a fresh one
rem otherwise, and the mode is the whole point of a bisect run.
set "MODE=unknown - no capture line, the route never got that far"
findstr /c:"capture probe-only" "!NEWEST!" >nul 2>&1
if not errorlevel 1 set "MODE=PROBE-ONLY - bisect, the host wrote nothing"
findstr /c:"no-flip" "!NEWEST!" >nul 2>&1
if not errorlevel 1 set "MODE=CLONE-ONLY - bisect, the vptr flip was skipped"
findstr /c:"MANUALMAP capture live" "!NEWEST!" >nul 2>&1
if not errorlevel 1 set "MODE=FULL - normal route, flip installed"
findstr /c:"clone-skipped" "!NEWEST!" >/dev/null 2>&1
if not errorlevel 1 set "MODE=CAPTURE-WITHOUT-CLONE - swapchain untouched"
findstr /c:"no-sample armed" "!NEWEST!" >/dev/null 2>&1
if not errorlevel 1 set "MODE=NO-SAMPLE - slot installed, copy disabled"
echo    mode:  !MODE!
echo.

findstr /c:"stub map-attempt" /c:"stub armed" /c:"col-clone kept" /c:"col-clone live" /c:"no-live-candidate" /c:"capture live" /c:"capture probe-only" /c:"clone-only" /c:"capture not-installed" /c:"capture no-request" /c:"present-from-candidate" /c:"shared size" /c:"target exited" "!NEWEST!"

echo.
echo    --- stage breadcrumbs (first and last) ---
powershell -NoProfile -Command "$l = Get-Content -LiteralPath '!NEWEST!' | Where-Object { $_ -match 'detour-stage|detour-entries' }; if ($l) { $l | Select-Object -First 2; '   ...'; $l | Select-Object -Last 2 }" 2>nul

echo.
echo    --- last lines ---
powershell -NoProfile -Command "$l = Get-Content -LiteralPath '!NEWEST!' | Where-Object { $_.Trim() -ne '' }; $l | Select-Object -Last 8" 2>nul

echo.
if /i "%~1"=="/p" pause
exit /b 0
