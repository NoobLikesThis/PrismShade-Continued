# An accidental click in a console window puts it into QuickEdit select mode, and
# Windows then blocks every write from the program until the selection is cleared.
# To the user the window looks frozen on its last line while the test is in fact
# still running.  This turns QuickEdit off for the console we are running in, so a
# stray click cannot stall a run.  Silent no-op when there is no console to change.
$signature = @'
using System;
using System.Runtime.InteropServices;

public static class ConsoleMode
{
    [DllImport("kernel32.dll", SetLastError = true)]
    public static extern IntPtr GetStdHandle(int nStdHandle);

    [DllImport("kernel32.dll", SetLastError = true)]
    public static extern bool GetConsoleMode(IntPtr hConsoleHandle, out uint lpMode);

    [DllImport("kernel32.dll", SetLastError = true)]
    public static extern bool SetConsoleMode(IntPtr hConsoleHandle, uint dwMode);
}
'@

Add-Type -TypeDefinition $signature -ErrorAction SilentlyContinue

$STD_INPUT_HANDLE = -10
$ENABLE_QUICK_EDIT_MODE = 0x0040
$ENABLE_EXTENDED_FLAGS = 0x0080

$handle = [ConsoleMode]::GetStdHandle($STD_INPUT_HANDLE)
$mode = 0
if ([ConsoleMode]::GetConsoleMode($handle, [ref]$mode)) {
    # The extended-flags bit has to be set for the QuickEdit bit to take effect.
    $updated = ($mode -band (-bnot $ENABLE_QUICK_EDIT_MODE)) -bor $ENABLE_EXTENDED_FLAGS
    [void][ConsoleMode]::SetConsoleMode($handle, $updated)
}

exit 0
