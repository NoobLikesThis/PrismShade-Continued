@echo off
rem Back to the safe default: no code is mapped into Roblox.
cd /d "%~dp0"
if exist client\dazed-real-depth.flag del /q client\dazed-real-depth.flag
if exist client\dazed-client-patch.flag del /q client\dazed-client-patch.flag
echo Real-depth route disabled. The client is left untouched.
