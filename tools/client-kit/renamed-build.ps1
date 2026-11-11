<#
    Prepares a copied, renamed client folder so ReShade can be the client's own
    dxgi.dll.

    The stock version folder refuses a foreign dxgi.dll: the loader cannot verify
    it, d3d11.dll never loads, and the process exits.  The reference kit sidesteps
    that by running its own copy of the build with the exe renamed to
    eurotrucks2.exe and RobloxPlayerBeta.dll beside it, so the client's
    version-folder check never sees the pair it objects to.  With ReShade as the
    dxgi.dll in that folder, depth is resolved in-process by ReShade and the
    PrismShade add-on publishes the handle out.  Nothing is mapped, no vtable is
    written, no thread is created.

    Layout produced under <KitDir>\build\:
        eurotrucks2.exe          copy of RobloxPlayerBeta.exe
        RobloxPlayerBeta.dll     untouched, still the client library
        dxgi.dll                 ReShade (from <KitDir>\client\dxgi.dll)
        PrismShade.addon         our publisher
        ReShade.ini              add-on path, effect path, depth definitions
        PrismClientPreset.ini    one technique, so effects are on
        reshade-shaders\...      ReShade.fxh + PrismDepthFeed.fx
        ...everything else copied from the version folder

    -Remove deletes that folder.  Nothing outside the kit is touched.

    Usage:
        powershell -NoProfile -ExecutionPolicy Bypass -File tools/client-kit/renamed-build.ps1
        powershell -NoProfile -ExecutionPolicy Bypass -File tools/client-kit/renamed-build.ps1 -Remove
        powershell -NoProfile -ExecutionPolicy Bypass -File tools/client-kit/renamed-build.ps1 -Version version-4ea8e85481e34f46
#>
param(
    [string]$KitDir = "",
    [string]$Version = "",
    [switch]$Remove,
    [switch]$Force
)

$ErrorActionPreference = "Stop"

# <root>/tools/client-kit -> <root>
$Root = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)
if ([string]::IsNullOrWhiteSpace($KitDir)) {
    $KitDir = Join-Path $Root "out\launcher\target\release"
}

$build = Join-Path $KitDir "build"

if ($Remove) {
    if (Test-Path $build) {
        Remove-Item $build -Recurse -Force
        Write-Host "removed $build"
    } else {
        Write-Host "nothing prepared at $build"
    }
    return
}

$versions = Join-Path $env:LOCALAPPDATA "Roblox\Versions"
if (-not (Test-Path $versions)) { throw "no Roblox versions folder at $versions" }

if ([string]::IsNullOrWhiteSpace($Version)) {
    $source = Get-ChildItem -Path $versions -Directory -Filter "version-*" |
        Where-Object { Test-Path (Join-Path $_.FullName "RobloxPlayerBeta.exe") } |
        Sort-Object LastWriteTime -Descending |
        Select-Object -First 1
    if ($null -eq $source) { throw "no version-* folder carries RobloxPlayerBeta.exe" }
} else {
    $source = Get-Item (Join-Path $versions $Version)
    if (-not (Test-Path (Join-Path $source.FullName "RobloxPlayerBeta.exe"))) {
        throw "$Version has no RobloxPlayerBeta.exe"
    }
}

$client = Join-Path $KitDir "client"
$inputs = @(
    (Join-Path $client "dxgi.dll"),
    (Join-Path $client "PrismShade.addon")
)
foreach ($input in $inputs) {
    if (-not (Test-Path $input)) {
        throw "missing client-side input: $input (run tools/client-kit/install.ps1 first)"
    }
}

if (Test-Path $build) {
    if (-not $Force) {
        throw "$build already exists; pass -Force to replace it or -Remove to delete it"
    }
    Remove-Item $build -Recurse -Force
}

Write-Host "copying $($source.Name) -> $build"
New-Item -ItemType Directory -Force -Path $build | Out-Null
Copy-Item (Join-Path $source.FullName "*") $build -Recurse -Force

$exe = Join-Path $build "RobloxPlayerBeta.exe"
$renamed = Join-Path $build "eurotrucks2.exe"
if (-not (Test-Path (Join-Path $build "RobloxPlayerBeta.dll"))) {
    throw "the copied build has no RobloxPlayerBeta.dll; the renamed client needs it beside the exe"
}
Move-Item $exe $renamed -Force

# ReShade and the add-on, by the names their own loaders look for.
Copy-Item (Join-Path $client "dxgi.dll") (Join-Path $build "dxgi.dll") -Force
Copy-Item (Join-Path $client "PrismShade.addon") (Join-Path $build "PrismShade.addon") -Force

$shaderDir = Join-Path $build "reshade-shaders\Shaders"
New-Item -ItemType Directory -Force -Path $shaderDir | Out-Null
Copy-Item (Join-Path $client "reshade-shaders\Shaders\*") $shaderDir -Force

$preset = @"
Techniques=PrismDepthFeed@PrismDepthFeed.fx
TechniqueSorting=PrismDepthFeed@PrismDepthFeed.fx
"@
Set-Content -Path (Join-Path $build "PrismClientPreset.ini") -Value $preset -Encoding ASCII

# Every path is relative to dxgi.dll, which is this folder.
$ini = @"
[GENERAL]
AddonPath=.\
EffectSearchPaths=.\reshade-shaders\Shaders\**
TextureSearchPaths=.\reshade-shaders\Textures\**
IntermediateCachePath=$env:TEMP\ReShade-renamed
PresetPath=.\PrismClientPreset.ini
PreprocessorDefinitions=RESHADE_DEPTH_INPUT_IS_REVERSED=1,RESHADE_DEPTH_INPUT_IS_UPSIDE_DOWN=0,RESHADE_DEPTH_INPUT_IS_LOGARITHMIC=0
LogLevel=4
NoDebugInfo=1
NoEffectCache=0
PerformanceMode=0
"@
Set-Content -Path (Join-Path $build "ReShade.ini") -Value $ini -Encoding ASCII

Write-Host ""
Write-Host "prepared  $build"
Write-Host "  client   $renamed"
Write-Host "  reshade  $build\dxgi.dll"
Write-Host "  addon    $build\PrismShade.addon"
Write-Host ""
Write-Host "Launch it directly, not through the website (the website starts the stock install):"
Write-Host "  & `"$renamed`" -app"
Write-Host ""
Write-Host "Then start PrismShade.  Evidence that this route is alive:"
Write-Host "  ReShade.log in $build  -> 'Loading add-on from ... PrismShade.addon'"
Write-Host "  depth log              -> EXTERNAL shared size=... or proxy handle"
