<#
    Draws the installer's art from the same mark the app uses.

    NSIS wants 24-bit BMPs, so the shapes are painted here rather than shipped as a
    PNG: a header strip and the welcome panel, both on the window's own dark ground,
    with the plate on the accent. Nothing is loaded from the internet and nothing is
    checked in - the build draws what it needs, in the palette it is given.

    Usage:
        powershell -File tools/make-installer-art.ps1 -OutDir out/installer-art
        ... -Accent "#2a6de8"
#>
param(
    [string]$OutDir = "out/installer-art",
    [string]$Accent = "#2a6de8"
)

$ErrorActionPreference = "Stop"
Add-Type -AssemblyName System.Drawing

$root = Split-Path $PSScriptRoot -Parent
if (-not [System.IO.Path]::IsPathRooted($OutDir)) { $OutDir = Join-Path $root $OutDir }
New-Item -ItemType Directory -Force -Path $OutDir | Out-Null

function Color([string]$hex) { [System.Drawing.ColorTranslator]::FromHtml($hex) }
function Mix([System.Drawing.Color]$a, [System.Drawing.Color]$b, [double]$t) {
    [System.Drawing.Color]::FromArgb(
        255,
        [int]($a.R + ($b.R - $a.R) * $t),
        [int]($a.G + ($b.G - $a.G) * $t),
        [int]($a.B + ($b.B - $a.B) * $t))
}

$ground = Color "#0f0f14"
$ink = Color "#f4f4f8"
$muted = Color "#9aa0ad"
$accentColor = Color $Accent
$accentLight = Mix $accentColor ([System.Drawing.Color]::White) 0.35
$accentDark = Mix $accentColor ([System.Drawing.Color]::Black) 0.45

# A rounded rectangle path, since GDI+ only has the plain one.
function RoundedPath([System.Drawing.RectangleF]$rect, [double]$radius) {
    $path = New-Object System.Drawing.Drawing2D.GraphicsPath
    $d = $radius * 2
    $path.AddArc($rect.X, $rect.Y, $d, $d, 180, 90)
    $path.AddArc($rect.Right - $d, $rect.Y, $d, $d, 270, 90)
    $path.AddArc($rect.Right - $d, $rect.Bottom - $d, $d, $d, 0, 90)
    $path.AddArc($rect.X, $rect.Bottom - $d, $d, $d, 90, 90)
    $path.CloseFigure()
    return $path
}

# The mark: plate, aperture outline, inner square. Same three shapes as Logo.tsx.
function DrawMark([System.Drawing.Graphics]$g, [double]$cx, [double]$cy, [double]$size) {
    $half = $size / 2
    $plate = New-Object System.Drawing.RectangleF ($cx - $half), ($cy - $half), $size, $size
    $path = RoundedPath $plate ($size * 0.235)
    $brush = New-Object System.Drawing.Drawing2D.LinearGradientBrush(
        $plate, $accentLight, $accentDark, [System.Drawing.Drawing2D.LinearGradientMode]::ForwardDiagonal)
    $g.FillPath($brush, $path)
    $brush.Dispose()

    $inset = $size * 0.215
    $aperture = New-Object System.Drawing.RectangleF ($plate.X + $inset), ($plate.Y + $inset),
        ($size - 2 * $inset), ($size - 2 * $inset)
    $aperturePath = RoundedPath $aperture ($size * 0.147)
    $pen = New-Object System.Drawing.Pen ([System.Drawing.Color]::FromArgb(237, 255, 255, 255)), ($size * 0.041)
    $g.DrawPath($pen, $aperturePath)
    $pen.Dispose()
    $aperturePath.Dispose()

    $inner = $size * 0.188
    $square = New-Object System.Drawing.RectangleF ($cx - $inner / 2), ($cy - $inner / 2), $inner, $inner
    $squarePath = RoundedPath $square ($size * 0.0625)
    $fill = New-Object System.Drawing.SolidBrush ([System.Drawing.Color]::FromArgb(242, 255, 255, 255))
    $g.FillPath($fill, $squarePath)
    $fill.Dispose()
    $squarePath.Dispose()
    $path.Dispose()
}

function Save-Bmp([System.Drawing.Bitmap]$bitmap, [string]$name) {
    $path = Join-Path $OutDir $name
    $bitmap.Save($path, [System.Drawing.Imaging.ImageFormat]::Bmp)
    $bitmap.Dispose()
    Write-Host "wrote $path"
}

# Header: 150x57, mark on the left, wordmark beside it. NSIS keeps it small.
$header = New-Object System.Drawing.Bitmap 150, 57
$hg = [System.Drawing.Graphics]::FromImage($header)
$hg.SmoothingMode = [System.Drawing.Drawing2D.SmoothingMode]::AntiAlias
$hg.TextRenderingHint = [System.Drawing.Text.TextRenderingHint]::AntiAliasGridFit
$hg.Clear($ground)
DrawMark $hg 22 28.5 30
$font = New-Object System.Drawing.Font "Segoe UI Semibold", 11, ([System.Drawing.FontStyle]::Regular), ([System.Drawing.GraphicsUnit]::Pixel)
$brushInk = New-Object System.Drawing.SolidBrush $ink
$hg.DrawString("PrismShade", $font, $brushInk, 42, 14)
$fontSmall = New-Object System.Drawing.Font "Segoe UI", 9, ([System.Drawing.FontStyle]::Regular), ([System.Drawing.GraphicsUnit]::Pixel)
$brushMuted = New-Object System.Drawing.SolidBrush $muted
$hg.DrawString("setup", $fontSmall, $brushMuted, 43, 30)
$hg.Dispose()
Save-Bmp $header "header.bmp"

# Welcome panel: 164x314, mark high, name below, a line of accent.
$welcome = New-Object System.Drawing.Bitmap 164, 314
$wg = [System.Drawing.Graphics]::FromImage($welcome)
$wg.SmoothingMode = [System.Drawing.Drawing2D.SmoothingMode]::AntiAlias
$wg.TextRenderingHint = [System.Drawing.Text.TextRenderingHint]::AntiAliasGridFit
$wg.Clear($ground)
DrawMark $wg 82 96 74
$fontName = New-Object System.Drawing.Font "Segoe UI Semibold", 17, ([System.Drawing.FontStyle]::Regular), ([System.Drawing.GraphicsUnit]::Pixel)
$inkBrush = New-Object System.Drawing.SolidBrush $ink
$wg.DrawString("PrismShade", $fontName, $inkBrush, 22, 156)
$fontTag = New-Object System.Drawing.Font "Segoe UI", 11, ([System.Drawing.FontStyle]::Regular), ([System.Drawing.GraphicsUnit]::Pixel)
$mutedBrush = New-Object System.Drawing.SolidBrush $muted
$wg.DrawString("shader overlay for Roblox", $fontTag, $mutedBrush, 23, 180)

$bar = New-Object System.Drawing.SolidBrush $accentColor
$wg.FillRectangle($bar, 23, 208, 44, 3)
$wg.Dispose()
$bar.Dispose()
Save-Bmp $welcome "welcome.bmp"
