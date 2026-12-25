<#
    Builds the spoofed distribution: one folder, out/spoofed, holding one
    PrismShade.exe that carries the whole kit inside itself.

    What "spoofed" means here, exactly:

      * the overlay and the controller are compiled with PRISMSHADE_SPOOF, so they
        refuse a debugger before doing anything, ask the OS to hide their thread
        from debug events, clear the kernel debug registers, and wipe their own PE
        headers from memory once the loader is done with them;
      * every image in the kit has its debug directory, Rich header, build
        timestamp and PDB path scrubbed (tools/pe_scrub.py);
      * the kit travels zipped inside the launcher's own image in a .pskit section
        and is unpacked into %LOCALAPPDATA%\PrismShade\kit on first run - one
        file on disk until it runs, and nothing to point a disassembler at before
        then.

    None of this makes the build impossible to reverse; nothing does. It removes
    the cheap routes and the free map - an attach, a dump with headers, a PDB
    name, a build date, a compiler fingerprint.

    Usage:
        powershell -NoProfile -ExecutionPolicy Bypass -File tools/build-spoofed.ps1
        ... -SkipWindows   reuse the last spoofed C++ build
        ... -SkipLauncher  reuse the last launcher build
#>
param(
    [string]$Destination = "out/spoofed",
    [string]$Build = "out/windows-x64-spoof",
    [string]$Kit = "out/launcher/target/release",
    [switch]$SkipWindows,
    [switch]$SkipLauncher,
    # Optional packer/VM. Point these at VMProtect_Con.exe and a project authored
    # in its GUI; both spoofed images are virtualised before they are staged. A
    # packer and the .text guard cannot coexist (the guard hashes the file, the
    # packer rewrites it), so the guard step is skipped when a protector is set.
    [string]$Protector = "",
    [string]$ProtectorProject = "",
    # Ship the kit unencrypted. The launcher works exactly the same; only the .pskit
    # section is a readable archive instead of a PSA1 container.
    [switch]$NoEncrypt,
    # Signing is optional and needs a certificate that only the publisher can hold.
    # Pass the thumbprint of a certificate in the user's store; the private key never
    # travels with the build.
    [string]$Thumbprint,
    # A folder instead of one file: loose kit beside the launcher, zipped at the end.
    # Nothing self-extracts, which is the shape antivirus heuristics dislike least.
    [switch]$Portable,
    # Build without the spoof hooks: no anti-debug, no stripped headers. For people
    # whose antivirus refuses the stealth build, and for anyone who wants to attach a
    # debugger on purpose.
    [switch]$NoGuard
)

$ErrorActionPreference = "Stop"
$root = Split-Path $PSScriptRoot -Parent
$python = "python"
$pythonArgs = @()
if (Get-Command "py" -ErrorAction SilentlyContinue) {
    $python = "py"
    $pythonArgs = @("-3")
}

function Resolve-UnderRoot {
    param([string]$Path)
    if ([System.IO.Path]::IsPathRooted($Path)) { return $Path }
    return (Join-Path $root $Path)
}

$signingRequested = [bool]$Thumbprint

function Invoke-Sign {
    param([string]$Target)

    if (-not $signingRequested) { return }

    $arguments = @("-NoProfile", "-ExecutionPolicy", "Bypass", "-File",
        (Join-Path $root "tools/sign-spoofed.ps1"), "-Path", $Target, "-Thumbprint", $Thumbprint)

    & powershell @arguments
    if ($LASTEXITCODE -ne 0) { throw "signing failed for $Target" }
}

function Step {
    param([string]$Text)
    Write-Host ""
    Write-Host "== $Text"
}

$destination = Resolve-UnderRoot $Destination
$build = Resolve-UnderRoot $Build
$kitSource = Resolve-UnderRoot $Kit
$launcherExe = Join-Path $kitSource "prismshade-windows-launcher.exe"

# The launcher's version is the one version source for the payload and the setup;
# the NSI receives it as a define instead of carrying its own copy.
$version = (Get-Content (Join-Path $root "launcher/src-tauri/tauri.conf.json") -Raw | ConvertFrom-Json).version
if (-not $version) { throw "no version in launcher/src-tauri/tauri.conf.json" }

# --- the spoofed C++ images -----------------------------------------------------

