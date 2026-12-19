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
    # Pass either a .pfx with its password, or the thumbprint of a certificate in
    # the user's store.
    [string]$Pfx,
    [string]$PfxPassword,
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

function Resolve-UnderRoot {
    param([string]$Path)
    if ([System.IO.Path]::IsPathRooted($Path)) { return $Path }
    return (Join-Path $root $Path)
}

$signingRequested = [bool]($Pfx -or $Thumbprint)

function Invoke-Sign {
    param([string]$Target)

    if (-not $signingRequested) { return }

    $arguments = @("-NoProfile", "-ExecutionPolicy", "Bypass", "-File",
        (Join-Path $root "tools/sign-spoofed.ps1"), "-Path", $Target)
    if ($Pfx) { $arguments += @("-Pfx", $Pfx) }
    if ($PfxPassword) { $arguments += @("-PfxPassword", $PfxPassword) }
    if ($Thumbprint) { $arguments += @("-Thumbprint", $Thumbprint) }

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

# --- the spoofed C++ images -----------------------------------------------------

if ($NoGuard) {
    # The plain build: same features, no hooks. Its artifacts are the normal tree's.
    $build = Resolve-UnderRoot "out/windows-x64"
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
    & cmake -S (Join-Path $root "windows") -B $build -DPRISMSHADE_SPOOF=ON -DPRISMSHADE_PROTECT=ON -DCMAKE_BUILD_TYPE=Release -DPRISMSHADE_LOG_KEY_HEX:STRING=$logKey | Out-Null
    if ($LASTEXITCODE -ne 0) { throw "cmake configure failed" }

    Step "Building the overlay and the controller with the spoof hooks"
    & cmake --build $build --config Release --target overlay injector prismshade-logview --parallel
    if ($LASTEXITCODE -ne 0) { throw "the spoofed windows build failed" }

    Step "Checking the protected data matches the sources"
    # A literal edited after configure would leave the binary decoding a stale value.
    $protectData = Join-Path (Resolve-Path $build) "generated/MSProtectData.h"
    & python (Join-Path $root "tools/msprotect.py") --root $root check --output $protectData
    if ($LASTEXITCODE -ne 0) { throw "msprotect data is stale; re-run the build" }
}

$spoofArtifacts = Join-Path $build "artifacts"
foreach ($name in @("eurotrucks2.exe", "injector.exe")) {
    if (-not (Test-Path (Join-Path $spoofArtifacts $name))) {
        throw "missing from the spoofed build: $name"
    }
}

# The guard trailer is computed over the linked .text, so it goes on right after the
# link. The images refuse to start when the file and the trailer disagree.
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

if (-not $NoGuard -and -not $protectApplied) {
    Step "Sealing .text with a guard checksum"
    Push-Location $root
    try {
        & $python "tools/pe_guard.py" (Join-Path $spoofArtifacts "eurotrucks2.exe") (Join-Path $spoofArtifacts "injector.exe")
        if ($LASTEXITCODE -ne 0) { throw "pe_guard failed" }
    } finally {
        Pop-Location
    }
} elseif ($protectApplied) {
    Step "Guard checksum skipped: the protector owns image integrity"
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
if (-not (Test-Path (Join-Path $root "out"))) { throw "the key must live under out/" }
if ((Resolve-Path $keyFile).Path -notlike (Join-Path $root "out") + "*") {
    throw "the payload key is outside out/; refusing to build"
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
New-Item -ItemType Directory -Force -Path $staging | Out-Null

# The kit takes the client stub and the proxy from the plain tree, not from the
# spoof build.  A packaging run that does not rebuild that tree silently ships the
# last stub it produced - which is how the host half of the colour ring went out
# without the client half.
if (-not $NoGuard) {
    $plainBuild = Resolve-UnderRoot "out/windows-x64"
    Step "Building the plain client stub and add-on"
    & cmake -S (Join-Path $root "windows") -B $plainBuild -DPRISMSHADE_SPOOF=OFF -DCMAKE_BUILD_TYPE=Release | Out-Null
    if ($LASTEXITCODE -ne 0) { throw "cmake configure failed for the plain tree" }
    # prismshade-injector is the depth host the launcher runs (depth.rs HOST); it
    # is a plain-tree target, not the spoofed controller, and a pack that skipped
    # it shipped every depth fix into the wrong binary.
    & cmake --build $plainBuild --config Release --target PrismShadeDepthStub PrismShadeAddon prismshade-injector --parallel
    if ($LASTEXITCODE -ne 0) { throw "the plain depth stub build failed" }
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
    $fromAssets = @("PrismShadeEngine.ini")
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
        # graphics_cache.dll is PrismShadeDepthStub.dll. Without the alias the pack
        # warns "missing" and the depth route has no image to map.
        # graphics_cache.dll is the stub image whose delivery tail is measured good
        # (docs/re/delivery-tail.md). A rebuilt stub has a different tail and hangs
        # the client, so this one is never pulled from the build output.
        $aliases = @()
        @(
            (Join-Path $normalArtifacts $name),
            (Join-Path $normalRelease $name),
            (Join-Path $kitSource $name)
        ) + ($aliases | ForEach-Object {
            Join-Path $normalArtifacts $_; Join-Path $normalRelease $_
        })
    }
    $source = $candidates | Where-Object { Test-Path $_ } | Select-Object -First 1
    if ($null -eq $source) {
        Write-Warning "missing: $name"
        continue
    }
    Copy-Item $source (Join-Path $staging $name) -Force
}

# The spoofed pair replaces the plain ones in the kit.
Copy-Item (Join-Path $spoofArtifacts "eurotrucks2.exe") (Join-Path $staging "eurotrucks2.exe") -Force
Copy-Item (Join-Path $spoofArtifacts "injector.exe") (Join-Path $staging "injector.exe") -Force
# The kit's MSVC binaries need the VC++ runtime. Carrying the app-local DLLs
# inside the payload means a fresh tester machine needs no separate redist.
foreach ($runtime in @("vcruntime140.dll", "vcruntime140_1.dll", "msvcp140.dll",
        "msvcp140_1.dll", "msvcp140_2.dll")) {
    $runtimePath = Join-Path $env:WINDIR "System32/$runtime"
    if (Test-Path $runtimePath) {
        Copy-Item $runtimePath (Join-Path $staging $runtime) -Force
    } else {
        Write-Warning "missing VC runtime DLL: $runtime"
    }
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
    Write-Warning "no prismshade-shaders beside the kit; the distribution will have no effect library"
}

# The shipped PrismShadeEngine.ini names .\fonts\Jua-Latin.ttf; keep the font folder
# with the kit so the menu keeps its font.
$fonts = Join-Path $root "windows/assets/fonts"
if (Test-Path $fonts) {
    Copy-Item $fonts (Join-Path $staging "fonts") -Recurse -Force
}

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
    & $python @arguments
    if ($LASTEXITCODE -ne 0) { throw "pe_scrub failed" }

    # Names, timestamps and a junk section, chosen per build. Cosmetic to the loader,
    # expensive to a person opening the file: `.text` and `.rsrc` are the anchors
    # anyone grabs first, and a build date lines builds up for free.
    $obfuscate = @("tools/pe_obfuscate.py") + ($images | ForEach-Object { $_.FullName })
    & $python @obfuscate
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

# --- portable: the kit as files, the launcher as itself -------------------------

if ($Portable) {
    Step "Assembling the portable folder"
    # Not $portable: PowerShell variables are case-insensitive and that is the switch.
    $portableDir = Join-Path $destination "PrismShade"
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
if (-not $NoEncrypt) {
    $encrypted = Join-Path $destination "kit.psa"
    if (Test-Path $encrypted) { Remove-Item $encrypted -Force }
    & $crypt encrypt $zip $encrypted --version "build-$((Get-Date).ToString('yyyyMMddHHmmss'))" --key $keyFile
    if ($LASTEXITCODE -ne 0 -or -not (Test-Path $encrypted)) { throw "the payload did not encrypt" }
    $payload = $encrypted
}

Push-Location $root
try {
    & $python "tools/pe_scrub.py" $exe
    & $python "tools/pe_obfuscate.py" $exe
    # A section, not a blob after the image: scanners flag appended data as a
    # dropper, and 8 of 65 did exactly that on the first VirusTotal pass.
    & $python "tools/embed_payload.py" $exe $payload "$exe.new"
    if ($LASTEXITCODE -ne 0) { throw "embed_payload failed" }
    Move-Item "$exe.new" $exe -Force
} finally {
    Pop-Location
}

Remove-Item $zip -Force -ErrorAction SilentlyContinue
Remove-Item $encrypted -Force -ErrorAction SilentlyContinue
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
$defines = @("/DOUTFILE=$scratchSetup", "/DSOURCE_EXE=$exe", "/DICON_FILE=$icon", "/DART_DIR=$art", "/DLICENSES_DIR=$licenses")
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
