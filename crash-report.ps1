# Pull the crash record for the client: WER buckets and the faulting module.
$ids = 1000, 1001, 1002
foreach ($id in $ids) {
   Write-Output "=== EVENT $id ==="
   Get-WinEvent -FilterHashtable @{ LogName = 'Application'; Id = $id; StartTime = (Get-Date).AddDays(-2) } -ErrorAction SilentlyContinue |
      Where-Object { $_.Message -match 'RobloxPlayerBeta' } |
      Select-Object -First 4 |
      ForEach-Object {
         $lines = ($_.Message -split "`r?`n") | Where-Object { $_.Trim().Length -gt 0 }
         Write-Output (($lines | Select-Object -First 10) -join ' | ')
      }
}
Write-Output "=== WER REPORT DIRS (today) ==="
$dirs = Get-ChildItem "$env:LOCALAPPDATA\Roblox\logs" -ErrorAction SilentlyContinue |
   Sort-Object LastWriteTime -Descending | Select-Object -First 5
foreach ($d in $dirs) { Write-Output ("LOG " + $d.Name + " " + $d.LastWriteTime + " " + $d.Length) }
