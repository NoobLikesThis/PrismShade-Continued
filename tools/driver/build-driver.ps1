# Builds the kernel memory provider (psdrv.sys) and its user-mode client (pskm.exe)
# against a locally installed WDK / MSVC.  Does not load, sign or install anything.
#
# Portable by design: the kit root comes from the registry, the WDK version is
# whichever Include\<ver>\km\ntddk.h reports, and vswhere is found in either
# Program Files.  On a fresh machine the prerequisites are:
#   - Windows SDK (comes with the VS C++ workload)
#   - WDK: winget install --id Microsoft.WindowsWDK.10.0.26100 -e
#   - Visual Studio with "Desktop development with C++"
param(
   [switch]$UserOnly
)

$ErrorActionPreference = "Stop"

$here = Split-Path -Parent $MyInvocation.MyCommand.Path
$root = (Resolve-Path (Join-Path $here "..\..")).Path
$src  = Join-Path $root "windows\driver"
$out  = Join-Path $root "windows\build-hardened\driver"
New-Item -ItemType Directory -Force -Path $out | Out-Null

function Get-KitRoot {
   $candidates = @()
   foreach ($view in @(
         "HKLM:\SOFTWARE\Microsoft\Windows Kits\Installed Roots",
         "HKLM:\SOFTWARE\WOW6432Node\Microsoft\Windows Kits\Installed Roots")) {
      try {
         $value = (Get-ItemProperty -Path $view -Name KitsRoot10 -ErrorAction Stop).KitsRoot10
         if ($value) { $candidates += $value.TrimEnd('\') }
      } catch { }
   }
   foreach ($programFiles in @(${env:ProgramFiles(x86)}, $env:ProgramFiles)) {
      if ($programFiles) { $candidates += (Join-Path $programFiles "Windows Kits\10") }
   }
   foreach ($candidate in $candidates) {
      if ($candidate -and (Test-Path $candidate)) { return $candidate }
   }
   return $null
}

function Find-VsWhere {
   foreach ($programFiles in @(${env:ProgramFiles(x86)}, $env:ProgramFiles)) {
      if (-not $programFiles) { continue }
      $candidate = Join-Path $programFiles "Microsoft Visual Studio\Installer\vswhere.exe"
      if (Test-Path $candidate) { return $candidate }
   }
   return $null
}

$kits = Get-KitRoot
if (-not $kits -and -not $UserOnly) {
   throw "Windows Kits not found. Install the Windows SDK, then the WDK: winget install --id Microsoft.WindowsWDK.10.0.26100 -e"
}

$kmVer = $null
$kmInc = $null
$kmLib = $null
if (-not $UserOnly) {
   $kmVer = Get-ChildItem (Join-Path $kits "Include") -Directory -ErrorAction SilentlyContinue |
      Where-Object { Test-Path (Join-Path $_.FullName "km\ntddk.h") } |
      Sort-Object Name -Descending | Select-Object -First 1
   if (-not $kmVer) {
      throw "WDK kernel headers not found under $kits\Include. Install the WDK: winget install --id Microsoft.WindowsWDK.10.0.26100 -e (or pass -UserOnly to build just pskm.exe)."
   }
   $kmInc = Join-Path $kmVer.FullName "km"
   $kmLib = Join-Path $kits "Lib\$($kmVer.Name)\km\x64"
   if (-not (Test-Path (Join-Path $kmLib "ntoskrnl.lib"))) {
      throw "WDK kernel libs not found: $kmLib. The installed WDK must match an installed SDK version."
   }
}

$vswhere = Find-VsWhere
if (-not $vswhere) {
   throw "vswhere not found; install Visual Studio with the 'Desktop development with C++' workload"
}
$vsPath = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (-not $vsPath) {
   throw "MSVC toolset not found; install the 'Desktop development with C++' workload"
}
$vcvars = Join-Path $vsPath "VC\Auxiliary\Build\vcvars64.bat"
if (-not (Test-Path $vcvars)) { throw "vcvars64.bat not found: $vcvars" }

if ($kmVer) { Write-Host "WDK:  $($kmVer.Name)" } else { Write-Host "WDK:  not required for -UserOnly" }
Write-Host "Kit:  $kits"
Write-Host "MSVC: $vsPath"
Write-Host "Out:  $out"

$userCmd = "cl /nologo /TC /W3 /O2 /D_CRT_SECURE_NO_WARNINGS /I`"$src`" /Fo`"$out\pskm.obj`" `"$src\pskm.c`" /link /SUBSYSTEM:CONSOLE /OUT:`"$out\pskm.exe`""
$kernelCmd = "cl /nologo /c /TC /W3 /O1 /GS- /Gs9999999 /Zl /D_AMD64_ /DWIN64 /D_WIN64 /DNT=1 /I`"$kmInc`" /Fo`"$out\psdrv.obj`" `"$src\psdrv.c`" && " +
   "link /nologo /DRIVER:WDM /SUBSYSTEM:NATIVE /ENTRY:DriverEntry /NODEFAULTLIB /LIBPATH:`"$kmLib`" /OUT:`"$out\psdrv.sys`" `"$out\psdrv.obj`" ntoskrnl.lib BufferOverflowK.lib"

function Invoke-Cl([string]$command) {
   $line = "call `"$vcvars`" >nul && $command"
   $proc = Start-Process -FilePath "cmd.exe" -ArgumentList "/c", $line -NoNewWindow -Wait -PassThru
   if ($proc.ExitCode -ne 0) { throw "build step failed (rc=$($proc.ExitCode)): $command" }
}

Invoke-Cl $userCmd
if (-not $UserOnly) { Invoke-Cl $kernelCmd }

Get-ChildItem $out -Include *.sys, *.exe -File | ForEach-Object { Write-Host ("  {0,-12} {1,8} bytes" -f $_.Name, $_.Length) }

if (-not $UserOnly) {
   Write-Host ""
   Write-Host "Loading requires a signed driver. Options:"
   Write-Host "  1) test-sign (admin, then reboot):"
   Write-Host "       bcdedit /set testsigning on"
   Write-Host "       makecert/signtool the .sys with a test cert, or use the WDK's inf2cat + signtool test-sign"
   Write-Host "  2) WHQL/EV-signed certificate for production machines (DSE will accept it without test mode)"
   Write-Host "  3) the WDK's Driver Test / 'devcon install' path on a machine with test signing already on"
   Write-Host ""
   Write-Host "Then, elevated:"
   Write-Host "  sc create DxCache type= kernel binPath= `"$out\psdrv.sys`""
   Write-Host "  sc start DxCache"
   Write-Host "  $out\pskm.exe --self-test"
}
