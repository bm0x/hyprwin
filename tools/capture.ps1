param(
    [Parameter(Mandatory = $true)][string]$ClassName,
    [Parameter(Mandatory = $true)][string]$OutFile,
    [int]$Flag = 2
)

# Captures one window with PrintWindow, so whatever is drawn on top of it
# (other windows, the cursor) never ends up in the shot. Flag 2 is
# PW_RENDERFULLCONTENT. The window is located through EnumWindows rather than
# FindWindow: it finds hidden windows too, which matters when the shell has
# been dismissed with Esc.
Add-Type -AssemblyName System.Drawing
Add-Type @'
using System;
using System.Collections.Generic;
using System.Runtime.InteropServices;
using System.Text;

public static class HyprwinCapture {
    [StructLayout(LayoutKind.Sequential)]
    public struct RECT { public int Left, Top, Right, Bottom; }

    public delegate bool EnumProc(IntPtr handle, IntPtr data);

    [DllImport("user32.dll")]
    public static extern bool EnumWindows(EnumProc callback, IntPtr data);

    [DllImport("user32.dll", CharSet = CharSet.Unicode)]
    public static extern int GetClassName(IntPtr handle, StringBuilder text, int max);

    [DllImport("user32.dll")]
    public static extern bool GetWindowRect(IntPtr handle, out RECT rect);

    [DllImport("user32.dll")]
    public static extern bool PrintWindow(IntPtr handle, IntPtr hdc, uint flags);

    public static IntPtr FindByClass(string className) {
        IntPtr found = IntPtr.Zero;
        EnumWindows((handle, data) => {
            var name = new StringBuilder(256);
            GetClassName(handle, name, 256);
            if (name.ToString() != className)
                return true;
            found = handle;
            return false;
        }, IntPtr.Zero);
        return found;
    }
}
'@

$handle = [HyprwinCapture]::FindByClass($ClassName)
if ($handle -eq [IntPtr]::Zero) {
    throw "window class '$ClassName' not found"
}

$rect = New-Object HyprwinCapture+RECT
if (-not [HyprwinCapture]::GetWindowRect($handle, [ref]$rect)) {
    throw "GetWindowRect failed"
}

$width = $rect.Right - $rect.Left
$height = $rect.Bottom - $rect.Top
if ($width -le 0 -or $height -le 0) {
    throw "window has no size (${width}x${height})"
}

$bitmap = New-Object System.Drawing.Bitmap($width, $height)
$graphics = [System.Drawing.Graphics]::FromImage($bitmap)
$hdc = $graphics.GetHdc()
[void][HyprwinCapture]::PrintWindow($handle, $hdc, $Flag)
$graphics.ReleaseHdc($hdc)
$graphics.Dispose()

$directory = Split-Path -Parent $OutFile
if ($directory -and -not (Test-Path $directory)) {
    New-Item -ItemType Directory -Path $directory -Force | Out-Null
}

$bitmap.Save($OutFile, [System.Drawing.Imaging.ImageFormat]::Png)
$bitmap.Dispose()
Write-Output "saved $OutFile (${width}x${height})"
