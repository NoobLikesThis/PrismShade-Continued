$root = 'C:\Users\Kai\Windows-prism-shade'
$client = 'C:\Users\Kai\Downloads\WEAO-LIVE-WindowsPlayer-version-2c6fd5e09aaf4cfa\RobloxPlayerBeta.exe'
$mvDir = 'C:\Users\Kai\Downloads\MV 2.7.1 version-2c6fd5e09aaf4cfa'
$mv = Join-Path $mvDir 'eurotrucks2.exe'
$out = Join-Path $root 'refs\mv-footprint.txt'

Get-Process RobloxPlayerBeta -ErrorAction SilentlyContinue | Stop-Process -Force
Get-Process eurotrucks2 -ErrorAction SilentlyContinue | Stop-Process -Force
Start-Sleep -Seconds 3
Start-Process -FilePath $client -ArgumentList @('-task','StartGame','-placeId','920587237')
Start-Sleep -Seconds 110
$cp = Get-Process RobloxPlayerBeta -ErrorAction SilentlyContinue | Sort-Object StartTime | Select-Object -Last 1
if (-not $cp) { 'no client'; exit 1 }
"pid $($cp.Id)"
$before = @()
try { $before = (Get-Process -Id $cp.Id).Modules | ForEach-Object { $_.ModuleName } } catch { "modules-before-failed=$($_.Exception.Message)" }
Start-Process -FilePath $mv -WorkingDirectory $mvDir
Start-Sleep -Seconds 40
$mvp = Get-Process eurotrucks2 -ErrorAction SilentlyContinue
"mv-running=$([bool]$mvp)"
$after = @()
try { $after = (Get-Process -Id $cp.Id).Modules | ForEach-Object { $_.ModuleName } } catch { "modules-after-failed=$($_.Exception.Message)" }
"modules-before=$($before.Count) modules-after=$($after.Count)"
$new = Compare-Object $before $after | Where-Object { $_.SideIndicator -eq '=>' } | ForEach-Object { $_.InputObject }
"new-modules=$($new -join ',')"
"alive=$([bool](Get-Process -Id $cp.Id -ErrorAction SilentlyContinue))"
"window=$((Get-Process -Id $cp.Id -ErrorAction SilentlyContinue).MainWindowHandle)"
Get-ChildItem $mvDir | Where-Object { $_.Name -match 'log|txt|ini' } | Select-Object Name,Length,LastWriteTime | Out-String
