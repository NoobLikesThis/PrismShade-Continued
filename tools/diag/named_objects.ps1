# Holds a named mutex and a named pipe server with chosen names, then idles.
# Used to test whether the Roblox client reacts to the controller's kernel objects.
param(
   [string]$Mutex = "Local\PrismShadeWindowsController",
   [string]$Pipe = "PrismShadeControl",
   [int]$Seconds = 24
)

$m = New-Object System.Threading.Mutex($false, $Mutex)
$p = New-Object System.IO.Pipes.NamedPipeServerStream($Pipe, [System.IO.Pipes.PipeDirection]::InOut)
$wait = $p.WaitForConnectionAsync()
Write-Host ("objects mutex={0} pipe={1}" -f $Mutex, $Pipe)
Start-Sleep -Seconds $Seconds
