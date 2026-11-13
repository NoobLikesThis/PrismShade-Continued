param([int]$ClientPid, [int]$Seconds = 150, [int]$Stage = 24)
$ErrorActionPreference = 'Stop'
Remove-Item Env:PRISMSHADE_LOAD_PROXY -ErrorAction SilentlyContinue
$env:PRISMSHADE_BODY_STAGE = "$Stage"
$env:PRISMSHADE_ARM_STUB = "1"
$env:PRISMSHADE_PATCH_SWAPCHAIN = "1"
$env:PRISMSHADE_SAMPLE_ON_PRESENT = "1"
$log = 'C:\Users\Kai\Windows-prism-shade\live.log'
if (Test-Path $log) { Remove-Item $log -Force }
$p = Start-Process -FilePath 'C:\Users\Kai\Windows-prism-shade\ps-host-b.exe' `
   -ArgumentList @('external', "$ClientPid", '0') -RedirectStandardOutput $log -RedirectStandardError "$log.err" -PassThru -WindowStyle Hidden
Write-Output "host pid=$($p.Id) client=$ClientPid stage=$Stage"
Start-Sleep -Seconds $Seconds
if (-not $p.HasExited) { $p.Kill(); Write-Output "host killed after $Seconds s" }
else { Write-Output "host exited early code=$($p.ExitCode)" }
