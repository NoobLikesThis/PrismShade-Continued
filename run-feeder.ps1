# One session: fresh client, then the host with the producer, polled for liveness.
# The previous run was invalid because the client was already gone when the host
# started; the launch and the host call have to be one step.
param(
   [string]$Client = 'C:\Users\Kai\Downloads\WEAO-LIVE-WindowsPlayer-version-4ea8e85481e34f46\RobloxPlayerBeta.exe',
   [int]$Seconds = 90,
   [switch]$NoProducer,
   [switch]$NoCopy,
   [switch]$NoOm,
   [switch]$Bare
)
$ErrorActionPreference = 'Stop'
$root = 'C:\Users\Kai\Windows-prism-shade'
$temp = [System.IO.Path]::GetTempPath()

foreach ($pattern in @('prismshade-producer-*.txt', 'prismshade-maparg-*.txt',
                       'prismshade-flip-*.txt', 'prismshade-attach-*.txt')) {
   Remove-Item (Join-Path $temp $pattern) -Force -ErrorAction SilentlyContinue
}
# One client at a time: a surviving instance from the previous run makes the
# next launch exit during load, and the host then attaches to a dead pid.
Get-Process RobloxPlayerBeta -ErrorAction SilentlyContinue | Stop-Process -Force
Start-Sleep -Seconds 2
Set-Content -Path (Join-Path $temp 'prismshade-present-feed.flag') -Value '1' -NoNewline
$noCapFlag = Join-Path $temp 'prismshade-present-nocap.flag'
if ($NoCopy) { Set-Content -Path $noCapFlag -Value '1' -NoNewline }
else { Remove-Item $noCapFlag -Force -ErrorAction SilentlyContinue }
$bareFlag = Join-Path $temp 'prismshade-present-bare.flag'
if ($Bare) { Set-Content -Path $bareFlag -Value '1' -NoNewline }
else { Remove-Item $bareFlag -Force -ErrorAction SilentlyContinue }
$noOmFlag = Join-Path $temp 'prismshade-no-om-relay.flag'
if ($NoOm) { Set-Content -Path $noOmFlag -Value '1' -NoNewline }
else { Remove-Item $noOmFlag -Force -ErrorAction SilentlyContinue }

$log = Join-Path $root 'live.log'
Remove-Item $log, "$log.err" -Force -ErrorAction SilentlyContinue

$proc = Start-Process -FilePath $Client -PassThru
Write-Output "client pid=$($proc.Id)"
$deadline = (Get-Date).AddSeconds(45)
while ((Get-Date) -lt $deadline) {
   Start-Sleep -Seconds 2
   if ($proc.HasExited) { Write-Output 'client exited during load'; break }
   $proc.Refresh()
   if ($proc.MainWindowHandle -ne 0) { break }
}
if (-not $proc.HasExited) {
   Start-Sleep -Seconds 8
}

if ($NoProducer) {
   $env:PRISMSHADE_LOAD_PROXY = $null
} else {
   $env:PRISMSHADE_LOAD_PROXY = Join-Path $root 'windows\build-msvc\artifacts\PrismShadeProducer.dll'
}
$env:PRISMSHADE_FEED_ONLY = '1'
$hostProc = Start-Process -FilePath (Join-Path $root 'windows\build-msvc\artifacts\prismshade-injector.exe') `
   -ArgumentList @('external', "$($proc.Id)", '0') -RedirectStandardOutput $log `
   -RedirectStandardError "$log.err" -PassThru -WindowStyle Hidden
Write-Output "host pid=$($hostProc.Id) client=$($proc.Id)"

# A crashed client can sit in its own corpse for a minute or more before the
# process goes away, so process liveness alone measures nothing.  Poll every
# second and report when the window goes and when the process stops responding.
$windowGone = -1
$stalled = -1
$exitedAt = -1
for ($i = 1; $i -le $Seconds; ++$i) {
   Start-Sleep -Seconds 1
   $proc.Refresh()
   if ($proc.HasExited) { $exitedAt = $i; break }
   if ($windowGone -lt 0 -and $proc.MainWindowHandle -eq 0) { $windowGone = $i }
   if ($stalled -lt 0 -and -not $proc.Responding) { $stalled = $i }
}
$clientAlive = -not $proc.HasExited
Write-Output "WINDOW_GONE=$windowGone STALLED=$stalled EXITED=$exitedAt"
Write-Output "CLIENT_ALIVE=$clientAlive after ${Seconds}s"
$crashes = Get-WinEvent -FilterHashtable @{LogName='Application'; Id=1000} -MaxEvents 3 -ErrorAction SilentlyContinue |
   Where-Object { $_.Message -match 'RobloxPlayerBeta' }
foreach ($entry in $crashes) { Write-Output ("WER " + ($entry.Message -split "`n" | Select-Object -First 6 -join ' | ')) }
if (-not $hostProc.HasExited) { $hostProc.Kill(); Write-Output 'host killed' }
else { Write-Output "host exited code=$($hostProc.ExitCode)" }

Get-Content (Join-Path $temp "prismshade-producer-$($proc.Id).txt") -ErrorAction SilentlyContinue |
   Select-Object -Last 15 | ForEach-Object { "TRACE $_" }
Get-Content (Join-Path $temp "prismshade-maparg-$($proc.Id).txt") -ErrorAction SilentlyContinue |
   ForEach-Object { "MAPARG $_" }
Get-Content $log -ErrorAction SilentlyContinue | Select-Object -First 25 | ForEach-Object { "HOST $_" }
