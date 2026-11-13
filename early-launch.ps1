# Starts the client suspended, loads ReShade as a module before the client has
# run a single instruction, then resumes it.  MV's in-client module expects the
# ReShade runtime to be present while the device is created; loading it from a
# running client is too late for ReShade to install anything.
param(
    [string]$Client = 'C:\Users\Kai\Downloads\WEAO-LIVE-WindowsPlayer-version-4ea8e85481e34f46\RobloxPlayerBeta.exe',
    [string]$Dll    = 'C:\Users\Kai\Windows-prism-shade\out\launcher-kit\client\dxgi.dll',
    [string]$Injector = 'C:\Users\Kai\Windows-prism-shade\windows\build-msvc\artifacts\prismshade-injector.exe',
    [int]$Seconds = 40
)
$ErrorActionPreference = 'Stop'

Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
public static class Suspended {
  [StructLayout(LayoutKind.Sequential, CharSet=CharSet.Unicode)]
  public struct STARTUPINFO {
    public int cb; public string lpReserved; public string lpDesktop; public string lpTitle;
    public int dwX, dwY, dwXSize, dwYSize, dwXCountChars, dwYCountChars, dwFillAttribute, dwFlags;
    public short wShowWindow, cbReserved2; public IntPtr lpReserved2, hStdInput, hStdOutput, hStdError;
  }
  [StructLayout(LayoutKind.Sequential)]
  public struct PROCESS_INFORMATION { public IntPtr hProcess, hThread; public int dwProcessId, dwThreadId; }
  [DllImport("kernel32.dll", CharSet=CharSet.Unicode, SetLastError=true)]
  public static extern bool CreateProcess(string app, string cmd, IntPtr pa, IntPtr ta, bool inherit,
     uint flags, IntPtr env, string dir, ref STARTUPINFO si, out PROCESS_INFORMATION pi);
  [DllImport("kernel32.dll", SetLastError=true)] public static extern uint ResumeThread(IntPtr thread);
  [DllImport("kernel32.dll", SetLastError=true)] public static extern bool CloseHandle(IntPtr handle);
}
'@

$si = New-Object Suspended+STARTUPINFO
$si.cb = [System.Runtime.InteropServices.Marshal]::SizeOf($si)
$pi = New-Object Suspended+PROCESS_INFORMATION
$dir = Split-Path $Client -Parent
$ok = [Suspended]::CreateProcess($Client, $null, [IntPtr]::Zero, [IntPtr]::Zero, $false,
    0x00000004, [IntPtr]::Zero, $dir, [ref]$si, [ref]$pi)
if (-not $ok) { throw "CreateProcess failed: $([System.Runtime.InteropServices.Marshal]::GetLastWin32Error())" }
Write-Output "suspended pid=$($pi.dwProcessId)"

$load = Start-Process -FilePath $Injector -ArgumentList @('loader', $pi.dwProcessId, $Dll) -NoNewWindow -Wait -PassThru
Write-Output "loader exit=$($load.ExitCode)"

[Suspended]::ResumeThread($pi.hThread) | Out-Null
Write-Output "resumed"
Start-Sleep -Seconds $Seconds
$alive = Get-Process -Id $pi.dwProcessId -ErrorAction SilentlyContinue
Write-Output "alive=$([bool]$alive)"
[Suspended]::CloseHandle($pi.hThread) | Out-Null
[Suspended]::CloseHandle($pi.hProcess) | Out-Null
