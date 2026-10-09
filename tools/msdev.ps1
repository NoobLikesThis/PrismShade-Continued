param(
   [ValidateSet("windows")]
   [string]$Command = "windows",
   [ValidateSet("build", "test", "verify", "package")]
   [string]$Action = "verify",
   [switch]$Nvidia
)

$ErrorActionPreference = "Stop"
$projectRoot = Split-Path $PSScriptRoot -Parent
$output = Join-Path $projectRoot "out/windows-x64"
$overlayName = "overlay.exe"
if ($Nvidia) {
   $output = Join-Path $projectRoot "out/windows-x64-nvidia"
   $overlayName = "eurotrucks2.exe"
}

function Invoke-Checked {
   param([string]$Executable, [string[]]$Arguments)
   & $Executable @Arguments
   if ($LASTEXITCODE -ne 0) {
      throw "$Executable failed with exit code $LASTEXITCODE"
   }
}

New-Item -ItemType Directory -Force -Path $output | Out-Null
Start-Transcript -Path (Join-Path $output "verification.txt") -Force | Out-Null

try {
   Invoke-Checked -Executable "cmake" -Arguments @(
      "-S", (Join-Path $projectRoot "windows"), "-B", $output,
      "-G", "Visual Studio 17 2022", "-A", "x64", "-DBUILD_TESTING=ON",
      "-DPRISMSHADE_WINDOWS_OVERLAY_NAME=$overlayName"
   )
   Invoke-Checked -Executable "cmake" -Arguments @("--build", $output, "--config", "Release", "--parallel")

   if ($Action -ne "build") {
      Invoke-Checked -Executable "ctest" -Arguments @("--test-dir", $output, "-C", "Release", "--output-on-failure")
   }

   if ($Action -eq "verify" -or $Action -eq "package") {
      $python = (Get-Command "python" -ErrorAction Stop).Source
      Invoke-Checked -Executable $python -Arguments @(
         (Join-Path $projectRoot "tools/verify_repository.py"), "--root", $projectRoot
      )
      if ($Action -eq "package") {
         Invoke-Checked -Executable $python -Arguments @(
            (Join-Path $projectRoot "tools/package_windows.py"), "--build", (Join-Path $output "artifacts")
         )
      }
   }
} finally {
   Stop-Transcript | Out-Null
}
