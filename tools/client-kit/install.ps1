<#
    Stages the client side of the add-on depth route inside the kit.

    ReShade is NOT copied into the Roblox folder.  A foreign dxgi.dll beside
    RobloxPlayerBeta.exe is refused by the client's loader (it fails to load
    d3d11.dll and the process exits), so the kit's copy is loaded into the
    client process as an ordinary module by the injector instead, which is the
    shape Maxey's Visuals uses.

    Layout produced: <kit>\client\
        dxgi.dll                 ReShade 6.8, the depth resolver
        ReShade.ini              add-on path, effect path, preset, depth copies
        PrismClientPreset.ini    enables one technique: PrismDepthFeed
        PrismShade.addon         our add-on, publisher of the shared surface
        reshade-shaders\Shaders\ReShade.fxh
        reshade-shaders\Shaders\PrismDepthFeed.fx

    -Remove deletes that folder.  Nothing outside the kit is touched.

    Usage:
        powershell -NoProfile -ExecutionPolicy Bypass -File tools/client-kit/install.ps1
        powershell -NoProfile -ExecutionPolicy Bypass -File tools/client-kit/install.ps1 -Remove
#>
param(
    [string]$KitDir = "",
    [switch]$Remove
)

$ErrorActionPreference = "Stop"

# <root>/tools/client-kit -> <root>
$Root = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)
if ([string]::IsNullOrWhiteSpace($KitDir)) {
    $KitDir = Join-Path $Root "out\launcher\target\release"
}

$stage = Join-Path $KitDir "client"

if ($Remove) {
    if (Test-Path $stage) {
        Remove-Item $stage -Recurse -Force
        Write-Host "removed $stage"
    } else {
        Write-Host "nothing staged at $stage"
    }
    return
}

$reshadeSource = Join-Path $KitDir "dxgi.dll"
$addonSource = Join-Path $KitDir "PrismShade.addon"
$fxhSource = Join-Path $KitDir "reshade-shaders\Shaders\ReShade.fxh"
$feedSource = Join-Path $Root "windows\assets\reshade-shaders\Shaders\PrismDepthFeed.fx"

foreach ($source in @($reshadeSource, $addonSource, $fxhSource, $feedSource)) {
    if (-not (Test-Path $source)) { throw "missing build input: $source" }
}

$shaderDir = Join-Path $stage "reshade-shaders\Shaders"
New-Item -ItemType Directory -Force -Path $shaderDir | Out-Null

# Named dxgi.dll on purpose: that is the one name this has ever loaded under
# (the 20:17 run wrote a ReShade log from the temp copy), and MV stages ReShade
# in its own folder under the same name.  The host loads it by full path and
# then checks that the module at that path is the one that appeared, so the
# system dxgi winning is reported instead of mistaken for success.
Remove-Item (Join-Path $stage "PrismShadeReShade.dll") -Force -ErrorAction SilentlyContinue
Copy-Item $reshadeSource (Join-Path $stage "dxgi.dll") -Force
Copy-Item $addonSource  (Join-Path $stage "PrismShade.addon") -Force
Copy-Item $fxhSource    (Join-Path $shaderDir "ReShade.fxh") -Force
Copy-Item $feedSource   (Join-Path $shaderDir "PrismDepthFeed.fx") -Force

$preset = @"
Techniques=PrismDepthFeed@PrismDepthFeed.fx
TechniqueSorting=PrismDepthFeed@PrismDepthFeed.fx
"@
Set-Content -Path (Join-Path $stage "PrismClientPreset.ini") -Value $preset -Encoding ASCII

# Paths are relative to the ReShade DLL, which is this folder.
$ini = @"
[GENERAL]
AddonPath=.\
EffectSearchPaths=.\reshade-shaders\Shaders\**
TextureSearchPaths=.\reshade-shaders\Textures\**
IntermediateCachePath=$env:TEMP\ReShade-client
PresetPath=.\PrismClientPreset.ini
PreprocessorDefinitions=RESHADE_DEPTH_INPUT_IS_REVERSED=1,RESHADE_DEPTH_INPUT_IS_UPSIDE_DOWN=0,RESHADE_DEPTH_INPUT_IS_LOGARITHMIC=0
LogLevel=4
NoDebugInfo=1
NoEffectCache=0
PerformanceMode=0
SkipLoadingDisabledEffects=1

[INPUT]
KeyOverlay=36,0,0,0
InputProcessing=2
ForceShortcutModifiers=1

[DEPTH]
DepthCopyBeforeClears=1
DepthCopyAtClearIndex=0
DepthCopyBeforeFullscreenDraws=0
UseAspectRatioHeuristics=1

[OVERLAY]
TutorialProgress=4
"@
Set-Content -Path (Join-Path $stage "ReShade.ini") -Value $ini -Encoding ASCII

Write-Host "staged into $stage"
Get-ChildItem $stage -Recurse -File | Select-Object FullName, Length | Format-Table -AutoSize
