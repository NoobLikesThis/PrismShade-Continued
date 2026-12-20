# Creates a fresh self-signed code-signing certificate, trusts it on this machine,
# and signs the built images with it. The certificate's private key stays in the
# certificate store: nothing is exported to a .pfx and no password exists anywhere.
# For a real release, use a CA-issued certificate and tools/sign-spoofed.ps1.
param(
   [string]$Path = "out/spoofed",
   [string[]]$Files
)
$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot -Parent
$subject = 'CN=PrismShade Builder ' + (Get-Date -Format 'MMddHHmm')
$cert = New-SelfSignedCertificate -Type CodeSigningCert -Subject $subject `
   -CertStoreLocation 'Cert:\LocalMachine\My' -KeyUsage DigitalSignature `
   -KeyExportPolicy NonExportable `
   -NotAfter (Get-Date).AddYears(2)
foreach ($store in @('Root','TrustedPublisher')) {
   $s = New-Object System.Security.Cryptography.X509Certificates.X509Store $store,'LocalMachine'
   $s.Open('ReadWrite'); $s.Add((New-Object System.Security.Cryptography.X509Certificates.X509Certificate2 $cert)); $s.Close()
}
Write-Output "cert=$($cert.Thumbprint)"
Write-Output "Sign with: powershell -File tools/sign-spoofed.ps1 -Thumbprint $($cert.Thumbprint)"

$targets = if ($Files) {
   $Files
} else {
   $target = Join-Path $root $Path
   if (-not (Test-Path $target)) { throw "nothing to sign at $target; pass -Path or -Files" }
   Get-ChildItem $target -Recurse -File |
      Where-Object { $_.Extension -in @('.exe','.dll') } |
      ForEach-Object { $_.FullName }
}
foreach ($file in $targets) {
   if (-not (Test-Path $file)) { Write-Warning "missing: $file"; continue }
   $result = Set-AuthenticodeSignature -FilePath $file -Certificate $cert -HashAlgorithm SHA256
   Write-Output ("{0} {1}" -f (Split-Path $file -Leaf), $result.Status)
}
