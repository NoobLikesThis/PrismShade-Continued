# Runs one patched session against the live client.
#
#   powershell -ExecutionPolicy Bypass -File run-patched-session.ps1
#
# Joins nothing and opens nothing: it waits for Roblox, takes that pid, writes the
# opt-in flag, and starts the depth host elevated with the capture route. The host's
# own log is logs\depth-<pid>.log beside the kit, which is what to read afterwards.
#
# The flag is what makes the host map the stub into the client.  The launcher clears
# it on a normal spawn, so this script writes it directly and passes the env var too,
# in case the launcher is used instead of this script.

$ErrorActionPreference = 'Stop'
$kit = Join-Path $PSScriptRoot 'out\launcher\target\release'
$host = Join-Path $kit 'prismshade-injector.exe'
$logs = Join-Path $kit 'logs'

if (-not (Test-Path $host)) { Write-Host "missing $host"; exit 1 }
New-Item -ItemType Directory -Force -Path (Join-Path $kit 'client') | Out-Null
Set-Content -Path (Join-Path $kit 'client\prismshade-client-patch.flag') -Value '1' -NoNewline
New-Item -ItemType Directory -Force -Path $logs | Out-Null

Write-Host 'waiting for Roblox (join a game; Ctrl+C to give up) ...'
$deadline = (Get-Date).AddMinutes(15)
$pidFound = $null
while ((Get-Date) -lt $deadline) {
   $client = Get-Process RobloxPlayerBeta, eurotrucks2 -ErrorAction SilentlyContinue |
      Where-Object { $_.Path -and (Test-Path (Join-Path (Split-Path $_.Path) 'RobloxPlayerBeta.dll')) } |
      Select-Object -First 1
   if ($client) { $pidFound = $client.Id; break }
   Start-Sleep -Milliseconds 700
}
if ($null -eq $pidFound) { Write-Host 'no client found, nothing started'; exit 2 }

$log = Join-Path $logs ("depth-{0}.log" -f $pidFound)
$inner = '/c set PRISMSHADE_BODY_STAGE=24&& set PRISMSHADE_PATCH_SWAPCHAIN=1&& ' +
   '"' + $host + '" external ' + $pidFound + ' 0 > "' + $log + '" 2>&1'

Write-Host ("client pid {0}; starting the depth host elevated" -f $pidFound)
Write-Host ("log: {0}" -f $log)
Start-Process -FilePath $env:ComSpec -ArgumentList $inner -WorkingDirectory $kit -Verb RunAs | Out-Null
Write-Host 'host launched. Give it ~20 s in game, then send the log.'
