@echo off
setlocal enabledelayedexpansion
title PrismShade - live depth test
cd /d "%~dp0out\launcher\target\release"

set "MODE=%~1"
if "%MODE%"=="" set "MODE=full"

rem Roblox refuses a handle to a non-elevated caller.  Relaunch ourselves through
rem the normal Windows prompt instead of failing with "Access is denied".
net session >nul 2>&1
if not errorlevel 1 goto elevated
powershell -NoProfile -Command "Start-Process -FilePath '%~f0' -ArgumentList '%MODE%' -Verb RunAs"
exit /b
:elevated

rem An accidental click in this window puts the console into QuickEdit select mode,
rem and Windows then blocks every write from this script until the selection is
rem cleared - the window sits on its last line looking frozen while the run is
rem still going.  Turn QuickEdit off for this window before printing anything.
if exist "%~dp0disable-quickedit.ps1" powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0disable-quickedit.ps1" >nul 2>&1

set "LOG=logs"
if not exist "%LOG%" mkdir "%LOG%" >nul 2>&1
if not exist "%LOG%\old" mkdir "%LOG%\old" >nul 2>&1
if exist "%LOG%\depth-*.log" move /y "%LOG%\depth-*.log" "%LOG%\old\" >nul 2>&1

echo.
echo   mode = %MODE%
echo   [1/5] clearing old clients and hosts
rem reattach keeps the client already open.  Killing and relaunching the same
rem place on every test is what started the client timing out on its own load,
rem and a session that is already in the place is a better test anyway.
if /i "%MODE%"=="reattach" goto keepClient
taskkill /F /IM overlay.exe                     >nul 2>&1
taskkill /F /IM prismshade-injector.exe         >nul 2>&1
taskkill /F /IM injector.exe                    >nul 2>&1
taskkill /F /IM RobloxPlayerBeta.exe            >nul 2>&1
ping -n 3 127.0.0.1 >nul
:keepClient

echo   [2/5] clearing every bisect switch
for %%F in (prismshade-no-thunks.flag prismshade-no-sample.flag prismshade-no-clone.flag prismshade-direct-thunk.flag prismshade-no-flip.flag prismshade-inline-om.flag prismshade-no-inline.flag prismshade-om-buildonly.flag prismshade-om-patch.flag prismshade-stop-after-map.flag prismshade-stop-after-attach.flag prismshade-stop-after-publish.flag prismshade-decode-only.flag) do (
    if exist "%%F" del "%%F" >nul 2>&1
)
if /i "%MODE%"=="map"            echo 1> "prismshade-stop-after-map.flag"
if /i "%MODE%"=="attach"         echo 1> "prismshade-stop-after-attach.flag"
if /i "%MODE%"=="buildonly"      echo 1> "prismshade-om-buildonly.flag"
if /i "%MODE%"=="publish"        echo 1> "prismshade-stop-after-publish.flag"
if /i "%MODE%"=="decode"        echo 1> "prismshade-decode-only.flag"
if /i "%MODE%"=="patch"         echo 1> "prismshade-om-patch.flag"

if /i "%MODE%"=="reattach" (
    echo   [3/5] keeping the client that is already open
) else (
    echo   [3/5] starting Roblox
    start "" "roblox://experiences/start?placeId=5771467270"
)

set /a waited=0
:waitRoblox
set "PIDF="
for /f "tokens=2 delims=," %%P in ('tasklist /fi "IMAGENAME eq RobloxPlayerBeta.exe" /fo csv /nh 2^>nul') do set "PIDF=%%~P"
if not defined PIDF (
    set /a waited+=2
    if !waited! GEQ 120 (
        if /i "%MODE%"=="reattach" (
            echo   No Roblox client is open. Start the game, then run reattach again.
        ) else (
            echo   Roblox never started.
        )
        goto done
    )
    ping -n 3 127.0.0.1 >nul
    goto waitRoblox
)

rem The launcher spawns a bootstrap that re-executes the real client under a new
rem PID, so the PID read a moment ago is usually gone by attach time - the host
rem reports that as open-failed rather than anything useful.  Wait until the PID
rem has been stable for a few seconds and the client has had time to load a scene,
rem printing a line every 2 s so the window visibly moves instead of sitting still.
echo   [4/5] waiting for the client to settle
set /a ticks=0
set /a settled=0
set "PREV="
:waitScene
ping -n 3 127.0.0.1 >nul
set /a ticks+=2
set "NOW="
for /f "tokens=2 delims=," %%P in ('tasklist /fi "IMAGENAME eq RobloxPlayerBeta.exe" /fo csv /nh 2^>nul') do set "NOW=%%~P"
if not defined NOW (
    echo       t=!ticks!s  no client process
    if !ticks! GEQ 40 goto done
    goto waitScene
)
if /i "!NOW!"=="!PREV!" (set /a settled+=2) else (set "settled=0")
set "PREV=!NOW!"
echo       t=!ticks!s  client PID !NOW!  stable !settled!s
if !ticks! LSS 16 goto waitScene
if !settled! LSS 6 goto waitScene
echo   [4/5] settled on PID !NOW! after !ticks!s

set "PRISMSHADE_BODY_STAGE=23"
set "PRISMSHADE_PATCH_SWAPCHAIN=1"

echo   [5/5] attaching the depth host, ~15 second window, up to 3 attempts
echo.
set /a attempt=0
:attach
set /a attempt+=1
rem Re-resolve the PID every attempt, for the same reason: the client we settled
rem on can still be replaced before the host opens it.
set "LIVE="
for /f "tokens=2 delims=," %%P in ('tasklist /fi "IMAGENAME eq RobloxPlayerBeta.exe" /fo csv /nh 2^>nul') do (
    if not defined LIVE set "LIVE=%%~P"
)
if not defined LIVE (
    echo   Roblox is gone before the attach.
    goto done
)
echo   attempt !attempt!: attaching to PID !LIVE!
rem The stamp keeps this run's log apart from a host that is still holding the
rem same PID's file: a second attach to one client used to fail its redirect
rem with "the process cannot access the file" and then print the earlier run's
rem verdict as if it were this one.
set "OUTLOG=%LOG%\depth-!LIVE!-live-!RANDOM!.log"
rem Bounded, not 0: frames=0 means "stream until the game exits", and that is what
rem made this window sit on "attempt 1" forever with the host happily streaming
rem depth=waiting into the log.  450 host frames is about fifteen seconds.
".\prismshade-injector.exe" external !LIVE! 450 > "!OUTLOG!" 2>&1
set "HOSTEXIT=!errorlevel!"
findstr /c:"attach ok=1" "!OUTLOG!" >nul 2>&1
if not errorlevel 1 goto attached
if !attempt! GEQ 3 goto attached
ping -n 4 127.0.0.1 >nul
goto attach

:attached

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

:done
for %%F in (prismshade-stop-after-map.flag prismshade-stop-after-attach.flag prismshade-stop-after-publish.flag prismshade-decode-only.flag prismshade-om-buildonly.flag prismshade-om-patch.flag) do if exist "%%F" del "%%F" >nul 2>&1
echo.
echo   Window closes itself in 30 seconds.
ping -n 31 127.0.0.1 >nul
exit /b 0
