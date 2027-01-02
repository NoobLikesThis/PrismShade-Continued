# Attach the feeder host to an already-running client without killing or relaunching it.
param(
   [int]$Seconds = 90,
   [switch]$NoCopy,
   [switch]$MapOnly,
   [switch]$Launch,
   [switch]$Silent,
   [switch]$Canary,
   [int]$RestoreMs = 0,
   [switch]$CodePatch,
   [switch]$VTableSlot,
   [switch]$ScanContext,
   [switch]$Probe,
   [int]$Rehunt = 0,
   [int]$ArmBreak = 0,
   [switch]$OverlayRun,
   [int]$IdleMs = 0,
   [int]$Cycles = 1
)
$ErrorActionPreference = 'Stop'
$root = 'C:\Users\Kai\Windows-prism-shade'
$temp = [System.IO.Path]::GetTempPath()

if ($Launch) {
   # Own the process handle: ExitCode is only readable while the object that
   # started it is alive, and a client that dies silently still owes an exit code.
   Get-Process RobloxPlayerBeta -ErrorAction SilentlyContinue | Stop-Process -Force
   Start-Sleep -Seconds 3
   Start-Process 'roblox://experiences/start?placeId=920587237'
   $deadline = (Get-Date).AddSeconds(45)
   while ((Get-Date) -lt $deadline) {
      Start-Sleep -Seconds 2
      $client = Get-Process RobloxPlayerBeta -ErrorAction SilentlyContinue |
         Sort-Object StartTime | Select-Object -First 1
      if ($client) { break }
   }
   Start-Sleep -Seconds 20
}
$pidTarget = $client.Id
Write-Output "attach pid=$pidTarget started=$($client.StartTime)"

foreach ($pattern in @('dazed-producer-*.txt', 'dazed-maparg-*.txt',
                       'dazed-flip-*.txt', 'dazed-attach-*.txt')) {
   Remove-Item (Join-Path $temp $pattern) -Force -ErrorAction SilentlyContinue
}
Set-Content -Path (Join-Path $temp 'dazed-present-feed.flag') -Value '1' -NoNewline
$noCapFlag = Join-Path $temp 'dazed-present-nocap.flag'
if ($NoCopy) { Set-Content -Path $noCapFlag -Value '1' -NoNewline }
else { Remove-Item $noCapFlag -Force -ErrorAction SilentlyContinue }
# Present must not be patched: that route ends the client in three frames.
Set-Content -Path (Join-Path $temp 'dazed-present-bare.flag') -Value '1' -NoNewline
Remove-Item (Join-Path $temp 'dazed-om-relay.flag') -Force -ErrorAction SilentlyContinue
Remove-Item (Join-Path $temp 'dazed-no-om-relay.flag') -Force -ErrorAction SilentlyContinue
if ($ScanContext) { $env:DAZED_SCAN_CONTEXT = '1' } else { Remove-Item Env:DAZED_SCAN_CONTEXT -ErrorAction SilentlyContinue }
if ($ArmBreak -gt 0) { Set-Content -Path (Join-Path $temp 'dazed-break-late.flag') -Value '1' -NoNewline }
else { Remove-Item (Join-Path $temp 'dazed-break-late.flag') -Force -ErrorAction SilentlyContinue }
if ($Rehunt -gt 0) { Set-Content -Path (Join-Path $temp 'dazed-rehunt.flag') -Value '1' -NoNewline }
else { Remove-Item (Join-Path $temp 'dazed-rehunt.flag') -Force -ErrorAction SilentlyContinue }
if ($Probe) { Set-Content -Path (Join-Path $temp 'dazed-probe.flag') -Value '1' -NoNewline }
else { Remove-Item (Join-Path $temp 'dazed-probe.flag') -Force -ErrorAction SilentlyContinue }
if ($VTableSlot) { Set-Content -Path (Join-Path $temp 'dazed-vtable-slot.flag') -Value '1' -NoNewline }
else { Remove-Item (Join-Path $temp 'dazed-vtable-slot.flag') -Force -ErrorAction SilentlyContinue }
if ($CodePatch) { Set-Content -Path (Join-Path $temp 'dazed-code-patch.flag') -Value '1' -NoNewline }
else { Remove-Item (Join-Path $temp 'dazed-code-patch.flag') -Force -ErrorAction SilentlyContinue }
if ($Canary) { Set-Content -Path (Join-Path $temp 'dazed-canary.flag') -Value '1' -NoNewline }
else { Remove-Item (Join-Path $temp 'dazed-canary.flag') -Force -ErrorAction SilentlyContinue }
if ($Silent) { Set-Content -Path (Join-Path $temp 'dazed-silent.flag') -Value '1' -NoNewline }
else { Remove-Item (Join-Path $temp 'dazed-silent.flag') -Force -ErrorAction SilentlyContinue }
if ($MapOnly) { Set-Content -Path (Join-Path $temp 'dazed-map-only.flag') -Value '1' -NoNewline }
else { Remove-Item (Join-Path $temp 'dazed-map-only.flag') -Force -ErrorAction SilentlyContinue }

