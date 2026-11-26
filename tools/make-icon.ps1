# Generates builder.ico (SetupBuilder's application icon): a blue rounded tile
# with a package and a download arrow, rendered at every standard icon size and
# stored as PNG frames (supported by Windows Vista and later).
param([string]$Out = (Join-Path $PSScriptRoot '..\builder.ico'))
Add-Type -AssemblyName System.Drawing

function New-Frame([int]$size) {
    $bmp = New-Object System.Drawing.Bitmap $size, $size, ([System.Drawing.Imaging.PixelFormat]::Format32bppArgb)
    $g = [System.Drawing.Graphics]::FromImage($bmp)
    $g.SmoothingMode = 'AntiAlias'
    $g.PixelOffsetMode = 'HighQuality'
    $s = $size / 256.0

    # Rounded tile with a vertical gradient
    $r = 56 * $s; $pad = 8 * $s; $w = $size - 2 * $pad
    $tile = New-Object System.Drawing.Drawing2D.GraphicsPath
    $tile.AddArc($pad, $pad, $r, $r, 180, 90)
    $tile.AddArc($pad + $w - $r, $pad, $r, $r, 270, 90)
    $tile.AddArc($pad + $w - $r, $pad + $w - $r, $r, $r, 0, 90)
    $tile.AddArc($pad, $pad + $w - $r, $r, $r, 90, 90)
    $tile.CloseFigure()
    $grad = New-Object System.Drawing.Drawing2D.LinearGradientBrush (New-Object System.Drawing.PointF 0, $pad), (New-Object System.Drawing.PointF 0, ($pad + $w)), ([System.Drawing.Color]::FromArgb(255, 52, 140, 245)), ([System.Drawing.Color]::FromArgb(255, 10, 70, 170))
    $g.FillPath($grad, $tile)

    # Package (box) outline
    $white = [System.Drawing.Color]::White
    $pen = New-Object System.Drawing.Pen $white, ([Math]::Max(1.5, 14 * $s))
    $pen.LineJoin = 'Round'
    $g.DrawRectangle($pen, 62 * $s, 118 * $s, 132 * $s, 86 * $s)
    $lid = New-Object System.Drawing.SolidBrush ([System.Drawing.Color]::FromArgb(110, 255, 255, 255))
    $g.FillRectangle($lid, 62 * $s, 118 * $s, 132 * $s, 26 * $s)

    # Download arrow into the box
    $arrow = New-Object System.Drawing.Pen $white, ([Math]::Max(1.5, 18 * $s))
    $arrow.StartCap = 'Round'; $arrow.EndCap = 'Round'; $arrow.LineJoin = 'Round'
    $g.DrawLine($arrow, 128 * $s, 44 * $s, 128 * $s, 150 * $s)
    $g.DrawLines($arrow, [System.Drawing.PointF[]]@((New-Object System.Drawing.PointF (94 * $s), (116 * $s)), (New-Object System.Drawing.PointF (128 * $s), (150 * $s)), (New-Object System.Drawing.PointF (162 * $s), (116 * $s))))

    $g.Dispose()
    $ms = New-Object System.IO.MemoryStream
    $bmp.Save($ms, [System.Drawing.Imaging.ImageFormat]::Png)
    $bmp.Dispose()
    return , $ms.ToArray()
}

$sizes = 16, 20, 24, 32, 40, 48, 64, 128, 256
$frames = foreach ($sz in $sizes) { , (New-Frame $sz) }
$fs = [System.IO.File]::Create($Out)
$bw = New-Object System.IO.BinaryWriter $fs
$bw.Write([UInt16]0); $bw.Write([UInt16]1); $bw.Write([UInt16]$sizes.Count)   # ICONDIR
$offset = 6 + 16 * $sizes.Count
for ($i = 0; $i -lt $sizes.Count; $i++) {                                        # ICONDIRENTRY
    $dim = if ($sizes[$i] -ge 256) { 0 } else { $sizes[$i] }
    $bw.Write([byte]$dim); $bw.Write([byte]$dim); $bw.Write([byte]0); $bw.Write([byte]0)
    $bw.Write([UInt16]1); $bw.Write([UInt16]32)
    $bw.Write([UInt32]$frames[$i].Length); $bw.Write([UInt32]$offset)
    $offset += $frames[$i].Length
}
foreach ($f in $frames) { $bw.Write($f) }
$bw.Close()
"Wrote $Out ($((Get-Item $Out).Length) bytes, sizes: $($sizes -join ', '))"
