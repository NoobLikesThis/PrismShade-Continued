@echo off
cd /d "%~dp0"
echo Close other PrismShade test sessions before running this control.
prismshade-depth-host.exe --capture-preflight-self-test
set PRISM_LOADER_RESULT=%ERRORLEVEL%
if not "%PRISM_LOADER_RESULT%"=="0" goto finished
prismshade-depth-host.exe --loader-self-test
set PRISM_LOADER_RESULT=%ERRORLEVEL%
if not "%PRISM_LOADER_RESULT%"=="0" goto finished
prismshade-depth-host.exe --restricted-loader-self-test
set PRISM_LOADER_RESULT=%ERRORLEVEL%
:finished
echo Loader control exit code: %PRISM_LOADER_RESULT%
echo Send the depth-host and loader logs printed above.
pause
exit /b %PRISM_LOADER_RESULT%
