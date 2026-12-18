param([Parameter(Mandatory = $true)][string]$Executable)
$ErrorActionPreference = "Stop"
$exe = (Resolve-Path -LiteralPath $Executable).Path
$reportPath = Join-Path $env:LOCALAPPDATA "PrismShade\bootstrap-last-run.json"
function Prepare-Kit {
   $process = Start-Process -FilePath $exe -ArgumentList "--prepare-only" -PassThru -Wait
   if ($process.ExitCode -ne 0) { throw "Preparation failed: $(Get-Content -LiteralPath $reportPath -Raw)" }
   $report = Get-Content -LiteralPath $reportPath -Raw | ConvertFrom-Json
   if (-not $report.success -or -not $report.preparedOnly -or $report.launcherPid -ne 0) { throw "Unexpected preparation report." }
   return $report.kit
}
$kit = Prepare-Kit
$manifest = Get-Content -LiteralPath (Join-Path $kit "manifest.json") -Raw | ConvertFrom-Json
foreach ($entry in $manifest.sha256.PSObject.Properties) {
   if ($entry.Name.EndsWith(".ini")) { continue }
   $actual = (Get-FileHash -LiteralPath (Join-Path $kit $entry.Name) -Algorithm SHA256).Hash.ToLowerInvariant()
   if ($actual -ne $entry.Value) { throw "Extracted hash mismatch: $($entry.Name)" }
}
$active = Get-Process -ErrorAction SilentlyContinue | Where-Object { $_.Path -and $_.Path.StartsWith($kit, [StringComparison]::OrdinalIgnoreCase) }
if ($active) { throw "Close the running PrismShade build before testing repair." }
$preset = Join-Path $kit "PrismShadePreset.ini"
$originalPreset = [IO.File]::ReadAllBytes($preset)
$probe = Join-Path $kit "prismshade-shaders\Shaders\Community\PrismShadeBootstrapControl.fx"
New-Item -ItemType Directory -Force -Path (Split-Path -Parent $probe) | Out-Null
$runtime = Join-Path $kit "dxgi.dll"
try {
   [IO.File]::AppendAllText($preset, "`r`n; single-exe-preservation-control`r`n")
   [IO.File]::WriteAllText($probe, "// bootstrap preservation control")
   $expectedPreset = (Get-FileHash -LiteralPath $preset -Algorithm SHA256).Hash
   $second = Prepare-Kit
   if ($second -ne $kit -or (Get-FileHash -LiteralPath $preset -Algorithm SHA256).Hash -ne $expectedPreset) { throw "Relaunch did not preserve the preset." }
   [IO.File]::WriteAllBytes($runtime, [byte[]]@(0))
   $repaired = Prepare-Kit
   if ($repaired -ne $kit) { throw "Repair changed the kit path." }
   if ((Get-FileHash -LiteralPath $runtime -Algorithm SHA256).Hash.ToLowerInvariant() -ne $manifest.sha256.'dxgi.dll') { throw "The corrupt runtime was not repaired." }
   if ((Get-FileHash -LiteralPath $preset -Algorithm SHA256).Hash -ne $expectedPreset -or -not (Test-Path -LiteralPath $probe)) { throw "Repair lost the preset or downloaded effects." }
   Write-Output "PASS: native single-EXE extraction, asset hashes, cached relaunch, runtime repair and preset/effect preservation"
   Write-Output "Kit: $kit"
} finally {
   [IO.File]::WriteAllBytes($preset, $originalPreset)
   Remove-Item -LiteralPath $probe -Force -ErrorAction SilentlyContinue
}
