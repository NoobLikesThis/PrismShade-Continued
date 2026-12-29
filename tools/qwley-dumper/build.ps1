# Builds the offset dumper with whichever MSVC toolset is installed.
# Output: tools/build/dumper/<Configuration>/dumper.exe
param([ValidateSet('Release', 'Debug')][string]$Configuration = 'Release')

$ErrorActionPreference = 'Stop'
$vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
if (-not (Test-Path $vswhere)) {
    $vswhere = Join-Path $env:ProgramFiles 'Microsoft Visual Studio\Installer\vswhere.exe'
}
if (-not (Test-Path $vswhere)) { throw 'vswhere.exe not found; install Visual Studio with the C++ workload.' }

$msbuild = & $vswhere -latest -requires Microsoft.Component.MSBuild -find 'MSBuild\**\Bin\MSBuild.exe' |
    Select-Object -First 1
if (-not $msbuild) { throw 'MSBuild.exe not found; install the Visual Studio C++ build tools.' }

$project = Join-Path $PSScriptRoot 'dumper.sln'
& $msbuild $project -t:Build -p:Configuration=$Configuration -p:Platform=x64 -m -v:m -nologo
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

$exe = Join-Path $PSScriptRoot ("..\build\dumper\{0}\dumper.exe" -f $Configuration)
Write-Host "built $exe"
