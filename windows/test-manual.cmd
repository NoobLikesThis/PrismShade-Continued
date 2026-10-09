@echo off
if not exist "%~dp0prismshade-depth-host.exe" (
   echo prismshade-depth-host.exe is missing. Extract the entire kit first.
   pause
   exit /b 2
)
echo Close other injector consoles, Euro and Roblox before running this control.
"%~dp0prismshade-depth-host.exe" --manual-self-test
set "prismshadeTestExit=%ERRORLEVEL%"
echo Synthetic test exit code: %prismshadeTestExit%
echo Send the depth-host log printed above, plus injector and overlay logs from this run.
pause
exit /b %prismshadeTestExit%
