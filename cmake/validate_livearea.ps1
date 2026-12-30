param(
    [Parameter(Mandatory=$true)]
    [string]$LiveAreaDir
)

$ErrorActionPreference = 'Stop'

function Read-BigEndianUInt32 {
    param([byte[]]$Bytes, [int]$Offset)
    return ([uint32]$Bytes[$Offset] * 16777216) +
           ([uint32]$Bytes[$Offset + 1] * 65536) +
           ([uint32]$Bytes[$Offset + 2] * 256) +
           [uint32]$Bytes[$Offset + 3]
}

function Assert-VitaPng {
    param(
        [string]$Path,
        [int]$ExpectedWidth,
        [int]$ExpectedHeight
    )

    if (-not (Test-Path -LiteralPath $Path -PathType Leaf)) {
        throw "Missing LiveArea PNG: $Path"
    }

    [byte[]]$bytes = [IO.File]::ReadAllBytes($Path)
    [byte[]]$signature = 0x89,0x50,0x4E,0x47,0x0D,0x0A,0x1A,0x0A
    if ($bytes.Length -lt 33) { throw "Truncated PNG: $Path" }
    for ($i = 0; $i -lt $signature.Length; $i++) {
        if ($bytes[$i] -ne $signature[$i]) { throw "Invalid PNG signature: $Path" }
    }

    $ihdrLength = Read-BigEndianUInt32 $bytes 8
    $ihdrType = [Text.Encoding]::ASCII.GetString($bytes, 12, 4)
    if ($ihdrLength -ne 13 -or $ihdrType -ne 'IHDR') {
        throw "PNG does not begin with a valid IHDR: $Path"
    }

    $width = Read-BigEndianUInt32 $bytes 16
    $height = Read-BigEndianUInt32 $bytes 20
    $bitDepth = $bytes[24]
    $colorType = $bytes[25]
    $compression = $bytes[26]
    $filter = $bytes[27]
    $interlace = $bytes[28]

    if ($width -ne $ExpectedWidth -or $height -ne $ExpectedHeight) {
        throw "Wrong Vita PNG dimensions for $Path`: got ${width}x${height}, expected ${ExpectedWidth}x${ExpectedHeight}"
    }
    if ($bitDepth -ne 8 -or $colorType -ne 3) {
        throw "Vita LiveArea PNG must be 8-bit indexed (PNG color type 3): $Path has bit depth $bitDepth, color type $colorType"
    }
    if ($compression -ne 0 -or $filter -ne 0 -or $interlace -ne 0) {
        throw "Unsupported Vita PNG encoding flags in $Path (compression=$compression filter=$filter interlace=$interlace)"
    }

    $offset = 8
    $hasPalette = $false
    $hasImageData = $false
    $hasEnd = $false
    while ($offset + 12 -le $bytes.Length) {
        $length = Read-BigEndianUInt32 $bytes $offset
        $chunkEnd = $offset + 12 + [int64]$length
        if ($chunkEnd -gt $bytes.Length) { throw "Truncated PNG chunk in $Path" }
        $type = [Text.Encoding]::ASCII.GetString($bytes, $offset + 4, 4)
        if ($type -eq 'PLTE') { $hasPalette = $true }
        if ($type -eq 'IDAT') { $hasImageData = $true }
        if ($type -eq 'IEND') { $hasEnd = $true; break }
        $offset = [int]$chunkEnd
    }
    if (-not $hasPalette -or -not $hasImageData -or -not $hasEnd) {
        throw "Incomplete indexed PNG structure in $Path"
    }

    Write-Host "[livearea] Vita-safe indexed PNG: $([IO.Path]::GetFileName($Path)) ${width}x${height}"
}

$assets = @(
    @{ Name='icon0.png'; Width=128; Height=128 },
    @{ Name='pic0.png'; Width=960; Height=544 },
    @{ Name='ql-bg0.png'; Width=840; Height=500 },
    @{ Name='ql-frame1.png'; Width=296; Height=204 },
    @{ Name='ql-frame3.png'; Width=208; Height=60 }
)

foreach ($asset in $assets) {
    Assert-VitaPng -Path (Join-Path $LiveAreaDir $asset.Name) `
                   -ExpectedWidth $asset.Width -ExpectedHeight $asset.Height
}

$template = Join-Path $LiveAreaDir 'template.xml'
if (-not (Test-Path -LiteralPath $template -PathType Leaf)) {
    throw "Missing LiveArea template: $template"
}
try {
    $xml = [xml](Get-Content -Raw -LiteralPath $template)
} catch {
    throw "Invalid LiveArea template XML: $template ($($_.Exception.Message))"
}
# Every image the template names must be packed, and the gear must open Settings.
# This layout has no start gate, so the logo must start the game.
foreach ($node in $xml.SelectNodes('//image | //startup-image')) {
    $name = $node.InnerText.Trim()
    if (-not (Test-Path -LiteralPath (Join-Path $LiveAreaDir $name) -PathType Leaf)) {
        throw "template.xml names $name, which is not in $LiveAreaDir"
    }
}
if (-not $xml.SelectSingleNode("//liveitem[target='psla:-config']")) {
    throw 'template.xml has no Settings button (psla:-config target)'
}
if (-not $xml.SelectSingleNode('//gate') -and -not $xml.SelectSingleNode("//liveitem[target='psla:eboot']")) {
    throw 'template.xml has neither a start gate nor a start button (psla:eboot target)'
}
Write-Host '[livearea] template.xml parses successfully'
