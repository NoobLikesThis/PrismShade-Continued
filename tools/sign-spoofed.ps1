<#
    Signs the spoofed build.

    Usage:
        powershell -File tools/sign-spoofed.ps1 -Thumbprint 0123ABCD...
        ... -Path out/spoofed                              (default)
        ... -SelfTest                                      (proves the plumbing locally)

    Why this cannot be generated here: a code-signing certificate is issued by a CA
    after identity verification, and the private key has to belong to whoever ships
    the file. The certificate and its private key live in the publisher's certificate
    store; this script only ever names it by thumbprint. It never reads a .pfx and
    never puts a password on a command line - a key that travels with the build is a
    key anyone with the build can use.

    Signing order matters for the single-file build: the payload section is embedded
    into PrismShade.exe by the builder, and that changes the file, so the outer image
    is signed after embedding, never before.

    Re-signing a guarded image moves the guard trailer away from EOF; re-run
    build-spoofed.ps1 (which guards last), not this script, after changing a guarded
    image.
#>
param(
    [string]$Path = "out/spoofed",
    [Parameter(Mandatory = $false)]
    [string]$Thumbprint,
    [string]$Timestamp = "https://timestamp.digicert.com",
    [switch]$SelfTest
)

$ErrorActionPreference = "Stop"
$root = Split-Path $PSScriptRoot -Parent

function Resolve-UnderRoot {
    param([string]$Candidate)
    if ([System.IO.Path]::IsPathRooted($Candidate)) { return $Candidate }
    return (Join-Path $root $Candidate)
}

function Find-SignTool {
    $kits = "C:\Program Files (x86)\Windows Kits\10\bin"
    if (-not (Test-Path $kits)) { return $null }

    # SDK folders are versions: "10.0.9" sorts above "10.0.10" as a string.
    Get-ChildItem $kits -Directory |
        Sort-Object { $version = $null; if ([version]::TryParse($_.Name, [ref]$version)) { $version } else { [version]'0.0' } } -Descending |
        ForEach-Object { Join-Path $_.FullName "x64\signtool.exe" } |
        Where-Object { Test-Path $_ } |
        Select-Object -First 1
}

function New-SelfSignedCertificateForTest {
    $cert = New-SelfSignedCertificate `
        -Subject "CN=PrismShade Self Test" `
        -Type CodeSigningCert `
        -KeyUsage DigitalSignature `
        -CertStoreLocation "Cert:\CurrentUser\My" `
        -NotAfter (Get-Date).AddDays(7) `
        -TextExtension @("2.5.29.37={text}1.3.6.1.5.5.7.3.3")

    return $cert
}

function Test-Signable {
    param([System.IO.FileInfo]$File)

    # Vendor runtimes keep their own signatures, and a sealed blob is not a PE.
    if ($File.Name -match '^(vcruntime140|msvcp140|WebView2Loader)') { return $false }

    $head = New-Object byte[] 4
    $stream = [System.IO.File]::OpenRead($File.FullName)
    try { $read = $stream.Read($head, 0, 4) } finally { $stream.Dispose() }

    if ($read -lt 2 -or $head[0] -ne 0x4D -or $head[1] -ne 0x5A) { return $false }
    if ($read -eq 4 -and [System.Text.Encoding]::ASCII.GetString($head) -eq "PSLD") { return $false }
    return $true
}

$signtool = Find-SignTool
if ($null -eq $signtool) {
    throw "signtool.exe not found. Install the Windows SDK signing tools."
}
Write-Host "signtool: $signtool"

if ($SelfTest) {
    $target = Join-Path $env:TEMP "prismshade-sign-test.exe"
    Copy-Item (Get-Process -Id $PID).Path $target -Force

    $cert = New-SelfSignedCertificateForTest
    Write-Host "self-signed cert: $($cert.Thumbprint) (test only, not trusted by anything)"

    & $signtool sign /fd sha256 /sha1 $cert.Thumbprint /a $target
    if ($LASTEXITCODE -ne 0) { throw "signtool sign failed" }

    # signtool exits non-zero for an untrusted root, which is exactly what a
    # self-signed certificate produces. The signature itself is what is being tested
    # here, not who vouches for it.
    $previous = $ErrorActionPreference
    $ErrorActionPreference = "Continue"
    try {
        # Captured and printed, not piped: a native command writing to stderr turns
        # into a PowerShell error record, and this one is the expected answer.
        $verification = (& $signtool verify /pa /v $target 2>&1 | Out-String)
        Write-Host ($verification.Trim() -split "`n" | Select-Object -Last 4)
    } finally {
        $ErrorActionPreference = $previous
        Remove-Item $target -Force -ErrorAction SilentlyContinue
        Remove-Item "Cert:\CurrentUser\My\$($cert.Thumbprint)" -Force -ErrorAction SilentlyContinue
    }
    Write-Host ""
    Write-Host "That is the plumbing: a real certificate replaces 'untrusted root' with a CA chain."
    return
}

if (-not $Thumbprint) {
    throw "pass -Thumbprint of a code-signing certificate in your store, or use -SelfTest"
}

$target = Resolve-UnderRoot $Path
if (-not (Test-Path $target)) { throw "nothing to sign at $target" }

$files = if (Test-Path $target -PathType Container) {
    Get-ChildItem $target -Recurse -File | Where-Object { $_.Extension -in @(".exe", ".dll") }
} else {
    Get-Item $target
}

if ($files.Count -eq 0) { throw "no images under $target" }

$common = @("sign", "/fd", "sha256", "/tr", $Timestamp, "/td", "sha256", "/sha1", $Thumbprint)

$signed = 0
$skipped = 0
foreach ($file in $files) {
    if (-not (Test-Signable $file)) {
        $skipped++
        continue
    }
    & $signtool @common $file.FullName | Out-Null
    if ($LASTEXITCODE -ne 0) { throw "signing failed: $($file.Name)" }
    $signed++
    Write-Host "signed $($file.Name)"
}
Write-Host ""
Write-Host "$signed image(s) signed and timestamped, $skipped left alone (vendor or sealed)"
