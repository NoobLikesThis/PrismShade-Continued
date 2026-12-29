<#
    Asks Microsoft Defender what it thinks of a build, without letting it act.

    Usage:
        powershell -NoProfile -ExecutionPolicy Bypass -File tools/check-defender.ps1
        ... -Path out/windows-x64 -Recurse

    Runs MpCmdRun with -DisableRemediation, so a detection is reported instead of
    quarantined: a scan that deletes the thing being tested tells you nothing about
    what was flagged. Then prints the threats Defender recorded for the path.

    Exit codes: 0 clean, 2 a detection, 3 Defender could not be asked.
#>
param(
    [string]$Path = "out/windows-x64",
    [switch]$Recurse,
    [int]$TimeoutSeconds = 600
)

$ErrorActionPreference = "Stop"
$root = Split-Path $PSScriptRoot -Parent

function Resolve-UnderRoot {
    param([string]$Candidate)
    if ([System.IO.Path]::IsPathRooted($Candidate)) { return $Candidate }
    return (Join-Path $root $Candidate)
}

$target = Resolve-UnderRoot $Path
if (-not (Test-Path $target)) {
    Write-Error "nothing to scan at $target"
    exit 3
}

$mp = Join-Path $env:ProgramFiles "Windows Defender\MpCmdRun.exe"
if (-not (Test-Path $mp)) {
    Write-Error "MpCmdRun.exe is not here: $mp"
    exit 3
}

$status = Get-MpComputerStatus -ErrorAction SilentlyContinue
if ($null -ne $status) {
    Write-Host "Defender: mode=$($status.AMRunningMode) realtime=$($status.RealTimeProtectionEnabled) signatures=$($status.AntivirusSignatureVersion)"
}

Write-Host "scanning $target ..."
$arguments = @("-Scan", "-ScanType", "3", "-File", $target, "-DisableRemediation")
if ($Recurse) { $arguments = @("-Scan", "-ScanType", "3", "-File", $target, "-DisableRemediation") }

$process = Start-Process -FilePath $mp -ArgumentList $arguments -NoNewWindow -Wait -PassThru
$code = $process.ExitCode

# MpCmdRun: 0 no threat, 2 threats found, anything else the scan itself failed.
switch ($code) {
    0 { $verdict = "clean" }
    2 { $verdict = "detected" }
    default { $verdict = "scan failed ($code)" }
}

Write-Host "MpCmdRun verdict: $verdict"

$detections = @()
$detections += Get-MpThreatDetection -ErrorAction SilentlyContinue |
    Where-Object { $_.Resources -join ";" -like "*$(Split-Path $target -Leaf)*" } |
    Select-Object InitialDetectionTime, ThreatID, @{n = "Resources"; e = { $_.Resources -join "; " } }

if ($detections.Count -gt 0) {
    Write-Host ""
    Write-Host "threats recorded for this path:"
    $detections | Format-List
}

if ($code -eq 2 -or $detections.Count -gt 0) { exit 2 }
if ($code -ne 0) { exit 3 }
exit 0
