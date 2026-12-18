<#
Makes court.bin, the pictures of the streetball court (src/live_render.cpp, court.street): put
it beside the executable (install_local_build.ps1 copies .local\court.bin), or point
NBAJAM_COURT_ASSETS at it.

  backdrop  2048 x 704: half a 360-degree panorama (equirectangular, horizon in the middle), from
            50 degrees above the horizon to 12 below, its rows spaced for an upright cylinder
            (evenly in tan(latitude), not latitude) - the court's backdrop, a cylinder round the eye
  fence     128 x 128: a wire fence tile, colour and opacity (its opacity map) - shrunk with
            averaging: the texture has no mipmaps, and far off the wires must be a haze, not shimmer
  asphalt   256 x 256: a ground tile (12 feet across in the game), darkened
  chain     32 x 128: one strand of the chain net, drawn by this script
  blob      64 x 64: a soft round shadow for under the players, made by this script

Free (CC0) sources used for the shipped look:
  backdrop  Poly Haven rooftop_night (tonemapped JPG, 8192 x 4096)
            https://polyhaven.com/a/rooftop_night
  fence     ambientCG Fence003 (1K PNG: _Color, _Opacity)   https://ambientcg.com/a/Fence003
  asphalt   ambientCG Road013A (1K JPG: _Color)             https://ambientcg.com/a/Road013A

court.bin: "NJCT", u32 count, then each picture: name (16 bytes, zero-padded), u32 width,
u32 height, width * height RGBA bytes (rows top down).
#>
param(
  [Parameter(Mandatory)] [string] $Backdrop,
  [Parameter(Mandatory)] [string] $FenceColor,
  [Parameter(Mandatory)] [string] $FenceOpacity,
  [Parameter(Mandatory)] [string] $Asphalt,
  [string] $Out = (Join-Path $PSScriptRoot '..\.local\court.bin'),
  [double] $BackdropCentre = 0.35,   # where in the panorama (0..1 across) the backdrop's middle is
  [double] $Top = 50, [double] $Bottom = -12,   # degrees
  [double] $AsphaltBrightness = 0.75
)
$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName System.Drawing

function Get-Rgba([System.Drawing.Bitmap] $b) {
  $r = [System.Drawing.Rectangle]::new(0, 0, $b.Width, $b.Height)
  $d = $b.LockBits($r, 'ReadOnly', [System.Drawing.Imaging.PixelFormat]::Format32bppArgb)
  $n = $b.Width * $b.Height * 4
  $bytes = [byte[]]::new($n)
  for ($y = 0; $y -lt $b.Height; ++$y) {
    [System.Runtime.InteropServices.Marshal]::Copy([IntPtr]::Add($d.Scan0, $y * $d.Stride), $bytes, $y * $b.Width * 4, $b.Width * 4)
  }
  $b.UnlockBits($d)
  for ($i = 0; $i -lt $n; $i += 4) { $t = $bytes[$i]; $bytes[$i] = $bytes[$i + 2]; $bytes[$i + 2] = $t }   # BGRA -> RGBA
  return ,$bytes
}
function Resize([System.Drawing.Image] $img, [int] $w, [int] $h, [System.Drawing.Rectangle] $src) {
  $o = [System.Drawing.Bitmap]::new($w, $h, [System.Drawing.Imaging.PixelFormat]::Format32bppArgb)
  $g = [System.Drawing.Graphics]::FromImage($o)
  $g.InterpolationMode = 'HighQualityBicubic'
  $g.PixelOffsetMode = 'HighQuality'
  $g.CompositingMode = 'SourceCopy'
  $attr = [System.Drawing.Imaging.ImageAttributes]::new()
  $attr.SetWrapMode('TileFlipXY')   # no dark seams at the edges
  $g.DrawImage($img, [System.Drawing.Rectangle]::new(0, 0, $w, $h), $src.X, $src.Y, $src.Width, $src.Height, 'Pixel', $attr)
  $g.Dispose()
  return $o
}

$pictures = [System.Collections.Generic.List[object]]::new()

# backdrop: the band, latitude-linear at a good height, then each output row picked by tan
$pano = [System.Drawing.Bitmap]::new($Backdrop)
$W = $pano.Width; $H = $pano.Height
$bandTop = [int]($H / 2 - $Top / 90 * $H / 2); $bandBottom = [int]($H / 2 - $Bottom / 90 * $H / 2)
$x0 = [int](($BackdropCentre - 0.25) * $W)
$band = [System.Drawing.Bitmap]::new($W / 2, $bandBottom - $bandTop, [System.Drawing.Imaging.PixelFormat]::Format32bppArgb)
$g = [System.Drawing.Graphics]::FromImage($band)
$g.CompositingMode = 'SourceCopy'
foreach ($at in @($x0, ($x0 + $W), ($x0 - $W))) {   # (wrapping round the panorama)
  $g.DrawImageUnscaled($pano, -$at, -$bandTop)
}
$g.Dispose(); $pano.Dispose()
$linH = 1408
$lin = Resize $band 2048 $linH ([System.Drawing.Rectangle]::new(0, 0, $band.Width, $band.Height))
$band.Dispose()
$linBytes = Get-Rgba $lin; $lin.Dispose()
$outH = 704
$bd = [byte[]]::new(2048 * $outH * 4)
$tt = [math]::Tan($Top * [math]::PI / 180); $tb = [math]::Tan($Bottom * [math]::PI / 180)
for ($j = 0; $j -lt $outH; ++$j) {
  $t = $tt - ($j + 0.5) / $outH * ($tt - $tb)
  $lat = [math]::Atan($t) * 180 / [math]::PI
  $src = [math]::Min($linH - 1, [math]::Max(0, [int](($Top - $lat) / ($Top - $Bottom) * $linH)))
  [Array]::Copy($linBytes, $src * 2048 * 4, $bd, $j * 2048 * 4, 2048 * 4)
}
for ($i = 3; $i -lt $bd.Length; $i += 4) { $bd[$i] = 255 }
$pictures.Add(@('backdrop', 2048, $outH, $bd))

