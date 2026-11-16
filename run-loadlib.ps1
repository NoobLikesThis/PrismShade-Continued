param([int]$Seconds = 60, [int]$Settle = 30)
$ErrorActionPreference = 'Stop'
$root = 'C:\Users\Kai\Windows-prism-shade'
$exe = Join-Path $root 'windows\build-msvc\artifacts\prismshade-injector.exe'
$dll = Join-Path $root 'windows\build-msvc\artifacts\PrismShadeProducer.dll'

$client = Get-Process RobloxPlayerBeta -ErrorAction SilentlyContinue |
   Sort-Object StartTime -Descending | Select-Object -First 1
if (-not $client) {
   Start-Process 'roblox://experiences/start?placeId=920587237'
   Start-Sleep -Seconds $Settle
   $client = Get-Process RobloxPlayerBeta -ErrorAction SilentlyContinue |
      Sort-Object StartTime -Descending | Select-Object -First 1
}
if (-not $client) { Write-Output 'no client'; exit 1 }
Write-Output "client pid=$($client.Id)"

$out = Join-Path $root 'loadlib.log'
& $exe loadlib "$($client.Id)" "$dll" *> $out
Write-Output "loadlib exit=$LASTEXITCODE"
Get-Content $out -Tail 5

for ($i = 1; $i -le $Seconds; ++$i) {
   Start-Sleep -Seconds 1
   $p = Get-Process -Id $client.Id -ErrorAction SilentlyContinue
   if (-not $p) { Write-Output "client EXIT at ${i}s"; break }
   if ($i % 15 -eq 0) { Write-Output "t=${i}s responding=$($p.Responding)" }
}
$p = Get-Process -Id $client.Id -ErrorAction SilentlyContinue
if ($p) { Write-Output "client alive responding=$($p.Responding)" }