if ($NoGuard) {
    # The plain build: same features, no hooks. Its artifacts are the normal tree's.
    $build = Resolve-UnderRoot "out/windows-x64"
} elseif ($SkipWindows) {
    # The kit's add-on and engine are rebuilt from the plain tree, so a stale
    # spoofed overlay pairs an old shared-memory struct with a newer reader.
    # Refuse to package that mismatch; rerun without -SkipWindows.
    $spoofOverlay = Join-Path $build "artifacts/eurotrucks2.exe"
    $newestSource = Get-ChildItem (Join-Path $root "windows") -Recurse -File |
        Where-Object { $_.FullName -notmatch '\\out\\' } |
        Sort-Object LastWriteTime -Descending | Select-Object -First 1
    if (-not (Test-Path $spoofOverlay)) {
        throw "missing $spoofOverlay; rerun without -SkipWindows"
    }
    if ($newestSource -and $newestSource.LastWriteTime -gt (Get-Item $spoofOverlay).LastWriteTime) {
        throw "spoofed overlay is older than windows/$($newestSource.Name); rerun without -SkipWindows"
    }
} elseif (-not $SkipWindows) {
    Step "Configuring the spoofed build tree"
    # PRISMSHADE_PROTECT encrypts marked literals at configure time; the spoofed
    # distribution is the only place it is on, so a development tree stays readable.
    # One log key per build. The controller seals the previous session's logs with
    # it and PrismShade-LogView.exe is compiled with the same key, so a viewer
    # reads only its own build's logs.
    $rng = [System.Security.Cryptography.RandomNumberGenerator]::Create()
    $keyBytes = New-Object byte[] 32
    $rng.GetBytes($keyBytes)
    $logKey = ($keyBytes | ForEach-Object { $_.ToString("x2") }) -join ""
    $rng.Dispose()
    & cmake -S (Join-Path $root "windows") -B $build -DPRISMSHADE_SPOOF=ON -DPRISMSHADE_PROTECT=ON -DPRISMSHADE_ALLOW_PIPE_PUBLISHER=OFF -DCMAKE_BUILD_TYPE=Release -DPRISMSHADE_LOG_KEY_HEX:STRING=$logKey | Out-Null
    if ($LASTEXITCODE -ne 0) { throw "cmake configure failed" }

    Step "Building the overlay and the controller with the spoof hooks"
    & cmake --build $build --config Release --target overlay injector prismshade-logview --parallel
    if ($LASTEXITCODE -ne 0) { throw "the spoofed windows build failed" }

    Step "Checking the protected data matches the sources"
    # A literal edited after configure would leave the binary decoding a stale value.
    $protectData = Join-Path (Resolve-Path $build) "generated/MSProtectData.h"
    & $python @pythonArgs (Join-Path $root "tools/msprotect.py") --root $root check --output $protectData
    if ($LASTEXITCODE -ne 0) { throw "msprotect data is stale; re-run the build" }
}

$spoofArtifacts = Join-Path $build "artifacts"
foreach ($name in @("eurotrucks2.exe", "injector.exe")) {
    if (-not (Test-Path (Join-Path $spoofArtifacts $name))) {
        throw "missing from the spoofed build: $name"
    }
}

# The guard trailer is computed over the final code section, so it is applied at
# the end of the assembly (after scrub, obfuscate and signing), never here: every
# later transform moves the trailer or changes .text.
$protectApplied = $false
if ($ProtectorProject) {
    if (-not (Test-Path $Protector)) { throw "no protector at $Protector" }
    Step "Virtualising the spoofed images"
    foreach ($name in @("eurotrucks2.exe", "injector.exe")) {
        $image = Join-Path $spoofArtifacts $name
        & $Protector $image -pf $ProtectorProject
        if ($LASTEXITCODE -ne 0) { throw "the protector failed for $name" }
    }
    $protectApplied = $true
}

# --- the launcher ---------------------------------------------------------------

# The payload key. Generated once and kept under out/, never committed: the launcher
# it builds can decrypt its own kit and nothing else can.
$keyFile = Join-Path $root "out/payload.key"
$crypt = Join-Path $root "out/launcher/target/release/payload_crypt.exe"

if (-not $NoEncrypt -and (-not $SkipLauncher -or -not (Test-Path $crypt))) {
    Step "Building the payload tool"
    & cargo build --release --bin payload_crypt --manifest-path (Join-Path $root "launcher/src-tauri/Cargo.toml") | Out-Null
    if ($LASTEXITCODE -ne 0 -or -not (Test-Path $crypt)) { throw "payload_crypt did not build" }
}

