<#
Hardened release build for the shipped Windows binaries.

Every target is rebuilt with whole-program optimisation (/GL + /LTCG), which
inlines across translation units and drops the function/branch structure a
reader would otherwise recover from the object layout.  No PDB is produced, the
Rich header and CodeView records are scrubbed afterwards, and the result is
verified: the script fails if any toolchain or build-machine identifier is still
present in an installed binary.

    ./tools/harden/build.ps1                 # build, scrub, install into the kit
    ./tools/harden/build.ps1 -SkipInstall    # build and scrub only

The dev build (windows/build-msvc) is untouched; this uses its own build tree
(windows/build-hardened) with the same generator.
#>
param(
    [string]$Configuration = 'Release',
    [switch]$SkipInstall
)

$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)
$source = Join-Path $root 'windows'
$devBuild = Join-Path $source 'build-msvc'
$build = Join-Path $source 'build-hardened'
$kit = Join-Path $root 'out\launcher\target\release'

$cache = Join-Path $devBuild 'CMakeCache.txt'
if (-not (Test-Path $cache)) { throw "run the normal build once first: $cache not found" }
$generator = (Select-String -Path $cache -Pattern '^CMAKE_GENERATOR:INTERNAL=(.+)$' | Select-Object -First 1).Matches.Groups[1].Value.Trim()
if (-not $generator) { throw 'could not read CMAKE_GENERATOR from the dev build cache' }

if (-not (Test-Path (Join-Path $build 'CMakeCache.txt'))) {
    & cmake -S $source -B $build -G $generator -A x64 -DPRISMSHADE_HARDENED=ON -DBUILD_TESTING=OFF
    if ($LASTEXITCODE -ne 0) { throw 'configure failed' }
}

# Everything that ships in the kit.  The test fixtures are not built here.
# Shipped binaries plus the fixtures the self-tests spawn (the loader control
# DLLs and the depth host are not shipped, so they are built but not scrubbed).
$targets = @('PrismShadeRuntime', 'injector', 'overlay', 'PrismShadeAddon',
             'PrismShadeLoaderControl', 'PrismShadeLoaderReject', 'prismshade-injector',
             'prismshade-depth-host', 'PrismShadeDepthStub', 'prismshade-render')
& cmake --build $build --config $Configuration --target @targets
if ($LASTEXITCODE -ne 0) { throw 'build failed' }

$artifacts = Join-Path $build 'artifacts'
$shipped = @(
    'PrismShadeRuntime.dll',
    'injector.exe',
    'overlay.exe',
    'PrismShade.addon',
    # The launcher runs the depth host itself, so it belongs in the kit.
    'prismshade-injector.exe',
    # The offline renderer the Captures page runs from the kit.
    'prismshade-render.exe',
    # The producer the external host maps into the client for real depth.
    'PrismShadeDepthStub.dll'
) | ForEach-Object { Join-Path $artifacts $_ }

$scrub = Join-Path $PSScriptRoot 'pe_scrub.py'
# The previous run left the payload sealed; recover it before scrubbing.
& python (Join-Path $PSScriptRoot 'seal.py') --unseal (Join-Path $artifacts 'PrismShadeRuntime.dll') --output (Join-Path $artifacts 'PrismShadeRuntime.dll')
if ($LASTEXITCODE -ne 0) { throw 'unseal before scrub failed' }

& python $scrub --scrub @shipped
if ($LASTEXITCODE -ne 0) { throw 'scrub failed' }

& python $scrub --verify @shipped
if ($LASTEXITCODE -ne 0) { throw 'a shipped binary still carries a toolchain or build-machine identifier' }

# Seal the payload last: the file that ships is no longer a PE, so nothing on
# disk exposes its sections, its strings or its export names.  The loader
# unseals it in memory (windows/loaders/MSSeal.h) with the key committed at
# tools/harden/keys/runtime.key, which is how it can always be recovered:
#   python tools/harden/seal.py --unseal PrismShadeRuntime.dll
$seal = Join-Path $PSScriptRoot 'seal.py'
$runtime = Join-Path $artifacts 'PrismShadeRuntime.dll'
& python $seal --seal $runtime
if ($LASTEXITCODE -ne 0) { throw 'seal failed' }

$head = [System.IO.File]::ReadAllBytes($runtime)[0..3]
if ([System.Text.Encoding]::ASCII.GetString($head) -ne 'PSLD') { throw 'payload is not sealed' }
Write-Host 'payload sealed (PSLD)'

if (-not $SkipInstall) {
    foreach ($file in $shipped) {
        Copy-Item $file (Join-Path $kit (Split-Path -Leaf $file)) -Force
    }
    Write-Host "installed into $kit"
}
Write-Host 'hardened build verified clean'
