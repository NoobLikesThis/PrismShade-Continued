param(
   [int]$TargetPid = 0,
   [switch]$Synthetic,
   [switch]$Control
)

$ErrorActionPreference = "Stop"
$runtime = Join-Path $PSScriptRoot "PrismShadeRuntime.dll"
$injector = Join-Path $PSScriptRoot "prismshade-injector.exe"
$viewer = Join-Path $PSScriptRoot "prismshade-depth.exe"
$hostExecutable = Join-Path $PSScriptRoot "prismshade-depth-host.exe"
$logs = Join-Path $PSScriptRoot "logs"
New-Item -ItemType Directory -Force -Path $logs | Out-Null

if ($Control) {
   Start-Transcript -Path (Join-Path $logs "control.txt") -Force | Out-Null
   try {
      & $hostExecutable --self-test
      if ($LASTEXITCODE -ne 0) { throw "Synthetic depth control failed with exit code $LASTEXITCODE" }
   } finally {
      Stop-Transcript | Out-Null
   }
   exit 0
}

$testHost = $null
$started = $false
try {
   if ($Synthetic) {
      $testHost = Start-Process -FilePath $hostExecutable -PassThru
      $TargetPid = $testHost.Id
      Start-Sleep -Milliseconds 500
   }
   if ($TargetPid -eq 0) {
      $targets = @(Get-Process -Name "RobloxPlayerBeta" -ErrorAction SilentlyContinue)
      if ($targets.Count -ne 1) { throw "Supply -TargetPid with the PID of the x64 D3D11 process to test." }
      $TargetPid = $targets[0].Id
   }
   Start-Transcript -Path (Join-Path $logs "test-$TargetPid.txt") -Force | Out-Null
   & $injector start $TargetPid $runtime
   if ($LASTEXITCODE -ne 0) { throw "DLL loading/start failed. The depth viewer was not started." }
   $started = $true
   $depthWindow = Start-Process -FilePath $viewer -ArgumentList @("$TargetPid") -PassThru
   Wait-Process -Id $depthWindow.Id
} finally {
   if ($started) {
      & $injector stop $TargetPid $runtime
      if ($LASTEXITCODE -ne 0) { Write-Warning "Capture stop was not confirmed; close the test process." }
      $runtimeLog = Join-Path $env:TEMP "PrismShadeWindows-$TargetPid.log"
      $viewerLog = Join-Path $PSScriptRoot "depth-viewer-$TargetPid.log"
      foreach ($file in @($runtimeLog, $viewerLog)) {
         if (Test-Path $file) { Copy-Item $file $logs -Force }
      }
   }
   if ($testHost -and -not $testHost.HasExited) { Stop-Process -Id $testHost.Id }
   try { Stop-Transcript | Out-Null } catch { }
}