if (-not $NoEncrypt) {
    if (-not (Test-Path $keyFile)) {
        & $crypt keygen $keyFile | Out-Null
        if (-not (Test-Path $keyFile)) { throw "the payload key was not created" }
    }

    $env:PRISMSHADE_PAYLOAD_KEY = (Get-Content $keyFile -Raw).Trim()
} else {
    Remove-Item Env:PRISMSHADE_PAYLOAD_KEY -ErrorAction SilentlyContinue
    Write-Host "  encryption: off (the kit ships as a readable archive)"
}

# The key is compiled into the launcher and stays here. Two guards, because "never
# leaves this machine" is a property of the build, not a promise: it must live under
# out/ (ignored by git) and it must never be copied into the kit that gets zipped.
# -NoEncrypt has no key at all, so this block must not resolve one.
if (-not $NoEncrypt) {
    $outRoot = [System.IO.Path]::GetFullPath((Join-Path $root "out")) + [System.IO.Path]::DirectorySeparatorChar
    $fullKey = [System.IO.Path]::GetFullPath($keyFile)
    if (-not $fullKey.StartsWith($outRoot, [System.StringComparison]::OrdinalIgnoreCase)) {
        throw "the payload key is outside out/; refusing to build"
    }
}

if (-not $SkipLauncher) {
    Step "Building the launcher (frontend + exe, no installer)"
    Push-Location (Join-Path $root "launcher")
    try {
        if ($NoGuard) {
            & npm run tauri -- build --no-bundle
        } else {
            & npm run tauri -- build --no-bundle --features spoof
        }
        if ($LASTEXITCODE -ne 0) { throw "the launcher build failed" }
    } finally {
        Pop-Location
    }
}

if (-not (Test-Path $launcherExe)) {
    throw "no launcher at $launcherExe. Run this without -SkipLauncher."
}

# --- assemble the kit -----------------------------------------------------------

Step "Assembling the kit"
New-Item -ItemType Directory -Force -Path $destination | Out-Null

# Only what this build owns is replaced. The folder is also where a person puts the
# zip or rar they are about to send someone, and a build that empties it is a build
# that cannot run while that file is open - the error was "Remove-Item: access
# denied" on a file this script never wrote.
foreach ($owned in @("PrismShade.exe", "PrismShade-Setup.exe", "PrismShade-Setup", "README.txt", "kit.zip",
        "PrismShade", "PrismShade-portable.zip")) {
    $candidate = Join-Path $destination $owned
    if (Test-Path $candidate) { Remove-Item $candidate -Recurse -Force -ErrorAction SilentlyContinue }
}

$staging = Join-Path $destination "kit"
# A failed run used to leave the previous kit here and the next package shipped it.
if (Test-Path $staging) { Remove-Item $staging -Recurse -Force }
New-Item -ItemType Directory -Force -Path $staging | Out-Null

# The kit takes the client stub, proxy and renderer from the plain tree, not from
# the spoof build.  A packaging run that does not rebuild that tree silently
# ships the last stub it produced - which is how the host half of the colour ring
# went out without the client half, and a stale renderer would keep the
# Captures page's path bug alive.
if (-not $NoGuard) {
    $plainBuild = Resolve-UnderRoot "out/windows-x64"
    Step "Building the plain client stub, add-on and renderer"
    & cmake -S (Join-Path $root "windows") -B $plainBuild -DPRISMSHADE_SPOOF=OFF -DPRISMSHADE_ALLOW_PIPE_PUBLISHER=OFF -DCMAKE_BUILD_TYPE=Release | Out-Null
    if ($LASTEXITCODE -ne 0) { throw "cmake configure failed for the plain tree" }
    # prismshade-injector is the depth host the launcher runs (depth.rs HOST); it
    # is a plain-tree target, not the spoofed controller, and a pack that skipped
    # it shipped every depth fix into the wrong binary. prismshade-render is the
    # offline renderer the Captures page runs and is copied from the same artifacts.
    & cmake --build $plainBuild --config Release --target PrismShadeDepthStub PrismShadeAddon PrismShadeDxgiProxy prismshade-injector prismshade-render --parallel
    if ($LASTEXITCODE -ne 0) { throw "the plain kit build failed" }
}

# Files that make a kit work, and nothing that only helped us build it.
$wanted = @(
    "prismshade-injector.exe",
    "prismshade-depth.exe",
    "prismshade-depth-host.exe",
    "prismshade-render.exe",
    "PrismShadeRuntime.dll",
    "PrismShadeLoaderControl.dll",
    "PrismShadeLoaderReject.dll",
    "graphics_cache.dll",
    "PrismShade.addon",
    "PrismShadeEngine.dll",
    "dxgi.dll",
    "PrismShade.ini",
    "PrismShadePreset.ini",
    "PrismShadeEngine.ini",
    "PrismShadeProducer.dll",
    "WebView2Loader.dll",
    "windows-kit.json"
)