$log = Join-Path $root 'live.log'
Remove-Item $log, "$log.err" -Force -ErrorAction SilentlyContinue
$env:DAZED_LOAD_PROXY = Join-Path $root 'windows\build-msvc\artifacts\DazedProducer.dll'
$env:DAZED_FEED_ONLY = '1'
if ($IdleMs -gt 0) { $env:DAZED_CYCLE_IDLE_MS = "$IdleMs" }
else { Remove-Item Env:DAZED_CYCLE_IDLE_MS -ErrorAction SilentlyContinue }
$env:DAZED_CYCLES = "$Cycles"
if ($RestoreMs -gt 0) { $env:DAZED_RESTORE_MS = "$RestoreMs" }
else { Remove-Item Env:DAZED_RESTORE_MS -ErrorAction SilentlyContinue }

$hostPath = Join-Path $root 'windows\build-msvc\artifacts\dazed-injector.exe'
$hostProc = Start-Process -FilePath $hostPath `
   -ArgumentList @('external', "$pidTarget", '0') -RedirectStandardOutput $log `
   -RedirectStandardError "$log.err" -PassThru -WindowStyle Hidden
Write-Output "host pid=$($hostProc.Id)"
if ($Rehunt -gt 0) {
   $injector = Join-Path $root 'windows\build-msvc\artifacts\dazed-injector.exe'
   Start-Process -FilePath $injector -ArgumentList @('rehunt', "$pidTarget", "$Rehunt") `
      -RedirectStandardOutput (Join-Path $root 'rehunt.log') `
      -RedirectStandardError (Join-Path $root 'rehunt.err') -NoNewWindow
}

if ($ArmBreak -gt 0) {
   $injector = Join-Path $root 'windows\build-msvc\artifacts\dazed-injector.exe'
   Start-Process -FilePath $injector -ArgumentList @('arm', "$pidTarget", "$ArmBreak") `
      -RedirectStandardOutput (Join-Path $root 'arm.log') `
      -RedirectStandardError (Join-Path $root 'arm.err') -NoNewWindow
}

if ($OverlayRun) {
   Start-Process -FilePath (Join-Path $root 'windows\build-msvc\artifacts\overlay.exe') `
      -RedirectStandardOutput (Join-Path $root 'overlay.log') `
      -RedirectStandardError (Join-Path $root 'overlay.err') -PassThru | Out-Null
}

for ($i = 1; $i -le $Seconds; ++$i) {
   Start-Sleep -Seconds 1
   if ($client.HasExited) { Write-Output "client EXIT at ${i}s"; break }
}
Write-Output "client_alive=$(-not $client.HasExited)"
if ($client.HasExited) {
   try {
      $code = $client.ExitCode
      Write-Output ("client_exit=" + $code + " hex=0x" + ('{0:X8}' -f $code))
   } catch { Write-Output ("client_exit=unavailable " + $_.Exception.Message) }
}

Get-Content (Join-Path $temp "dazed-producer-$pidTarget.txt") -ErrorAction SilentlyContinue |
   Select-Object -Last 25 | ForEach-Object { "TRACE $_" }
Get-Content $log -ErrorAction SilentlyContinue |
   Where-Object { $_ -match 'EXTERNAL|sequence|proxy|points=' } |
   Select-Object -Last 14 | ForEach-Object { "HOST $_" }
if (-not $hostProc.HasExited) { $hostProc.Kill(); Write-Output 'host killed' }
else { Write-Output "host exited code=$($hostProc.ExitCode)" }
