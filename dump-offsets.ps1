# Re-dump the build-durable offsets from whatever client is running.
param([int]$ClientPid = 0, [string]$OutDir = 'C:\Users\Kai\Windows-prism-shade\offsets-live')
$ErrorActionPreference = 'Stop'
$root = 'C:\Users\Kai\Windows-prism-shade'
if ($ClientPid -eq 0) {
   $client = Get-Process RobloxPlayerBeta -ErrorAction SilentlyContinue |
      Sort-Object StartTime -Descending | Select-Object -First 1
   if (-not $client) { Write-Output 'no client running'; exit 1 }
   $ClientPid = $client.Id
}
Write-Output "dump pid=$ClientPid out=$OutDir"
Remove-Item $OutDir -Recurse -Force -ErrorAction SilentlyContinue
$tool = Join-Path $root 'windows\build-msvc\artifacts\prismshade-injector.exe'
$run = Start-Process -FilePath $tool -ArgumentList @('dump', "$ClientPid", $OutDir) `
   -NoNewWindow -Wait -PassThru
Write-Output "dump exit=$($run.ExitCode)"
Get-ChildItem $OutDir -ErrorAction SilentlyContinue | ForEach-Object { "FILE $($_.Name) $($_.Length)" }
$text = Join-Path $OutDir 'offsets.json'
if (Test-Path $text) { Get-Content $text | ForEach-Object { "DUMP $_" } }
