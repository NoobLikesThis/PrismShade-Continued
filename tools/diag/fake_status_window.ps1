# Creates one top-level window with a chosen class name and title, then idles.
# Used to test whether the Roblox client reacts to the controller's window names.
param(
   [string]$ClassName = "PrismShadeController",
   [string]$Title = "PrismShade",
   [int]$Seconds = 20
)

$source = @'
using System;
using System.Runtime.InteropServices;

public class NamedWindow
{
    [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
    public struct WNDCLASS
    {
        public uint style;
        public IntPtr lpfnWndProc;
        public int cbClsExtra;
        public int cbWndExtra;
        public IntPtr hInstance;
        public IntPtr hIcon;
        public IntPtr hCursor;
        public IntPtr hbrBackground;
        public string lpszMenuName;
        public string lpszClassName;
    }

    [UnmanagedFunctionPointer(CallingConvention.Winapi)]
    public delegate IntPtr WndProcDelegate(IntPtr hWnd, uint msg, IntPtr wParam, IntPtr lParam);

    [DllImport("user32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    public static extern ushort RegisterClassW(ref WNDCLASS cls);

    [DllImport("user32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    public static extern IntPtr CreateWindowExW(uint exStyle, string className, string title, uint style,
        int x, int y, int width, int height, IntPtr parent, IntPtr menu, IntPtr instance, IntPtr param);

    [DllImport("user32.dll")]
    public static extern IntPtr DefWindowProcW(IntPtr hWnd, uint msg, IntPtr wParam, IntPtr lParam);

    [DllImport("user32.dll")]
    public static extern bool DestroyWindow(IntPtr hWnd);

    public static IntPtr Create(string className, string title)
    {
        WndProcDelegate proc = new WndProcDelegate(DefWindowProcW);
        IntPtr procPtr = Marshal.GetFunctionPointerForDelegate(proc);
        WNDCLASS cls = new WNDCLASS();
        cls.lpfnWndProc = procPtr;
        cls.lpszClassName = className;
        cls.hInstance = Marshal.GetHINSTANCE(typeof(NamedWindow).Module);
        if (RegisterClassW(ref cls) == 0)
            throw new System.ComponentModel.Win32Exception(Marshal.GetLastWin32Error());
        IntPtr hwnd = CreateWindowExW(0, className, title, 0x00CF0000, 0, 0, 0, 0,
            IntPtr.Zero, IntPtr.Zero, cls.hInstance, IntPtr.Zero);
        if (hwnd == IntPtr.Zero)
            throw new System.ComponentModel.Win32Exception(Marshal.GetLastWin32Error());
        GC.KeepAlive(proc);
        return hwnd;
    }
}
'@

Add-Type -TypeDefinition $source -Language CSharp
$hwnd = [NamedWindow]::Create($ClassName, $Title)
Write-Host ("window class={0} title={1} hwnd={2}" -f $ClassName, $Title, $hwnd)
Start-Sleep -Seconds $Seconds
[NamedWindow]::DestroyWindow($hwnd) | Out-Null
