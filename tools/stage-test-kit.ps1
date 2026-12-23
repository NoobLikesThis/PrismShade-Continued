<#
    Refreshes the test kit at out/launcher/target/release with the binaries the
    build tree just produced.

    That folder is both the launcher's output directory and the kit the launcher
    runs from: the overlay only accepts a controller whose image is injector.exe
    beside it, and the depth supervisor maps graphics_cache.dll from the
    same folder.  Refreshing it by hand is what left a 19 Nov stub in place and
    made depth look broken, so the file list here is the documented one
    (docs/re/2026-11-20-mv-shared-depth.md §12h.11 and §12h.12):

        overlay.exe  injector.exe  prismshade-injector.exe  PrismShadeRuntime.dll
        graphics_cache.dll  PrismShadeDepthStub.dll (same stub, legacy alias)
        PrismShadeProducer.dll   PrismShade.addon   windows-kit.json

    dxgi.dll is the kit's own proxy, copied from the build output.
    WebView2Loader.dll is copied from the launcher's cargo build output when the
    webview2-com-sys crate has produced it; the loose kit needs it beside the
    launcher executable.

    Usage:
        powershell -NoProfile -ExecutionPolicy Bypass -File tools/stage-test-kit.ps1
#>
param(
    [string]$Destination = "out/launcher/target/release",
    [string]$Build = "out/windows-x64"
)

$ErrorActionPreference = "Stop"
$root = Split-Path $PSScriptRoot -Parent

function Resolve-UnderRoot {
    param([string]$Path)
    if ([System.IO.Path]::IsPathRooted($Path)) { return $Path }
    return (Join-Path $root $Path)
}

$destination = Resolve-UnderRoot $Destination
$build = Resolve-UnderRoot $Build
$artifacts = Join-Path $build "artifacts"

if (-not (Test-Path $artifacts)) {
    throw "No build artifacts at $artifacts. Run: tools/msdev.ps1 windows build"
}
New-Item -ItemType Directory -Force -Path $destination | Out-Null

# The overlay's file name is a build option - it ships as eurotrucks2.exe so the
# NVIDIA app resolves a real game profile and offers its filters - and the
# artifacts folder says which name this build used.
$overlayName = "eurotrucks2.exe"
$kitJson = Join-Path $artifacts "windows-kit.json"
if (Test-Path $kitJson) {
    $overlayName = (Get-Content $kitJson -Raw | ConvertFrom-Json).overlay_executable
}

# Straight copies from the artifacts folder.
$direct = @(
    $overlayName,
    "injector.exe",
    "prismshade-injector.exe",
    "prismshade-depth.exe",
    "prismshade-depth-host.exe",
    "prismshade-render.exe",
    "PrismShadeRuntime.dll",
    "PrismShadeLoaderControl.dll",
    "PrismShadeLoaderReject.dll",
    "PrismShade.addon",
    "PrismShadeEngine.dll",
    "dxgi.dll",
    "windows-kit.json"
)

# A kit that used the other overlay name keeps an executable the controller will
# never launch; it is inert, but it is also the first thing anyone double-clicks.
$otherOverlay = if ($overlayName -eq "eurotrucks2.exe") { "overlay.exe" } else { "eurotrucks2.exe" }

# Built under another name.  The launcher's depth supervisor maps
# graphics_cache.dll (depth.rs STUB), so that exact name must be staged too;
# PrismShadeDepthStub.dll is kept as the legacy alias for older tooling.
$renamed = @(
    @{ Source = "graphics_cache.dll"; Target = "graphics_cache.dll" },
    @{ Source = "graphics_cache.dll"; Target = "PrismShadeDepthStub.dll" }
)

$fromRelease = @("PrismShadeProducer.dll")

