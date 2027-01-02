@echo off
cd /d "%~dp0"
echo Close other Dazed test sessions before running this control.
dazed-depth-host.exe --capture-preflight-self-test
set DAZED_LOADER_RESULT=%ERRORLEVEL%
if not "%DAZED_LOADER_RESULT%"=="0" goto finished
dazed-depth-host.exe --loader-self-test
set DAZED_LOADER_RESULT=%ERRORLEVEL%
if not "%DAZED_LOADER_RESULT%"=="0" goto finished
dazed-depth-host.exe --restricted-loader-self-test
set DAZED_LOADER_RESULT=%ERRORLEVEL%
:finished
echo Loader control exit code: %DAZED_LOADER_RESULT%
echo Send the depth-host and loader logs printed above.
pause
exit /b %DAZED_LOADER_RESULT%
