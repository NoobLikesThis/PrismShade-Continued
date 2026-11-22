<#
    Signs the spoofed build.

    Usage:
        powershell -File tools/sign-spoofed.ps1 -Pfx C:\path\codesign.pfx -PfxPassword hunter2
        powershell -File tools/sign-spoofed.ps1 -Thumbprint 0123ABCD...
        ... -Path out/spoofed                              (default)
        ... -SelfTest                                      (proves the plumbing locally)

    Why this cannot be generated here: a code-signing certificate is issued by a CA
    after identity verification, and the private key has to belong to whoever ships
    the file. What this script does is the part either side of that - pick the right
    signtool, sign in the right order, timestamp, and check the result.

    Signing order matters for the single-file build: the payload section is embedded
    into PrismShade.exe by the builder, and that changes the file, so the outer image
    is signed after embedding, never before.
#>
param(
    [string]$Path = "out/spoofed",
    [string]$Pfx,
    [string]$PfxPassword,
    [string]$Thumbprint,
    [string]$Timestamp = "http://timestamp.digicert.com",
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

    Get-ChildItem $kits -Directory |
        Sort-Object Name -Descending |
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

$target = Resolve-UnderRoot $Path
if (-not (Test-Path $target)) { throw "nothing to sign at $target" }

$files = if (Test-Path $target -PathType Container) {
    Get-ChildItem $target -Recurse -File | Where-Object { $_.Extension -in @(".exe", ".dll") }
} else {
    Get-Item $target
}

if ($files.Count -eq 0) { throw "no images under $target" }

$common = @("sign", "/fd", "sha256", "/tr", $Timestamp, "/td", "sha256", "/a")
if ($Thumbprint) {
    $common += @("/sha1", $Thumbprint)
} elseif ($Pfx) {
    $pfxPath = Resolve-UnderRoot $Pfx
    if (-not (Test-Path $pfxPath)) { throw "no certificate at $pfxPath" }
    $common += @("/f", $pfxPath)
    if ($PfxPassword) { $common += @("/p", $PfxPassword) }
} else {
    throw "pass -Pfx (with -PfxPassword) or -Thumbprint, or use -SelfTest"
}

$signed = 0
foreach ($file in $files) {
    & $signtool @common $file.FullName | Out-Null
    if ($LASTEXITCODE -ne 0) { throw "signing failed: $($file.Name)" }
    $signed++
    Write-Host "signed $($file.Name)"
}
Write-Host ""
Write-Host "$signed image(s) signed and timestamped"
