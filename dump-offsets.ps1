# Re-dump the build-durable offsets from whatever client is running.
# -Probe: read-only wrapper scan against the live client instead of a dump.
#         Prints each candidate table with the module every slot points into, so
#         the selection rule can be matched to the build on the bench.
param(
   [int]$ClientPid = 0,
   [string]$OutDir = 'C:\Users\Kai\Windows-prism-shade\offsets-live',
   [switch]$Probe,
   [string]$ClientPath = 'C:\Users\Kai\Downloads\WEAO-LIVE-WindowsPlayer-version-2c6fd5e09aaf4cfa\RobloxPlayerBeta.exe'
)
$ErrorActionPreference = 'Stop'
$root = 'C:\Users\Kai\Windows-prism-shade'
$tool = Join-Path $root 'windows\build-msvc\artifacts\prismshade-injector.exe'
$stub = Join-Path $root 'windows\build-msvc\artifacts\PrismShadeDepthStub.dll'
$launched = $null

if ($ClientPid -eq 0) {
   $client = Get-Process RobloxPlayerBeta -ErrorAction SilentlyContinue |
      Sort-Object StartTime -Descending | Select-Object -First 1
   if ($client) {
      $ClientPid = $client.Id
   } elseif ($Probe) {
      Write-Output "launch client=$ClientPath"
      $launched = Start-Process -FilePath $ClientPath `
         -ArgumentList @('-task', 'StartGame', '-placeId', '920587237') `
         -WorkingDirectory (Split-Path $ClientPath -Parent) -PassThru
      # The wrapper scan needs a realised swapchain and a loaded place.
      Start-Sleep -Seconds 25
      if ($launched.HasExited) { Write-Output 'client-gone-before-probe'; exit 1 }
      $ClientPid = $launched.Id
   } else {
      Write-Output 'no client running'; exit 1
   }
}

if ($Probe) {
   Write-Output "probe pid=$ClientPid"
   $log = Join-Path $root 'offsets-probe.log'
   Remove-Item $log -Force -ErrorAction SilentlyContinue
   $env:PRISMSHADE_WRAPPER_SCAN = '2'
   Remove-Item Env:PRISMSHADE_SCAN_ONLY -ErrorAction SilentlyContinue
   # The injector writes DEBUG lines to stderr; Stop would abort the probe on the
   # first one, so the redirect owns the run instead of the error preference.
   $ErrorActionPreference = 'Continue'
   & $tool manual $ClientPid $stub *> $log
   $probeExit = $LASTEXITCODE
   $ErrorActionPreference = 'Stop'
   Write-Output "probe exit=$probeExit"
   Remove-Item Env:PRISMSHADE_WRAPPER_SCAN -ErrorAction SilentlyContinue
   Get-Content $log -ErrorAction SilentlyContinue |
      Where-Object { $_ -match 'wrapper|present|stamp|client=' } |
      ForEach-Object { "PROBE $_" }
   if ($launched -and -not $launched.HasExited) { Stop-Process -Id $launched.Id -Force }
   exit 0
}

Write-Output "dump pid=$ClientPid out=$OutDir"
Remove-Item $OutDir -Recurse -Force -ErrorAction SilentlyContinue
$run = Start-Process -FilePath $tool -ArgumentList @('dump', "$ClientPid", $OutDir) `
   -NoNewWindow -Wait -PassThru
Write-Output "dump exit=$($run.ExitCode)"
if ($launched -and -not $launched.HasExited) { Stop-Process -Id $launched.Id -Force }
Get-ChildItem $OutDir -ErrorAction SilentlyContinue | ForEach-Object { "FILE $($_.Name) $($_.Length)" }
$text = Join-Path $OutDir 'offsets.json'
if (Test-Path $text) { Get-Content $text | ForEach-Object { "DUMP $_" } }
