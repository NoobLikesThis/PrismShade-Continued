$client = 'C:\Users\Kai\Downloads\WEAO-LIVE-WindowsPlayer-version-2c6fd5e09aaf4cfa\RobloxPlayerBeta.exe'
$mv     = 'C:\Users\Kai\Downloads\MV 2.7.1 version-2c6fd5e09aaf4cfa\eurotrucks2.exe'
$out    = 'C:\Users\Kai\Windows-prism-shade\refs\dump-mv3'

if (-not (Get-Process RobloxPlayerBeta -ErrorAction SilentlyContinue)) {
   Start-Process -FilePath $client -ArgumentList @('-task','StartGame','-placeId','920587237')
   Start-Sleep -Seconds 75
} else {
   Write-Host 'client already running'
}

python C:\Users\Kai\Windows-prism-shade\refs\dump_mv.py $mv $out 15