$normalArtifacts = Resolve-UnderRoot "out/windows-x64/artifacts"
$normalRelease = Resolve-UnderRoot "out/windows-x64/Release"
$missing = @()
foreach ($name in $wanted) {
    # Binaries: fresh build output first, then the staged kit. A stale stub in the
    # staging folder used to win over the build that had just produced the right one,
    # and the distribution shipped a depth stub with two exports missing.
    #
    # The presets come from the developer kit; dxgi.dll is the kit's own proxy
    # and is copied from the build output.
    $fromKit = @("PrismShade.ini", "PrismShadePreset.ini")
    # PrismShadeEngine.ini comes from the repository asset, not the developer kit: the dev
    # kit's ini pointed at an unshipped preset and carried SkipLoadingDisabledEffects=0,
    # which compiled every installed effect at launch.
    $fromAssets = @("PrismShadeEngine.ini", "PrismShadePreset.ini")
    $webviewLoader = Get-ChildItem (Join-Path $kitSource "build") -Directory -Filter "webview2-com-sys-*" -ErrorAction SilentlyContinue |
        Sort-Object LastWriteTime -Descending |
        ForEach-Object { Join-Path $_.FullName "out/x64/WebView2Loader.dll" } |
        Where-Object { Test-Path $_ } |
        Select-Object -First 1
    $candidates = if ($fromAssets -contains $name) {
        @(
            (Join-Path $root "windows/assets/$name"),
            (Join-Path $kitSource $name),
            (Join-Path $normalArtifacts $name),
            (Join-Path $normalRelease $name)
        )
    } elseif ($name -eq "WebView2Loader.dll") {
        @(
            (Join-Path $kitSource $name),
            $webviewLoader
        )
    } elseif ($fromKit -contains $name) {
        @(
            (Join-Path $kitSource $name),
            (Join-Path $normalArtifacts $name),
            (Join-Path $normalRelease $name)
        )
    } else {
        # The depth stub ships under a name the client already loads: the kit's
        # graphics_cache.dll is PrismShadeDepthStub.dll. graphics_cache.dll is the
        # stub image whose delivery tail is measured good (docs/re/delivery-tail.md).
        # A rebuilt stub has a different tail and hangs the client, so this one is
        # never pulled from the build output.
        @(
            (Join-Path $normalArtifacts $name),
            (Join-Path $normalRelease $name),
            (Join-Path $kitSource $name)
        )
    }
    $source = $candidates | Where-Object { Test-Path $_ } | Select-Object -First 1
    if ($null -eq $source) {
        $missing += $name
        continue
    }
    Copy-Item $source (Join-Path $staging $name) -Force
}
if ($missing.Count -gt 0) {
    throw "the kit is incomplete; missing: $($missing -join ', ') - build the targets or stage the launcher kit"
}

