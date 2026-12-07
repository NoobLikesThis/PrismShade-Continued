<#
    Refreshes the test kit at out/launcher/target/release with the binaries the
    build tree just produced.

    That folder is both the launcher's output directory and the kit the launcher
    runs from: the overlay only accepts a controller whose image is injector.exe
    beside it, and the depth supervisor maps PrismShadeDepthStub.dll from the
    same folder.  Refreshing it by hand is what left a 19 Nov stub in place and
    made depth look broken, so the file list here is the documented one
    (docs/re/2026-11-20-mv-shared-depth.md §12h.11 and §12h.12):

        overlay.exe  injector.exe  prismshade-injector.exe  PrismShadeRuntime.dll
        PrismShadeDepthStub.dll (built as graphics_cache.dll)
        PrismShadeProducer.dll   PrismShade.addon   windows-kit.json

    dxgi.dll is ReShade, installed into the kit by its own installer, and is
    never overwritten here.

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
    "dxgi.dll",
    "windows-kit.json"
)

# A kit that used the other overlay name keeps an executable the controller will
# never launch; it is inert, but it is also the first thing anyone double-clicks.
$otherOverlay = if ($overlayName -eq "eurotrucks2.exe") { "overlay.exe" } else { "eurotrucks2.exe" }

# Built under another name.  The stub is the image the depth supervisor maps,
# and it is built as graphics_cache.dll so the mapping reads as a cache file.
$renamed = @(
    @{ Source = "graphics_cache.dll"; Target = "PrismShadeDepthStub.dll" }
)

$fromRelease = @("PrismShadeProducer.dll")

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
foreach ($check in @($overlayName, "injector.exe", "PrismShadeDepthStub.dll", "PrismShade.addon")) {
    $file = Get-Item (Join-Path $destination $check) -ErrorAction SilentlyContinue
    if ($file) { "{0,-26} {1,8}  {2}" -f $file.Name, $file.Length, $file.LastWriteTime } else { "MISSING $check" }
}
