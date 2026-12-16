# Draws icon.png (128x128): a minimalist low-profile "fit" USB flash drive (short rounded back, mostly plug),
# diagonal with the plug pointing up-right.
#   powershell -NoProfile -ExecutionPolicy Bypass -File make_icons.ps1 [-Variant A|B] [-Preview]
# -Preview writes icon-preview.png with the variants side by side instead of icon.png.
param([string]$Variant = 'B', [switch]$Preview)
Add-Type -AssemblyName System.Drawing
$dir = Split-Path -Parent $MyInvocation.MyCommand.Path

function C([int]$r, [int]$g, [int]$b, [int]$a = 255) { [System.Drawing.Color]::FromArgb($a, $r, $g, $b) }

# Rectangle with separate radii for the left (back) and right (front) corners.
function New-Shape([float]$x, [float]$y, [float]$w, [float]$h, [float]$rl, [float]$rr) {
    $p = New-Object System.Drawing.Drawing2D.GraphicsPath
    if ($rl -gt 0) { $p.AddArc($x, $y, 2 * $rl, 2 * $rl, 180, 90) } else { $p.AddLine($x, $y, $x, $y) }
    if ($rr -gt 0) {
        $p.AddArc($x + $w - 2 * $rr, $y, 2 * $rr, 2 * $rr, 270, 90)
        $p.AddArc($x + $w - 2 * $rr, $y + $h - 2 * $rr, 2 * $rr, 2 * $rr, 0, 90)
    } else { $p.AddLine($x + $w, $y, $x + $w, $y + $h) }
    if ($rl -gt 0) { $p.AddArc($x, $y + $h - 2 * $rl, 2 * $rl, 2 * $rl, 90, 90) } else { $p.AddLine($x, $y + $h, $x, $y + $h) }
    $p.CloseFigure()
    return $p
}

# bg: background; body: plastic back; plug: metal plug; detail: plug holes and lanyard hole (cut-outs)
$variants = @{
    'A' = @{ bg1 = (C 255 255 255); bg2 = (C 236 243 252); body = (C 0 112 210);  plug = (C 0 112 210);  detail = (C 255 255 255); seam = (C 255 255 255) }
    'B' = @{ bg1 = (C 0 128 226);   bg2 = (C 0 88 178);    body = (C 255 255 255); plug = (C 255 255 255); detail = (C 0 108 205);   seam = (C 0 108 205) }
}

function Draw-Icon($g, $v, [float]$s) {   # s = scale, 1 = 128px
    $rect = New-Object System.Drawing.RectangleF 0, 0, (128 * $s), (128 * $s)
    $bg = New-Object System.Drawing.Drawing2D.LinearGradientBrush $rect, $v.bg1, $v.bg2, 90
    $g.FillRectangle($bg, $rect)

    $st = $g.Save()
    $g.TranslateTransform(64 * $s, 64 * $s)
    $g.RotateTransform(-45)
    $g.ScaleTransform(1.3, 1.3)   # drive size in the frame
    # Drawn horizontally, centred on (0,0): back on the left, plug on the right. 64 x 42 overall (about 1.5 : 1).
    $h = 42 * $s; $L = 64 * $s; $x0 = -$L / 2; $y0 = -$h / 2
    $backW = 24 * $s
    $ph = 36 * $s                                # plug a little narrower than the back
    $plugX = $x0 + $backW
    $body = New-Object System.Drawing.SolidBrush $v.body
    $plug = New-Object System.Drawing.SolidBrush $v.plug
    $cut  = New-Object System.Drawing.SolidBrush $v.detail
    $seam = New-Object System.Drawing.Pen $v.seam, (3 * $s)

    $g.FillPath($plug, (New-Shape ($plugX - 4 * $s) (-$ph / 2) ($L - $backW + 4 * $s) $ph 0 (3 * $s)))
    $g.FillPath($body, (New-Shape $x0 $y0 $backW $h (14 * $s) 0))
    # seam between back and plug
    $g.DrawLine($seam, $plugX, (-$ph / 2), $plugX, ($ph / 2))
    # two square holes on the plug
    $hx = $plugX + 18 * $s
    $g.FillRectangle($cut, $hx, -11 * $s, 9 * $s, 7 * $s)
    $g.FillRectangle($cut, $hx, 4 * $s, 9 * $s, 7 * $s)
    # lanyard slot at the back
    $g.FillPath($cut, (New-Shape ($x0 + 7 * $s) (-7 * $s) (6 * $s) (14 * $s) (3 * $s) (3 * $s)))
    $g.Restore($st)
}

function New-Graphics($bmp) {
    $g = [System.Drawing.Graphics]::FromImage($bmp)
    $g.SmoothingMode = 'AntiAlias'
    $g.PixelOffsetMode = 'HighQuality'
    $g.TextRenderingHint = 'AntiAliasGridFit'
    return $g
}

if ($Preview) {
    $bmp = New-Object System.Drawing.Bitmap 620, 470
    $g = New-Graphics $bmp
    $g.Clear((C 245 245 245))
    $font = New-Object System.Drawing.Font 'Segoe UI Semibold', 26, ([System.Drawing.FontStyle]::Regular), ([System.Drawing.GraphicsUnit]::Pixel)
    $ink = New-Object System.Drawing.SolidBrush (C 40 40 40)
    $i = 0
    foreach ($k in 'A', 'B') {
        $x = 30 + $i * 300
        $g.DrawString($k, $font, $ink, $x + 116, 8)
        $s2 = $g.Save(); $g.TranslateTransform($x, 48); Draw-Icon $g $variants[$k] 2; $g.Restore($s2)
        $s2 = $g.Save(); $g.TranslateTransform($x + 64, 320); Draw-Icon $g $variants[$k] 1; $g.Restore($s2)
        $i++
    }
    $g.Dispose(); $bmp.Save("$dir\icon-preview.png", [System.Drawing.Imaging.ImageFormat]::Png); $bmp.Dispose()
    Write-Output "wrote icon-preview.png"
} else {
    $bmp = New-Object System.Drawing.Bitmap 128, 128
    $g = New-Graphics $bmp
    Draw-Icon $g $variants[$Variant] 1
    $g.Dispose(); $bmp.Save("$dir\icon.png", [System.Drawing.Imaging.ImageFormat]::Png); $bmp.Dispose()
    Write-Output "wrote icon.png (variant $Variant)"
}