# The spoofed pair replaces the plain ones in the kit.
Copy-Item (Join-Path $spoofArtifacts "eurotrucks2.exe") (Join-Path $staging "eurotrucks2.exe") -Force
Copy-Item (Join-Path $spoofArtifacts "injector.exe") (Join-Path $staging "injector.exe") -Force
# The kit's MSVC binaries need the VC++ runtime. Carrying the app-local DLLs
# inside the payload means a fresh tester machine needs no separate redist.
foreach ($runtime in @("vcruntime140.dll", "vcruntime140_1.dll", "msvcp140.dll",
        "msvcp140_1.dll", "msvcp140_2.dll")) {
    $runtimePath = Join-Path $env:WINDIR "System32/$runtime"
    if (-not (Test-Path $runtimePath)) {
        throw "missing VC runtime DLL: $runtime (install the VC++ redistributable)"
    }
    Copy-Item $runtimePath (Join-Path $staging $runtime) -Force
}
# The viewer carries this build's log key; it ships in the kit beside the
# installer so a sealed log can still be read back.
# The viewer is a private support tool, not part of a distribution: it is built
# (prismshade-logview) so the team has it, and deliberately not copied into the
# kit or beside the setup. Logs travel sealed; only the team can read them back.
# Effects and textures. The staging kit is also the development kit, and installing
# a thousand effects there grows this folder by hundreds of megabytes - a payload that
# size is not a distribution, it is a copy of someone's drive. Anything past the
# limit is left out and the launcher's Effects page installs what is wanted.
$shaders = Join-Path $kitSource "prismshade-shaders"
if (Test-Path $shaders) {
    $shaderBytes = (Get-ChildItem $shaders -Recurse -File | Measure-Object Length -Sum).Sum
    $shaderMb = [math]::Round($shaderBytes / 1MB)
    if ($shaderBytes -gt 200MB) {
        # Too big to ship whole: take the root of the library - the headers and the
        # starter effects that every kit has - and leave the community collections to
        # the Effects page, which installs exactly what someone picks.
        Write-Warning "prismshade-shaders is $shaderMb MB; shipping the root effects only"
        $rootShaders = Join-Path $staging "prismshade-shaders/Shaders"
        New-Item -ItemType Directory -Force -Path $rootShaders | Out-Null
        Get-ChildItem (Join-Path $shaders "Shaders") -File | Copy-Item -Destination $rootShaders -Force
        $textures = Join-Path $shaders "Textures"
        if (Test-Path $textures) {
            $rootTextures = Join-Path $staging "prismshade-shaders/Textures"
            New-Item -ItemType Directory -Force -Path $rootTextures | Out-Null
            Get-ChildItem $textures -File | Copy-Item -Destination $rootTextures -Force
        }
        $rootBytes = (Get-ChildItem (Join-Path $staging "prismshade-shaders") -Recurse -File | Measure-Object Length -Sum).Sum
        Write-Host "  shader library: $([math]::Round($rootBytes / 1MB)) MB (root only)"
    } else {
        Copy-Item $shaders (Join-Path $staging "prismshade-shaders") -Recurse -Force
        Write-Host "  shader library: $shaderMb MB"
    }
} else {
    throw "no prismshade-shaders beside the kit at $shaders; the distribution would have no effect library"
}
# Repository starter effects are the source of truth for the root shaders;
# overlay them on the kit so starter effects always match the repo, and strip
# removed built-in effects (such as the deprecated PrismShadeRayTracing.fx)
# even if a stale copy still sits in $kitSource.
$assetShaders = Join-Path $root "windows/assets/prismshade-shaders/Shaders"
if (Test-Path $assetShaders) {
    $stagedShaders = Join-Path $staging "prismshade-shaders/Shaders"
    New-Item -ItemType Directory -Force -Path $stagedShaders | Out-Null
    Get-ChildItem $assetShaders -File -Filter "*.fx" | Copy-Item -Destination $stagedShaders -Force
}
$retiredShaders = Get-ChildItem $staging -Recurse -File -Filter "PrismShadeRayTracing.fx" -ErrorAction SilentlyContinue
foreach ($file in $retiredShaders) {
    Remove-Item $file.FullName -Force
    Write-Host "  removed retired shader from package: $($file.FullName.Substring($staging.Length + 1))"
}

# The shipped PrismShadeEngine.ini names .\fonts\Jua-Latin.ttf; keep the font folder
# with the kit so the menu keeps its font.
$fonts = Join-Path $root "windows/assets/fonts"
if (-not (Test-Path $fonts)) { throw "missing font assets: $fonts" }
Copy-Item $fonts (Join-Path $staging "fonts") -Recurse -Force

# License texts and third-party notices must travel with both the launcher payload
# and the installer. The bundled FX compiler notice is required; this build carries
# no external runtime.
$licenses = Join-Path $root "windows/assets/licenses"
if (-not (Test-Path (Join-Path $licenses "FX-Compiler-LICENSE.md"))) {
    throw "missing license assets: $licenses"
}
Copy-Item $licenses (Join-Path $staging "licenses") -Recurse -Force

# Zeal's Rim Light is not ours to redistribute. It stays in the author's own
# user-effects library (which is outside the kit and never shipped); the packaged
# kit, and therefore the installer, must not carry a copy of it.
$zeal = Get-ChildItem $staging -Recurse -File -Filter "Zeal_RimLight.fx" -ErrorAction SilentlyContinue
foreach ($file in $zeal) {
    Remove-Item $file.FullName -Force
    Write-Host "  removed from the package (copyright): $($file.FullName.Substring($staging.Length + 1))"
}

# Nothing key-shaped is allowed into the kit.
$strays = Get-ChildItem $staging -Recurse -File | Where-Object { $_.Extension -in @(".key", ".pem", ".pfx") }
if ($strays.Count -gt 0) {
    throw "key material found in the kit: $($strays[0].FullName)"
}

