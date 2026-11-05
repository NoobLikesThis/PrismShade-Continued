param(
   [ValidateSet("windows")]
   [string]$Command = "windows",
   [ValidateSet("build", "test", "verify", "package", "launcher")]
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

   if ($Action -eq "verify" -or $Action -eq "package" -or $Action -eq "launcher") {
      $python = (Get-Command "python" -ErrorAction Stop).Source
      Invoke-Checked -Executable $python -Arguments @(
         (Join-Path $projectRoot "tools/verify_repository.py"), "--root", $projectRoot
      )
      if ($Action -eq "package") {
         Invoke-Checked -Executable $python -Arguments @(
            (Join-Path $projectRoot "tools/package_windows.py"), "--build", (Join-Path $output "artifacts")
         )
      }
      if ($Action -eq "launcher") {
         $kitFiles = @(
            "injector.exe", "overlay.exe", "PrismShadeRuntime.dll",
            "prismshade-injector.exe", "prismshade-depth.exe", "prismshade-depth-host.exe",
            "PrismShadeLoaderControl.dll", "PrismShadeLoaderReject.dll", "PrismShade.addon"
         )
         $launcherKit = Join-Path $projectRoot "out/launcher-kit"
         New-Item -ItemType Directory -Force -Path $launcherKit | Out-Null
         foreach ($name in $kitFiles) {
            $src = Join-Path $output "artifacts/$name"
            if (Test-Path $src) {
               Copy-Item $src (Join-Path $launcherKit $name) -Force
            } else {
               Write-Warning "Kit file not found, skipping: $name"
            }
         }
         $launcherDir = Join-Path $projectRoot "launcher"
         Invoke-Checked -Executable "npm" -Arguments @("install", "--prefix", $launcherDir)
         Invoke-Checked -Executable "npm" -Arguments @("run", "--prefix", $launcherDir, "build")
         Invoke-Checked -Executable "npm" -Arguments @("run", "--prefix", $launcherDir, "tauri", "--", "build")
         Write-Host "Launcher installer: $launcherDir/src-tauri/target/release/bundle/nsis/"
      }
   }
} finally {
   Stop-Transcript | Out-Null
}
