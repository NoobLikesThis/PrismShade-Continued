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
            "injector.exe", "PrismShadeRuntime.dll",
            "prismshade-injector.exe", "prismshade-depth.exe", "prismshade-depth-host.exe",
            "PrismShadeLoaderControl.dll", "PrismShadeLoaderReject.dll", "PrismShade.addon",
            "PrismShadeEngine.dll", "PrismShadeDepthStub.dll", "graphics_cache.dll", "PrismShadeProducer.dll"
         )
         # The overlay's file name is a build option; the artifacts folder says
         # which one this build used.
         $kitJson = Join-Path $output "artifacts/windows-kit.json"
         $overlayName = if (Test-Path $kitJson) {
            (Get-Content $kitJson -Raw | ConvertFrom-Json).overlay_executable
         } else {
            "eurotrucks2.exe"
         }
         $kitFiles = @($overlayName) + $kitFiles
         $launcherKit = Join-Path $projectRoot "out/launcher-kit"
         New-Item -ItemType Directory -Force -Path $launcherKit | Out-Null
         foreach ($name in $kitFiles) {
            $src = Join-Path $output "artifacts/$name"
            if (-not (Test-Path $src)) { $src = Join-Path $output "Release/$name" }
            if (Test-Path $src) {
               Copy-Item $src (Join-Path $launcherKit $name) -Force
            } else {
               Write-Warning "Kit file not found, skipping: $name"
            }
         }
         # The depth supervisor maps graphics_cache.dll (depth.rs STUB), which is
         # built under that name in artifacts.  PrismShadeDepthStub.dll is kept
         # as the legacy alias.  Shipping only the alias left the mapped name
         # stale or absent in the kit.
         $stub = Join-Path $output "artifacts/graphics_cache.dll"
         if (Test-Path $stub) {
            Copy-Item $stub (Join-Path $launcherKit "graphics_cache.dll") -Force
            Copy-Item $stub (Join-Path $launcherKit "PrismShadeDepthStub.dll") -Force
         } else {
            Write-Warning "graphics_cache.dll was not built; the kit has no depth stub"
         }
         $launcherDir = Join-Path $projectRoot "launcher"
         Invoke-Checked -Executable "npm" -Arguments @("install", "--prefix", $launcherDir)
         Invoke-Checked -Executable "npm" -Arguments @("run", "--prefix", $launcherDir, "build")
         Invoke-Checked -Executable "npm" -Arguments @("run", "--prefix", $launcherDir, "tauri", "--", "build")
         # webview2-com-sys emits WebView2Loader.dll under the launcher cargo
         # target directory; the loose kit needs it beside the launcher exe.
         $webview = $null
         foreach ($targetRoot in @(
            (Join-Path $projectRoot "out/launcher/target"),
            (Join-Path $projectRoot "launcher/src-tauri/target")
         )) {
            foreach ($config in @("release", "debug")) {
               $buildDir = Join-Path $targetRoot "$config/build"
               if (-not (Test-Path $buildDir)) { continue }
               if (-not $webview) {
                  $webview = Get-ChildItem -Path $buildDir -Directory -Filter "webview2-com-sys-*" -ErrorAction SilentlyContinue |
                     Sort-Object LastWriteTime -Descending |
                     ForEach-Object { Join-Path $_.FullName "out/x64/WebView2Loader.dll" } |
                     Where-Object { Test-Path $_ } |
                     Select-Object -First 1
               }
            }
         }
         if ($webview) {
            Copy-Item $webview (Join-Path $launcherKit "WebView2Loader.dll") -Force
         } else {
            Write-Warning "WebView2Loader.dll not found under the launcher cargo target; the loose kit has no WebView2 loader"
         }
         Write-Host "Launcher installer: $launcherDir/src-tauri/target/release/bundle/nsis/"
      }
   }
} finally {
   Stop-Transcript | Out-Null
}