# fence: colour with the opacity map as alpha, then shrunk
$fc = [System.Drawing.Bitmap]::new($FenceColor); $fo = [System.Drawing.Bitmap]::new($FenceOpacity)
$c = Get-Rgba $fc; $a = Get-Rgba $fo
for ($i = 0; $i -lt $c.Length; $i += 4) { $c[$i + 3] = $a[$i] }
$full = [System.Drawing.Bitmap]::new($fc.Width, $fc.Height, [System.Drawing.Imaging.PixelFormat]::Format32bppArgb)
$r = [System.Drawing.Rectangle]::new(0, 0, $fc.Width, $fc.Height)
$d = $full.LockBits($r, 'WriteOnly', [System.Drawing.Imaging.PixelFormat]::Format32bppArgb)
for ($i = 0; $i -lt $c.Length; $i += 4) { $t = $c[$i]; $c[$i] = $c[$i + 2]; $c[$i + 2] = $t }   # back to BGRA
[System.Runtime.InteropServices.Marshal]::Copy($c, 0, $d.Scan0, $c.Length)
$full.UnlockBits($d)
$fc.Dispose(); $fo.Dispose()
$small = Resize $full 128 128 $r
$full.Dispose()
$pictures.Add(@('fence', 128, 128, (Get-Rgba $small))); $small.Dispose()

# asphalt: shrunk (no mipmaps: one tile covers 12 feet) and darkened for the night
$as = [System.Drawing.Bitmap]::new($Asphalt)
$small = Resize $as 256 256 ([System.Drawing.Rectangle]::new(0, 0, $as.Width, $as.Height))
$as.Dispose()
$ab = Get-Rgba $small; $small.Dispose()
for ($i = 0; $i -lt $ab.Length; $i += 4) {
  for ($k = 0; $k -lt 3; ++$k) { $ab[$i + $k] = [byte]([int]$ab[$i + $k] * $AsphaltBrightness) }
  $ab[$i + 3] = 255
}
$pictures.Add(@('asphalt', 256, 256, $ab))

# chain: one strand of a chain net, seven links top to bottom, drawn here (4x, then shrunk):
# links alternately face on (an oval ring) and edge on (a bar), steel grey, the rest clear
$cw = 32; $ch = 128; $k4 = 4
$big = [System.Drawing.Bitmap]::new($cw * $k4, $ch * $k4, [System.Drawing.Imaging.PixelFormat]::Format32bppArgb)
$g = [System.Drawing.Graphics]::FromImage($big)
$g.SmoothingMode = 'AntiAlias'
$g.Clear([System.Drawing.Color]::FromArgb(0, 150, 155, 160))
$links = 7; $lh = $ch * $k4 / $links
for ($l = 0; $l -lt $links; ++$l) {
  $y = $l * $lh - $lh * 0.12
  if ($l % 2 -eq 0) {
    $pen = [System.Drawing.Pen]::new([System.Drawing.Color]::FromArgb(255, 200, 204, 210), 4.5 * $k4)
    $g.DrawEllipse($pen, [single](7 * $k4), [single]$y, [single](18 * $k4), [single]($lh * 1.24))
  } else {
    $pen = [System.Drawing.Pen]::new([System.Drawing.Color]::FromArgb(255, 150, 154, 160), 5 * $k4)
    $g.DrawLine($pen, [single](16 * $k4), [single]$y, [single](16 * $k4), [single]($y + $lh * 1.24))
  }
  $pen.Dispose()
}
$g.Dispose()
$small = Resize $big $cw $ch ([System.Drawing.Rectangle]::new(0, 0, $big.Width, $big.Height))
$big.Dispose()
$pictures.Add(@('chain', $cw, $ch, (Get-Rgba $small))); $small.Dispose()

# blob: a soft round shadow for under the players (black, alpha falling off from the middle)
$bs = 64
$blob = [byte[]]::new($bs * $bs * 4)
for ($y = 0; $y -lt $bs; ++$y) {
  for ($x = 0; $x -lt $bs; ++$x) {
    $dx = ($x + 0.5) / $bs * 2 - 1; $dy = ($y + 0.5) / $bs * 2 - 1
    $t = [math]::Max(0, 1 - ($dx * $dx + $dy * $dy))
    $blob[($y * $bs + $x) * 4 + 3] = [byte](255 * $t * $t)
  }
}
$pictures.Add(@('blob', $bs, $bs, $blob))

$fs = [System.IO.File]::Create([System.IO.Path]::GetFullPath($Out))
$w = [System.IO.BinaryWriter]::new($fs)
$w.Write([System.Text.Encoding]::ASCII.GetBytes('NJCT'))
$w.Write([uint32]$pictures.Count)
foreach ($p in $pictures) {
  $name = [byte[]]::new(16)
  [System.Text.Encoding]::ASCII.GetBytes($p[0]).CopyTo($name, 0)
  $w.Write($name); $w.Write([uint32]$p[1]); $w.Write([uint32]$p[2]); $w.Write([byte[]]$p[3])
}
$w.Dispose()
"court.bin: " + ($pictures | ForEach-Object { "$($_[0]) $($_[1])x$($_[2])" }) -join ', '