# --- scrub every image ----------------------------------------------------------

Step "Scrubbing PE metadata"
# Every image in the kit is built from this repository; third-party licence texts
# travel as files, not as exempt binaries.
$thirdParty = @()
$images = Get-ChildItem $staging -Recurse -File | Where-Object {
    $_.Extension -in @(".exe", ".dll", ".addon") -and $thirdParty -notcontains $_.Name
}
$arguments = @("tools/pe_scrub.py") + ($images | ForEach-Object { $_.FullName })
Push-Location $root
try {
    & $python @pythonArgs @arguments
    if ($LASTEXITCODE -ne 0) { throw "pe_scrub failed" }

    # Names, timestamps and a junk section, chosen per build. Cosmetic to the loader,
    # expensive to a person opening the file: `.text` and `.rsrc` are the anchors
    # anyone grabs first, and a build date lines builds up for free.
    $obfuscate = @("tools/pe_obfuscate.py") + ($images | ForEach-Object { $_.FullName })
    & $python @pythonArgs @obfuscate
    if ($LASTEXITCODE -ne 0) { throw "pe_obfuscate failed" }
} finally {
    Pop-Location
}

# Signed before they are zipped: these are the files that will be unpacked and run,
# and a signature added to the archive would be worthless.
if ($signingRequested) {
    Step "Signing the kit images"
    foreach ($image in $images) { Invoke-Sign $image.FullName }
}

# The guard is the last transform on the two spoofed images: it hashes the final
# code section, and anything after it (a signature, a rename, a junk section) would
# move the trailer or change the bytes it covers.
if (-not $NoGuard -and -not $protectApplied) {
    Step "Sealing the code section with a guard checksum"
    $guardTargets = @((Join-Path $staging "eurotrucks2.exe"), (Join-Path $staging "injector.exe"))
    Push-Location $root
    try {
        & $python @pythonArgs "tools/pe_guard.py" @guardTargets
        if ($LASTEXITCODE -ne 0) { throw "pe_guard failed" }
        # Release gate: the trailer must be at EOF and describe the code section,
        # which is what the runtime's arm() decides before it reports armed=yes.
        & $python @pythonArgs "tools/pe_guard.py" --check @guardTargets
        if ($LASTEXITCODE -ne 0) { throw "guard check failed: an image is not armed" }
    } finally {
        Pop-Location
    }
} elseif ($protectApplied) {
    Step "Guard checksum skipped: the protector owns image integrity"
}

# Copy signed NVIDIA Streamline & AMD FidelityFX runtime DLLs AFTER PE scrubbing
# and obfuscation so their vendor Authenticode signatures remain 100% intact.
# Shipping them inside the kit payload lets DLSS-G, DLAA, FSR 3.1, and FSR Native AA
# work out-of-the-box on other machines (RTX 40/50 Ti, AMD, Intel) without manual staging.
$fgCandidates = @()
if ($env:PRISMSHADE_FRAMEGEN_DIR) { $fgCandidates += $env:PRISMSHADE_FRAMEGEN_DIR }
$fgCandidates += (Join-Path $root "prismshade-framegen")
if ($env:LOCALAPPDATA) { $fgCandidates += (Join-Path $env:LOCALAPPDATA "PrismShade\prismshade-framegen") }
$fgSource = $fgCandidates | Where-Object { $_ -and (Test-Path (Join-Path $_ "sl.interposer.dll")) } | Select-Object -First 1
if ($fgSource) {
    $fgDest = Join-Path $staging "prismshade-framegen"
    New-Item -ItemType Directory -Force -Path $fgDest | Out-Null
    $fgDlls = Get-ChildItem $fgSource -File -Filter "*.dll"
    foreach ($dll in $fgDlls) {
        Copy-Item $dll.FullName (Join-Path $fgDest $dll.Name) -Force
    }
    $fgMb = [math]::Round((($fgDlls | Measure-Object Length -Sum).Sum) / 1MB)
    Write-Host "  frame-gen runtimes: $($fgDlls.Count) signed DLLs ($fgMb MB) from $fgSource"
} else {
    Write-Warning "No prismshade-framegen DLLs found; packaged build will run without DLSS/FSR runtimes"
}

Step "Verifying the assembled kit"
$kitRequired = @($wanted) + @(
    "eurotrucks2.exe", "injector.exe",
    "vcruntime140.dll", "vcruntime140_1.dll", "msvcp140.dll", "msvcp140_1.dll", "msvcp140_2.dll",
    "fonts/Jua-Latin.ttf", "prismshade-shaders/Shaders/PrismShadeColor.fx")
