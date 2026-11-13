param([int]$ClientPid, [int]$Seconds = 150, [switch]$LoadProducer)
$ErrorActionPreference = 'Stop'
if ($LoadProducer) {
   $env:PRISMSHADE_LOAD_PROXY = 'C:\Users\Kai\Windows-prism-shade\windows\build-msvc\artifacts\PrismShadeProducer.dll'
} else {
   Remove-Item Env:PRISMSHADE_LOAD_PROXY -ErrorAction SilentlyContinue
}
$log = 'C:\Users\Kai\Windows-prism-shade\live.log'
if (Test-Path $log) { Remove-Item $log -Force }
$p = Start-Process -FilePath 'C:\Users\Kai\Windows-prism-shade\ps-host-b.exe' `
   -ArgumentList @('external', "$ClientPid", '0') -RedirectStandardOutput $log -RedirectStandardError "$log.err" -PassThru -WindowStyle Hidden
Write-Output "host pid=$($p.Id) client=$ClientPid"
Start-Sleep -Seconds $Seconds
if (-not $p.HasExited) { $p.Kill(); Write-Output "host killed after $Seconds s" }
else { Write-Output "host exited early code=$($p.ExitCode)" }
