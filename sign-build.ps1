$ErrorActionPreference = 'Stop'
$subject = 'CN=Dazed Local Build'
$files = @(
   'C:\Users\Kai\Windows-prism-shade\ps-host.exe',
   'C:\Users\Kai\Windows-prism-shade\ps-host-b.exe',
   'C:\Users\Kai\Windows-prism-shade\DazedDepthStub.dll',
   'C:\Users\Kai\Windows-prism-shade\windows\build-msvc\artifacts\dazed-injector.exe',
   'C:\Users\Kai\Windows-prism-shade\windows\build-msvc\artifacts\overlay.exe',
   'C:\Users\Kai\Windows-prism-shade\windows\build-msvc\artifacts\DazedProducer.dll',
   'C:\Users\Kai\Windows-prism-shade\out\launcher\target\release\dazed-injector.exe',
   'C:\Users\Kai\Windows-prism-shade\out\launcher\target\release\DazedProducer.dll'
)

$cert = Get-ChildItem Cert:\LocalMachine\My | Where-Object { $_.Subject -eq $subject } | Select-Object -First 1
if ($null -eq $cert) {
   $cert = New-SelfSignedCertificate -Type CodeSigningCert -Subject $subject `
      -CertStoreLocation 'Cert:\LocalMachine\My' -KeyUsage DigitalSignature `
      -NotAfter (Get-Date).AddYears(3)
   Write-Output "created $($cert.Thumbprint)"
} else {
   Write-Output "reusing $($cert.Thumbprint)"
}

foreach ($store in @('Root', 'TrustedPublisher')) {
   $path = "Cert:\LocalMachine\$store"
   $existing = Get-ChildItem $path | Where-Object { $_.Thumbprint -eq $cert.Thumbprint }
   if ($null -eq $existing) {
      $copy = New-Object System.Security.Cryptography.X509Certificates.X509Certificate2 $cert
      $storeObject = New-Object System.Security.Cryptography.X509Certificates.X509Store $store, 'LocalMachine'
      $storeObject.Open('ReadWrite')
      $storeObject.Add($copy)
      $storeObject.Close()
      Write-Output "trusted in $store"
   }
}

foreach ($file in $files) {
   if (-not (Test-Path $file)) { Write-Output "missing $file"; continue }
   $result = Set-AuthenticodeSignature -FilePath $file -Certificate $cert -HashAlgorithm SHA256
   Write-Output ("signed {0} -> {1}" -f (Split-Path $file -Leaf), $result.Status)
}
