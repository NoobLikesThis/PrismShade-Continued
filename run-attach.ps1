# Attach the feeder host to an already-running client without killing or relaunching it.
param(
   [int]$Seconds = 90,
   [switch]$NoCopy
)
$ErrorActionPreference = 'Stop'
$root = 'C:\Users\Kai\Windows-prism-shade'
$temp = [System.IO.Path]::GetTempPath()

$client = Get-Process RobloxPlayerBeta -ErrorAction SilentlyContinue |
   Sort-Object StartTime | Select-Object -First 1
if (-not $client) { Write-Output 'no client running'; exit 1 }
$pidTarget = $client.Id
Write-Output "attach pid=$pidTarget started=$($client.StartTime)"

foreach ($pattern in @('prismshade-producer-*.txt', 'prismshade-maparg-*.txt',
                       'prismshade-flip-*.txt', 'prismshade-attach-*.txt')) {
   Remove-Item (Join-Path $temp $pattern) -Force -ErrorAction SilentlyContinue
}
Set-Content -Path (Join-Path $temp 'prismshade-present-feed.flag') -Value '1' -NoNewline
$noCapFlag = Join-Path $temp 'prismshade-present-nocap.flag'
if ($NoCopy) { Set-Content -Path $noCapFlag -Value '1' -NoNewline }
else { Remove-Item $noCapFlag -Force -ErrorAction SilentlyContinue }
# Present must not be patched: that route ends the client in three frames.
Set-Content -Path (Join-Path $temp 'prismshade-present-bare.flag') -Value '1' -NoNewline
Remove-Item (Join-Path $temp 'prismshade-om-relay.flag') -Force -ErrorAction SilentlyContinue
Remove-Item (Join-Path $temp 'prismshade-no-om-relay.flag') -Force -ErrorAction SilentlyContinue

$log = Join-Path $root 'live.log'
Remove-Item $log, "$log.err" -Force -ErrorAction SilentlyContinue
$env:PRISMSHADE_LOAD_PROXY = Join-Path $root 'windows\build-msvc\artifacts\PrismShadeProducer.dll'
$env:PRISMSHADE_FEED_ONLY = '1'

$hostPath = Join-Path $root 'windows\build-msvc\artifacts\prismshade-injector.exe'
$hostProc = Start-Process -FilePath $hostPath `
   -ArgumentList @('external', "$pidTarget", '0') -RedirectStandardOutput $log `
   -RedirectStandardError "$log.err" -PassThru -WindowStyle Hidden
Write-Output "host pid=$($hostProc.Id)"

for ($i = 1; $i -le $Seconds; ++$i) {
   Start-Sleep -Seconds 1
   if ($client.HasExited) { Write-Output "client EXIT at ${i}s"; break }
}
Write-Output "client_alive=$(-not $client.HasExited)"

Get-Content (Join-Path $temp "prismshade-producer-$pidTarget.txt") -ErrorAction SilentlyContinue |
   Select-Object -Last 25 | ForEach-Object { "TRACE $_" }
Get-Content $log -ErrorAction SilentlyContinue |
   Where-Object { $_ -match 'om entry|om relay|clear|entry-result|detour-counts|shared|proxy' } |
   Select-Object -First 12 | ForEach-Object { "HOST $_" }
if (-not $hostProc.HasExited) { $hostProc.Kill(); Write-Output 'host killed' }
else { Write-Output "host exited code=$($hostProc.ExitCode)" }
