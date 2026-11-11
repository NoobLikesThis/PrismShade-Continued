@echo off
rem Makes the GUI launch the real-buffer route from now on.
rem The launcher reads this marker on every spawn and starts the depth host with
rem the stub mapped into the client. Delete it (or run disable-real-depth.cmd) to
rem go back to the safe default, which leaves Roblox untouched.
cd /d "%~dp0"
if not exist client mkdir client
> client\prismshade-real-depth.flag echo 1
echo Real-depth route enabled. Launch PrismShade from the GUI as usual.
