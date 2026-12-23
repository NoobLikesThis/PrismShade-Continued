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

# The docs use `py -3`; `python` can be a Windows Store alias that refuses to run.
$pythonExe = "python"
$pythonArgs = @()
if (Get-Command "py" -ErrorAction SilentlyContinue) {
   $pythonExe = "py"
   $pythonArgs = @("-3")
} elseif (-not (Get-Command "python" -ErrorAction SilentlyContinue)) {
   throw "no Python interpreter found (py -3 or python)"
}

function Invoke-Python {
   param([string[]]$Arguments)
   Invoke-Checked -Executable $pythonExe -Arguments ($pythonArgs + $Arguments)
}

New-Item -ItemType Directory -Force -Path $output | Out-Null
Start-Transcript -Path (Join-Path $output "verification.txt") -Force | Out-Null

try {
   $configure = @(
      "-S", (Join-Path $projectRoot "windows"), "-B", $output,
      "-DBUILD_TESTING=ON", "-DPRISMSHADE_WINDOWS_OVERLAY_NAME=$overlayName"
   )
   # An existing cache already chose its generator; a fresh folder takes the newest
   # Visual Studio CMake knows about, and falls back to CMake's own default.
   if (-not (Test-Path (Join-Path $output "CMakeCache.txt"))) {
      $generators = (& cmake --help) -join "`n"
      foreach ($candidate in @("Visual Studio 18 2026", "Visual Studio 17 2022")) {
         if ($generators -match [regex]::Escape($candidate)) {
            $configure += @("-G", $candidate, "-A", "x64")
            break
         }
      }
   }
   Invoke-Checked -Executable "cmake" -Arguments $configure
   Invoke-Checked -Executable "cmake" -Arguments @("--build", $output, "--config", "Release", "--parallel")

   if ($Action -ne "build") {
      Invoke-Checked -Executable "ctest" -Arguments @("--test-dir", $output, "-C", "Release", "--output-on-failure")
   }

   if ($Action -eq "verify" -or $Action -eq "package" -or $Action -eq "launcher") {
      Invoke-Python @((Join-Path $projectRoot "tools/verify_repository.py"), "--root", $projectRoot)
      if ($Action -eq "verify") {
         # The distribution verifier's own regression suite; nothing else runs it.
         Invoke-Python @((Join-Path $projectRoot "tools/test_distribution.py"))
      }
      if ($Action -eq "package") {
         Invoke-Python @(
            (Join-Path $projectRoot "tools/package_windows.py"), "--build", (Join-Path $output "artifacts")
         )
      }
      if ($Action -eq "launcher") {
         $kitFiles = @(
            "injector.exe", "PrismShadeRuntime.dll",
            "prismshade-render.exe", "prismshade-injector.exe", "prismshade-depth.exe", "prismshade-depth-host.exe",
            "PrismShadeLoaderControl.dll", "PrismShadeLoaderReject.dll", "PrismShade.addon",
            "PrismShadeEngine.dll", "PrismShadeDepthStub.dll", "graphics_cache.dll", "PrismShadeProducer.dll",
            "dxgi.dll"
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
            # An incomplete launcher kit is how build-spoofed used to ship a payload
            # with no runtime or proxy; it now fails here instead of downstream.
            if (-not (Test-Path $src)) { throw "kit file was not built: $name" }
            Copy-Item $src (Join-Path $launcherKit $name) -Force
         }
         # The depth supervisor maps graphics_cache.dll (depth.rs STUB), which is
         # built under that name in artifacts.  PrismShadeDepthStub.dll is kept
         # as the legacy alias.  Shipping only the alias left the mapped name
         # stale or absent in the kit.
         $stub = Join-Path $output "artifacts/graphics_cache.dll"
         if (-not (Test-Path $stub)) { throw "graphics_cache.dll was not built; the kit has no depth stub" }
         Copy-Item $stub (Join-Path $launcherKit "graphics_cache.dll") -Force
         Copy-Item $stub (Join-Path $launcherKit "PrismShadeDepthStub.dll") -Force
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
         if (-not $webview) { throw "WebView2Loader.dll not found under the launcher cargo target; the loose kit has no WebView2 loader" }
         Copy-Item $webview (Join-Path $launcherKit "WebView2Loader.dll") -Force
         Write-Host "Launcher installer: $launcherDir/src-tauri/target/release/bundle/nsis/"
      }
   }
} finally {
   Stop-Transcript | Out-Null
}
