$ErrorActionPreference = 'Stop'
$subject = 'CN=PrismShade Builder ' + (Get-Date -Format 'MMddHHmm')
$cert = New-SelfSignedCertificate -Type CodeSigningCert -Subject $subject `
   -CertStoreLocation 'Cert:\LocalMachine\My' -KeyUsage DigitalSignature `
   -NotAfter (Get-Date).AddYears(2) -KeyExportPolicy Exportable
foreach ($store in @('Root','TrustedPublisher')) {
   $s = New-Object System.Security.Cryptography.X509Certificates.X509Store $store,'LocalMachine'
   $s.Open('ReadWrite'); $s.Add((New-Object System.Security.Cryptography.X509Certificates.X509Certificate2 $cert)); $s.Close()
}
$pfx = 'C:\Users\Kai\Windows-prism-shade\build-signing.pfx'
$pw = ConvertTo-SecureString -String 'prismshade' -Force -AsPlainText
Export-PfxCertificate -Cert $cert -FilePath $pfx -Password $pw | Out-Null
Write-Output "cert=$($cert.Thumbprint)"
foreach ($f in @('ps-dump-3.exe','ps-dump-2.exe','ps-dump-1.exe','ps-host-m.exe','ps-host-l.exe','ps-host-k.exe','ps-host-j.exe','ps-host-i.exe','ps-host-h.exe','ps-host-g.exe','ps-host-f.exe','ps-host-e.exe','ps-host-d.exe','ps-host-c.exe','ps-host-b.exe','ps-host.exe','PrismShadeDepthStub.dll','windows\build-msvc\artifacts\prismshade-injector.exe')) {
   $p = Join-Path 'C:\Users\Kai\Windows-prism-shade' $f
   if (Test-Path $p) { $r = Set-AuthenticodeSignature -FilePath $p -Certificate $cert -HashAlgorithm SHA256; Write-Output ("{0} {1}" -f $f, $r.Status) }
}