& $python @pythonArgs (Join-Path $root "tools/verify_distribution.py") $staging `
    --require ($kitRequired -join ",") `
    --forbid "*.pdb,*.lib,*.obj,*.exp,*.ilk,*.map,*.key,*.pem,*.pfx,*.log,*.zip,*.psa,*PrismShadeRayTracing.fx" `
    --build-id "spoofed-$version" `
    --manifest (Join-Path $destination "kit-manifest.json")
if ($LASTEXITCODE -ne 0) { throw "verify_distribution failed for the assembled kit" }

# --- portable: the kit as files, the launcher as itself -------------------------

if ($Portable) {
    Step "Assembling the portable folder"
    # Not $portable: PowerShell variables are case-insensitive and that is the switch.
    $portableDir = Join-Path $destination "PrismShade"
    if (Test-Path $portableDir) { Remove-Item $portableDir -Recurse -Force }
    New-Item -ItemType Directory -Force -Path $portableDir | Out-Null
    Copy-Item (Join-Path $staging "*") $portableDir -Recurse -Force
    Copy-Item $launcherExe (Join-Path $portableDir "PrismShade.exe") -Force

    if ($signingRequested) { Invoke-Sign (Join-Path $portableDir "PrismShade.exe") }

    $zipOut = Join-Path $destination "PrismShade-portable.zip"
    Add-Type -AssemblyName System.IO.Compression.FileSystem
    if (Test-Path $zipOut) { Remove-Item $zipOut -Force }
    [System.IO.Compression.ZipFile]::CreateFromDirectory($portableDir, $zipOut,
        [System.IO.Compression.CompressionLevel]::Optimal, $true)

    Remove-Item $staging -Recurse -Force
    $size = "{0:N1} MB" -f ((Get-Item $zipOut).Length / 1MB)
    Write-Host ""
    Write-Host "portable build ready"
    Write-Host "  folder : $destination"
    Write-Host "  zip    : PrismShade-portable.zip  $size"
    Write-Host "  sha256 : $((Get-FileHash $zipOut -Algorithm SHA256).Hash)"
    return
}

# --- zip the kit and hang it off the launcher -----------------------------------

Step "Packing the kit"
$zip = Join-Path $destination "kit.zip"
Add-Type -AssemblyName System.IO.Compression.FileSystem
[System.IO.Compression.ZipFile]::CreateFromDirectory(
    $staging,
    $zip,
    [System.IO.Compression.CompressionLevel]::Optimal,
    $false)

Step "Building the single-file launcher"
$exe = Join-Path $destination "PrismShade.exe"
Copy-Item $launcherExe $exe -Force

# The kit leaves the build encrypted: "PSA1" container, AES-256-GCM, the build id as
# authenticated data. The .pskit section is ciphertext, not a readable zip.
$payload = $zip
$encrypted = $null
if (-not $NoEncrypt) {
    $encrypted = Join-Path $destination "kit.psa"
    if (Test-Path $encrypted) { Remove-Item $encrypted -Force }
    & $crypt encrypt $zip $encrypted --version "build-$((Get-Date).ToString('yyyyMMddHHmmss'))" --key $keyFile
    if ($LASTEXITCODE -ne 0 -or -not (Test-Path $encrypted)) { throw "the payload did not encrypt" }
    $payload = $encrypted
}

Push-Location $root
try {
    & $python @pythonArgs "tools/pe_scrub.py" $exe
    & $python @pythonArgs "tools/pe_obfuscate.py" $exe
    # A section, not a blob after the image: scanners flag appended data as a
    # dropper, and 8 of 65 did exactly that on the first VirusTotal pass.
    & $python @pythonArgs "tools/embed_payload.py" $exe $payload "$exe.new"
    if ($LASTEXITCODE -ne 0) { throw "embed_payload failed" }
    Move-Item "$exe.new" $exe -Force
} finally {
    Pop-Location
}

Remove-Item $zip -Force -ErrorAction SilentlyContinue
if ($encrypted) { Remove-Item $encrypted -Force -ErrorAction SilentlyContinue }
Remove-Item $staging -Recurse -Force

# The payload section changes the outer image, so it is signed after embedding.
if ($signingRequested) {
    Step "Signing the single-file launcher"
    Invoke-Sign $exe
}

# --- the installer --------------------------------------------------------------

