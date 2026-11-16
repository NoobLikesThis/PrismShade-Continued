param([int]$Seconds = 150, [int]$Settle = 35, [int]$Stage = 24)
$ErrorActionPreference = 'Stop'

Start-Process 'roblox://experiences/start?placeId=920587237'
Start-Sleep -Seconds $Settle

$client = Get-Process RobloxPlayerBeta -ErrorAction SilentlyContinue |
   Sort-Object StartTime -Descending | Select-Object -First 1
if (-not $client) { Write-Output 'no client'; exit 1 }
Write-Output "client pid=$($client.Id)"

& (Join-Path $PSScriptRoot 'run-stub.ps1') -ClientPid $client.Id -Seconds $Seconds -Stage $Stage
