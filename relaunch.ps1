Start-Process 'roblox://experiences/start?placeId=920587237'
Start-Sleep -Seconds 30
$p = Get-Process RobloxPlayerBeta -ErrorAction SilentlyContinue |
   Sort-Object StartTime -Descending | Select-Object -First 1
if ($p) { Write-Output ("clean client pid=" + $p.Id + " responding=" + $p.Responding) }
else { Write-Output 'no client started' }