# Same folder, same content, one click: installs the single executable and the
# shortcuts, and leaves the kit to unpack itself on first run.
Step "Building the installer"
$nsi = Join-Path $root "tools/spoofed-installer.nsi"
$icon = Join-Path $root "launcher/src-tauri/icons/icon.ico"

# The setup's art, drawn in the app's palette rather than shipped as a picture.
$art = Join-Path $env:TEMP "ps-installer-art"
& powershell -NoProfile -ExecutionPolicy Bypass -File (Join-Path $root "tools/make-installer-art.ps1") -OutDir $art
if ($LASTEXITCODE -ne 0) { throw "the installer art did not draw" }
$makensis = Join-Path $env:LOCALAPPDATA "tauri/NSIS/makensis.exe"
if (-not (Test-Path $makensis)) { $makensis = Join-Path ${env:ProgramFiles(x86)} "NSIS/makensis.exe" }
if (-not (Test-Path $makensis)) { throw "no makensis found; install NSIS or run the launcher build once" }

$setup = Join-Path $destination "PrismShade-Setup.exe"
# Compiled to a scratch path and copied into place: the destination is sometimes open
# (a scan, an archiver, the person's own install) and makensis reports that as
# "Can't open output file" after the whole build has already run.
$scratchSetup = Join-Path $env:TEMP "PrismShade-Setup.exe"

# The Ansel shader library travels in the installer when it is installed here, and is
# an unticked section: NVIDIA owns that folder, and nobody should get 44 MB of
# shaders they did not ask for.
$ansel = "C:\Program Files\NVIDIA Corporation\Ansel"
$defines = @("/DOUTFILE=$scratchSetup", "/DSOURCE_EXE=$exe", "/DICON_FILE=$icon", "/DART_DIR=$art", "/DLICENSES_DIR=$licenses", "/DAPP_VERSION=$version")
if (Test-Path $ansel) {
    $defines += "/DANSEL_DIR=$ansel"
} else {
    Write-Warning "no NVIDIA Ansel folder; the installer will not offer it"
}

if (Test-Path $scratchSetup) { Remove-Item $scratchSetup -Force -ErrorAction SilentlyContinue }
& $makensis /V2 @defines $nsi
if ($LASTEXITCODE -ne 0 -or -not (Test-Path $scratchSetup)) { throw "the installer did not build" }

try {
    Copy-Item $scratchSetup $setup -Force -ErrorAction Stop
    Remove-Item $scratchSetup -Force -ErrorAction SilentlyContinue
} catch {
    Write-Warning "the setup could not replace $setup (it is open somewhere); the new one is $scratchSetup"
    $setup = $scratchSetup
}

if ($signingRequested) {
    Step "Signing the installer"
    Invoke-Sign $setup
}

# --- tell whoever opens the folder what they have -------------------------------

$readme = @"
PrismShade - single-file build

One executable. The kit travels inside it, zipped in a .pskit PE section, and is
unpacked to %LOCALAPPDATA%\PrismShade\kit the first time it runs. Extracting it by
hand, for the record:

    PrismShade.exe --extract-kit <folder>

Hardening in this build:
  - the overlay and the controller refuse to start under a debugger;
  - their threads ask the OS to hide them from debug events;
  - kernel debug registers are cleared at startup;
  - each image wipes its own PE headers from memory after the loader is finished;
  - every image has no debug directory, no PDB path, no Rich header and no build
    timestamp.

That raises the cost of reading this build. It does not make it impossible, and
nothing does: code that runs on someone else's machine can be observed on that
machine. What is here removes the cheap routes and the free map.

Licenses and third-party notices:
  - bundled inside the launcher payload as kit\licenses;
  - installed by the setup to Program Files\PrismShade\licenses;
  - copied beside this file in licenses\.
"@
$readme | Set-Content (Join-Path $destination "README.txt") -Encoding UTF8

$destLicenses = Join-Path $destination "licenses"
if (Test-Path $destLicenses) { Remove-Item $destLicenses -Recurse -Force }
Copy-Item $licenses $destLicenses -Recurse -Force

$size = "{0:N1} MB" -f ((Get-Item $exe).Length / 1MB)
$sha = (Get-FileHash $exe -Algorithm SHA256).Hash

Write-Host ""
Write-Host "spoofed build ready"
Write-Host "  folder : $destination"
Write-Host "  image  : PrismShade.exe  $size"
Write-Host "  setup  : PrismShade-Setup.exe  $("{0:N1} MB" -f ((Get-Item $setup).Length / 1MB))"
Write-Host "  sha256 : $sha"
