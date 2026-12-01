@echo off
setlocal
cd /d "C:\Users\Kai\Windows-prism-shade"
set "PID=%~1"
if "%PID%"=="" (
  echo usage: run-mvmethod.cmd ^<pid^>
  exit /b 2
)
if not exist logs mkdir logs
set "LOG=logs\mvsection-%PID%.log"
rem MV's delivery: the stub is mapped as an image section (MEM_IMAGE, never in the
rem module list), then brought up with bodyStage 25 - one live vtable slot, DSV
rem stored, forward.  No Present detour, no producer, no Dr1, no sampling.
set "PRISMSHADE_BRINGUP=1"
echo == mapsection pid=%PID% == > "%LOG%"
windows\build-msvc\artifacts\prismshade-injector.exe mapsection %PID% windows\build-msvc\artifacts\graphics_cache.dll >> "%LOG%" 2>&1
echo mapsection-exit=%errorlevel% >> "%LOG%"
windows\build-msvc\artifacts\prismshade-injector.exe watch %PID% 45 >> "%LOG%" 2>&1
echo watch-exit=%errorlevel% >> "%LOG%"