# webview2-com-sys emits WebView2Loader.dll under the launcher's cargo target
# directory.  The loose kit runs the launcher in place, so the loader must sit
# beside it.  Both the configured target-dir (out/launcher/target) and a local
# launcher/src-tauri/target are checked.
function Find-WebView2Loader {
    $roots = @(
        (Join-Path $root "out/launcher/target"),
        (Join-Path $root "launcher/src-tauri/target")
    )
    foreach ($targetRoot in $roots) {
        foreach ($config in @("release", "debug")) {
            $buildDir = Join-Path $targetRoot "$config/build"
            if (-not (Test-Path $buildDir)) { continue }
            $found = Get-ChildItem -Path $buildDir -Directory -Filter "webview2-com-sys-*" -ErrorAction SilentlyContinue |
                Sort-Object LastWriteTime -Descending |
                ForEach-Object { Join-Path $_.FullName "out/x64/WebView2Loader.dll" } |
                Where-Object { Test-Path $_ } |
                Select-Object -First 1
            if ($found) { return $found }
        }
    }
    return $null
}

$copied = 0
foreach ($name in $direct) {
    $source = Join-Path $artifacts $name
    if (-not (Test-Path $source)) { Write-Warning "missing from artifacts: $name"; continue }
    Copy-Item $source (Join-Path $destination $name) -Force
    $copied++
}
foreach ($pair in $renamed) {
    $source = Join-Path $artifacts $pair.Source
    if (-not (Test-Path $source)) { Write-Warning "missing from artifacts: $($pair.Source)"; continue }
    Copy-Item $source (Join-Path $destination $pair.Target) -Force
    $copied++
}
foreach ($name in $fromRelease) {
    $source = Join-Path $build "Release/$name"
    if (-not (Test-Path $source)) { Write-Warning "missing from the build tree: $name"; continue }
    Copy-Item $source (Join-Path $destination $name) -Force
    $copied++
}

$webview = Find-WebView2Loader
if ($webview) {
    Copy-Item $webview (Join-Path $destination "WebView2Loader.dll") -Force
    $copied++
} else {
    Write-Warning "WebView2Loader.dll not found under the launcher cargo target; build the launcher first (cargo build / npm run tauri build)"
}

# The kit's MSVC images (the depth host included) link the VC runtime; carry
# the app-local DLLs beside them so a tester machine without the VC++
# redistributable can still start prismshade-injector.exe.
$systemDir = if ($env:WINDIR) { $env:WINDIR } else { $env:SystemRoot }
foreach ($name in @("vcruntime140.dll", "vcruntime140_1.dll", "msvcp140.dll", "msvcp140_1.dll", "msvcp140_2.dll")) {
    $source = Join-Path $systemDir "System32/$name"
    if (-not (Test-Path $source)) { Write-Warning "missing VC runtime DLL: $name"; continue }
    Copy-Item $source (Join-Path $destination $name) -Force
    $copied++
}

# A destination without the depth host or the stub it maps looks staged and
# still never arms depth.  Refuse the incomplete result instead of leaving it
# for a tester to discover.
$depthRequired = @("injector.exe", $overlayName, "prismshade-injector.exe", "graphics_cache.dll")
$missingRequired = @($depthRequired | Where-Object { -not (Test-Path (Join-Path $destination $_)) })
if ($missingRequired.Count -gt 0) {
    throw "staging is missing required depth files: $($missingRequired -join ', ')"
}

Write-Host "staged $copied files into $destination"

# Left behind by an older kit, or by the withdrawn Ansel host.
foreach ($stale in @($otherOverlay, "AnselSDK64.dll", "PrismShadeDepthStub.old.dll")) {
    $path = Join-Path $destination $stale
    if (Test-Path $path) {
        Remove-Item $path -Force
        Write-Host "removed $stale"
    }
}

# The two files whose staleness silently disables depth: the stub publishes no
# bridge when it is the old build, and the producer is not shipped by the
# packaging step.
foreach ($check in @($overlayName, "injector.exe", "prismshade-injector.exe", "prismshade-render.exe", "graphics_cache.dll", "PrismShadeDepthStub.dll", "PrismShadeProducer.dll", "WebView2Loader.dll", "PrismShade.addon")) {
    $file = Get-Item (Join-Path $destination $check) -ErrorAction SilentlyContinue
    if ($file) { "{0,-26} {1,8}  {2}" -f $file.Name, $file.Length, $file.LastWriteTime } else { "MISSING $check" }
}
