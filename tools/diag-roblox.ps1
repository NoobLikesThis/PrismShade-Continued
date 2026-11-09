$ErrorActionPreference = 'SilentlyContinue'

Write-Output "=== roblox processes ==="
Get-Process RobloxPlayerBeta | Select-Object Id, Path | Format-List

Write-Output "=== installed client folders and proxy modules beside the exe ==="
$paths = @()
Get-Process RobloxPlayerBeta | ForEach-Object { if ($_.Path) { $paths += $_.Path } }
Get-ChildItem "$env:LOCALAPPDATA\Roblox\Versions" -Directory | ForEach-Object {
   $exe = Join-Path $_.FullName 'RobloxPlayerBeta.exe'
   if (Test-Path $exe) { $paths += $exe }
}
$paths | Sort-Object -Unique | ForEach-Object {
   Write-Output ("EXE {0}" -f $_)
   $dir = Split-Path $_
   foreach ($name in @('dxgi.dll', 'd3d11.dll', 'winmm.dll', 'version.dll', 'd3d9.dll', 'ReShade64.dll')) {
      $probe = Join-Path $dir $name
      if (Test-Path $probe) {
         $file = Get-Item $probe
         Write-Output ("   {0}  {1} bytes  {2}" -f $name, $file.Length, $file.LastWriteTime)
      }
   }
}

Write-Output "=== our binaries running right now ==="
Get-Process prismshade-injector, PrismShadeRuntime, prismshade_depth_target |
   Select-Object Id, ProcessName, Path | Format-List

Write-Output "=== recent application-log entries mentioning Roblox ==="
Get-WinEvent -FilterHashtable @{LogName = 'Application'; StartTime = (Get-Date).AddHours(-3) } |
   Where-Object { $_.Message -match 'RobloxPlayerBeta' } |
   Select-Object -First 5 |
   ForEach-Object {
      $first = ($_.Message -split "`r?`n")[0]
      Write-Output ("{0}  id={1}  {2}  :: {3}" -f $_.TimeCreated, $_.Id, $_.ProviderName, $first)
   }

Write-Output "=== roblox crash reports (last 3h) ==="
Get-ChildItem "$env:LOCALAPPDATA\Roblox\logs" -File |
   Where-Object { $_.LastWriteTime -gt (Get-Date).AddHours(-3) } |
   Sort-Object LastWriteTime -Descending |
   Select-Object -First 5 Name, Length, LastWriteTime | Format-Table -AutoSize
