param([int]$Settle = 35, [int]$Watch = 20)
$root = 'C:\Users\Kai\Windows-prism-shade'
$exe = Join-Path $root 'windows\build-msvc\artifacts\prismshade-injector.exe'
$dll = Join-Path $root 'windows\build-msvc\artifacts\PrismShadeProducer.dll'

Get-Process RobloxPlayerBeta -ErrorAction SilentlyContinue | Stop-Process -Force
Start-Sleep -Seconds 3
Start-Process 'roblox://experiences/start?placeId=920587237'
Start-Sleep -Seconds $Settle

$client = Get-Process RobloxPlayerBeta -ErrorAction SilentlyContinue |
   Sort-Object StartTime -Descending | Select-Object -First 1
if (-not $client) { Write-Output 'no client'; exit 1 }
Write-Output "pid=$($client.Id)"

& $exe mapsection "$($client.Id)" "$dll" 2>&1 |
   Select-String -Pattern 'section|MANUALMAP' | Select-Object -Last 4

Start-Sleep -Seconds $Watch
$after = Get-Process -Id $client.Id -ErrorAction SilentlyContinue
if ($after) { Write-Output "alive responding=$($after.Responding)" } else { Write-Output 'client gone' }
