param(
   [Parameter(Mandatory = $true)][string]$Archive,
   [string]$Output = "out\PrismShade.exe"
)
$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $PSScriptRoot
$archivePath = (Resolve-Path -LiteralPath $Archive).Path
$outputPath = if ([IO.Path]::IsPathRooted($Output)) { [IO.Path]::GetFullPath($Output) } else { [IO.Path]::GetFullPath((Join-Path (Get-Location).Path $Output)) }
$outputDir = Split-Path -Parent $outputPath
New-Item -ItemType Directory -Force -Path $outputDir | Out-Null
$compiler = Join-Path $env:WINDIR "Microsoft.NET\Framework64\v4.0.30319\csc.exe"
if (-not (Test-Path -LiteralPath $compiler)) { throw "The Windows .NET Framework C# compiler is required." }
$archiveHash = (Get-FileHash -LiteralPath $archivePath -Algorithm SHA256).Hash.ToLowerInvariant()
$bundleInfo = Join-Path $outputDir "PrismShadeBundleInfo.cs"
[IO.File]::WriteAllText($bundleInfo, "internal static class BundleInfo { internal const string ArchiveSha256 = `"$archiveHash`"; }")
$pending = $outputPath + ".pending.exe"
$arguments = @(
   "/nologo", "/optimize+", "/target:winexe", "/platform:x64",
   "/reference:System.IO.Compression.dll", "/reference:System.IO.Compression.FileSystem.dll",
   "/reference:System.Web.Extensions.dll", "/reference:System.Windows.Forms.dll",
   "/win32icon:$root\launcher\src-tauri\icons\icon.ico",
   "/resource:$archivePath,PrismShade.Payload.zip",
   "/out:$pending", "$root\windows\bootstrap\PrismShadeBootstrap.cs", $bundleInfo
)
& $compiler @arguments
if ($LASTEXITCODE -ne 0) { throw "Single-EXE compilation failed." }
Move-Item -LiteralPath $pending -Destination $outputPath -Force
(Get-FileHash -LiteralPath $outputPath -Algorithm SHA256).Hash.ToLowerInvariant() + "  " + [IO.Path]::GetFileName($outputPath) | Set-Content -LiteralPath ($outputPath + ".sha256") -Encoding ASCII
Write-Output "Built single-EXE delivery: $outputPath"
