$p = Get-Process RobloxPlayerBeta -ErrorAction SilentlyContinue | Sort-Object StartTime | Select-Object -Last 1
if (-not $p) { 'client gone'; exit 0 }
"pid=$($p.Id) threads=$($p.Threads.Count) window=$($p.MainWindowHandle)"
$p.Modules | Where-Object { $_.FileName -notmatch 'Windows|Roblox|WEAO' } |
    Select-Object ModuleName, FileName | Format-Table -AutoSize | Out-String
"mv=$([bool](Get-Process eurotrucks2 -ErrorAction SilentlyContinue))"
