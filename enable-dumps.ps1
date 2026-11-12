$ErrorActionPreference = 'Stop'
$key = 'HKLM:\SOFTWARE\Microsoft\Windows\Windows Error Reporting\LocalDumps\RobloxPlayerBeta.exe'
New-Item -Path $key -Force | Out-Null
Set-ItemProperty -Path $key -Name DumpFolder -Value 'C:\Users\Kai\Windows-prism-shade\out\dumps'
Set-ItemProperty -Path $key -Name DumpType -Value 2 -Type DWord
Set-ItemProperty -Path $key -Name DumpCount -Value 10 -Type DWord
Get-ItemProperty -Path $key | Format-List DumpFolder, DumpType, DumpCount
