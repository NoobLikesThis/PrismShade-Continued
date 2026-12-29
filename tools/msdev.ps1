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

function Test-IsElevated {
   $identity = [Security.Principal.WindowsIdentity]::GetCurrent()
   $principal = New-Object Security.Principal.WindowsPrincipal($identity)
   return $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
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
      $ctest = @("--test-dir", $output, "-C", "Release", "--output-on-failure")
      if (-not (Test-IsElevated)) {
         # These control entries launch the elevated injector/controller and return
         # Win32 error 740 (ERROR_ELEVATION_REQUIRED) from a normal shell.
         $ctest += @("-E", "^prismshade_windows_(gpu|automatic|observation|manual|capture_preflight|loader|restricted_loader|window_capture)_control$")
         Write-Host "Not elevated: skipping control tests that require an administrator shell."
      }
      Invoke-Checked -Executable "ctest" -Arguments $ctest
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
            "overlay.exe"
         }
         $kitFiles = @($overlayName) + $kitFiles
         $launcherKit = Join-Path $projectRoot "out/launcher-kit"
         if (Test-Path $launcherKit) { Remove-Item $launcherKit -Recurse -Force }
         New-Item -ItemType Directory -Force -Path $launcherKit | Out-Null
         foreach ($name in $kitFiles) {
            $src = Join-Path $output "artifacts/$name"
            if (-not (Test-Path $src)) { $src = Join-Path $output "Release/$name" }
            if (-not (Test-Path $src)) { throw "kit file was not built: $name" }
            Copy-Item $src (Join-Path $launcherKit $name) -Force
         }
         # Copy the engine config, starter effects, fonts, licenses and icon.
         Copy-Item (Join-Path $projectRoot "windows/assets/*") $launcherKit -Recurse -Force
         Copy-Item (Join-Path $projectRoot "LICENSE") (Join-Path $launcherKit "LICENSE") -Force
         Copy-Item (Join-Path $projectRoot "THIRD-PARTY-NOTICES.md") (Join-Path $launcherKit "THIRD-PARTY-NOTICES.md") -Force
         # The kit's MSVC binaries need the VC++ runtime; carry it beside them so a
         # fresh machine needs no separate redistributable.
         foreach ($runtime in @("vcruntime140.dll", "vcruntime140_1.dll", "msvcp140.dll", "msvcp140_1.dll", "msvcp140_2.dll")) {
            $runtimePath = Join-Path $env:WINDIR "System32/$runtime"
            if (-not (Test-Path $runtimePath)) { throw "missing VC runtime DLL: $runtime (install the VC++ redistributable)" }
            Copy-Item $runtimePath (Join-Path $launcherKit $runtime) -Force
         }
         $launcherDir = Join-Path $projectRoot "launcher"
         Invoke-Checked -Executable "npm" -Arguments @("install", "--prefix", $launcherDir)
         Invoke-Checked -Executable "npm" -Arguments @("run", "--prefix", $launcherDir, "build")
         Invoke-Checked -Executable "npm" -Arguments @("run", "--prefix", $launcherDir, "tauri", "--", "build")
         # webview2-com-sys emits WebView2Loader.dll under the launcher cargo target.
         $webview = $null
         foreach ($targetRoot in @(
            (Join-Path $projectRoot "out/launcher/target"),
            (Join-Path $launcherDir "src-tauri/target")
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

         $builtLauncher = Join-Path $projectRoot "out/launcher/target/release/PrismShade.exe"
         if (-not (Test-Path $builtLauncher)) {
            $builtLauncher = Join-Path $projectRoot "out/launcher/target/release/prismshade-windows-launcher.exe"
         }
         if (-not (Test-Path $builtLauncher)) { throw "the Tauri launcher executable was not produced" }

         # Pack the kit as a plain zip and embed it as a .pskit section for a single
         # self-contained PrismShade.exe. The loose kit stays available beside it.
         $kitZip = Join-Path $projectRoot "out/kit.zip"
         if (Test-Path $kitZip) { Remove-Item $kitZip -Force }
         Add-Type -AssemblyName System.IO.Compression.FileSystem
         [System.IO.Compression.ZipFile]::CreateFromDirectory($launcherKit, $kitZip,
            [System.IO.Compression.CompressionLevel]::Optimal, $false)
         $singleExe = Join-Path $projectRoot "out/PrismShade.exe"
         if (Test-Path $singleExe) { Remove-Item $singleExe -Force }
         Invoke-Python @((Join-Path $projectRoot "tools/embed_payload.py"), $builtLauncher, $kitZip, $singleExe)
         Remove-Item $kitZip -Force -ErrorAction SilentlyContinue
         Copy-Item $builtLauncher (Join-Path $launcherKit "PrismShade.exe") -Force

         Invoke-Python @((Join-Path $projectRoot "tools/verify_distribution.py"), $launcherKit,
            "--build-id", "local-$(Get-Date -Format yyyyMMddHHmmss)",
            "--manifest", (Join-Path $projectRoot "out/kit-manifest.json"))

         Write-Host "Loose launcher + kit: $launcherKit"
         Write-Host "Single-file launcher: $singleExe"
         Write-Host "Tauri installer: $(Join-Path $projectRoot 'out/launcher/target/release/bundle/nsis/')"
      }
   }
} finally {
   Stop-Transcript | Out-Null
}
