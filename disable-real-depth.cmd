@echo off
rem Back to the safe default: no code is mapped into Roblox.
cd /d "%~dp0"
if exist client\prismshade-real-depth.flag del /q client\prismshade-real-depth.flag
if exist client\prismshade-client-patch.flag del /q client\prismshade-client-patch.flag
echo Real-depth route disabled. The client is left untouched.
