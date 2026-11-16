param([int]$Seconds = 150, [int]$Settle = 35, [int]$ArmAt = 0)
$ErrorActionPreference = 'Stop'
$root = 'C:\Users\Kai\Windows-prism-shade'

Start-Process 'roblox://experiences/start?placeId=920587237'
Start-Sleep -Seconds $Settle
$client = Get-Process RobloxPlayerBeta -ErrorAction SilentlyContinue |
   Sort-Object StartTime -Descending | Select-Object -First 1
if (-not $client) { Write-Output 'no client'; exit 1 }
Write-Output "client pid=$($client.Id)"

Start-Process -FilePath (Join-Path $root 'windows\build-msvc\artifacts\prismshade-injector.exe') `
   -ArgumentList @('arm', "$($client.Id)", "$ArmAt") `
   -RedirectStandardOutput (Join-Path $root 'arm.log') `
   -RedirectStandardError (Join-Path $root 'arm.err') -NoNewWindow

for ($i = 1; $i -le $Seconds; ++$i) {
   Start-Sleep -Seconds 1
   $p = Get-Process -Id $client.Id -ErrorAction SilentlyContinue
   if (-not $p) { Write-Output "client EXIT at ${i}s"; break }
   if ($i % 15 -eq 0) { Write-Output "t=${i}s responding=$($p.Responding)" }
}
$trace = Join-Path $env:TEMP ("prismshade-producer-" + $client.Id + ".txt")
if (Test-Path $trace) { Write-Output '--- trace'; Get-Content $trace -Tail 10 }
Write-Output '--- arm'
if (Test-Path (Join-Path $root 'arm.log')) { Get-Content (Join-Path $root 'arm.log') -Tail 5 }
