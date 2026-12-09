# Tests the app's window icon (app\app.ps1, New-AppIcon): it loads the project's icon from assets\icon.ico with all its sizes, and
# draws the old icon in code when the file is missing or broken. No window, no game.
# Run: powershell -NoProfile -File tests\app-icon.ps1   (prints "app icon: 0 failed")
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version 2
Add-Type -AssemblyName System.Windows.Forms
Add-Type -AssemblyName System.Drawing
$Root = Split-Path -Parent $PSScriptRoot
$app = Get-Content -LiteralPath (Join-Path $Root 'app\app.ps1') -Raw
# What the drawn fallback needs from the app: the colour helper and the rounded tile of app\ui.cs.
function New-Rgb([int]$r, [int]$g, [int]$b) { [Drawing.Color]::FromArgb($r, $g, $b) }
if (-not ('Ps2Ui.Pal' -as [type])) {
    Add-Type -TypeDefinition (Get-Content -Raw -LiteralPath (Join-Path $Root 'app\ui.cs')) -ReferencedAssemblies System.Windows.Forms, System.Drawing
}
$fn = [regex]::Match($app, '(?ms)^function New-AppIcon\b.*?^}\r?$')
if (-not $fn.Success) { throw 'New-AppIcon not found in app.ps1' }
. ([scriptblock]::Create($fn.Value))

$failed = 0
function Check([string]$label, [bool]$ok, [string]$detail = '') {
    if (-not $ok) { $script:failed++; "FAIL: $label $detail" }
}

$ico = Join-Path $Root 'assets\icon.ico'
Check 'the icon file is there' (Test-Path -LiteralPath $ico -PathType Leaf)

# From the file: the 32 px and 16 px pictures the window uses (title bar, taskbar) come out of the same icon.
$icon = New-AppIcon
Check 'an icon' ($icon -is [Drawing.Icon])
$big = New-Object Drawing.Icon($icon, 32, 32)
$small = New-Object Drawing.Icon($icon, 16, 16)
Check '32 px' ($big.Width -eq 32 -and $big.Height -eq 32) "($($big.Width)x$($big.Height))"
Check '16 px' ($small.Width -eq 16 -and $small.Height -eq 16) "($($small.Width)x$($small.Height))"
# It is the crab, not the drawn disc: what the window gets (the icon's handle) matches the file's own 32 px picture pixel for pixel.
# The pictures in icon.ico are PNG; .NET's Icon.ToBitmap() misreads those, so the picture is read from the file, and the icon
# through its handle, as Windows draws it.
$bytes = [IO.File]::ReadAllBytes($ico)
$want = $null
for ($i = 0; $i -lt [BitConverter]::ToUInt16($bytes, 4); $i++) {
    $entry = 6 + 16 * $i
    if ($bytes[$entry] -eq 32) {
        $size = [BitConverter]::ToInt32($bytes, $entry + 8); $at = [BitConverter]::ToInt32($bytes, $entry + 12)
        $want = New-Object Drawing.Bitmap((New-Object IO.MemoryStream(, $bytes[$at..($at + $size - 1)])))
    }
}
Check 'a 32 px picture in the file' ($null -ne $want)
$got = [Drawing.Icon]::FromHandle($big.Handle).ToBitmap()
$same = $true
for ($y = 0; $y -lt 32 -and $same -and $want; $y++) {
    for ($x = 0; $x -lt 32; $x++) {
        $a = $got.GetPixel($x, $y); $b = $want.GetPixel($x, $y)
        if ($a.A -eq 0 -and $b.A -eq 0) { continue }   # see-through corners: their colour means nothing
        if ($a.ToArgb() -ne $b.ToArgb()) { $same = $false; break }
    }
}
Check 'the file''s pictures' $same

# A folder that got only part of an update: no file, or a broken one. The drawn icon comes instead, and nothing throws.
$tmp = Join-Path ([IO.Path]::GetTempPath()) ("app-icon-test-" + [guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $tmp | Out-Null
try {
    $broken = Join-Path $tmp 'icon.ico'
    [IO.File]::WriteAllBytes($broken, [byte[]](1, 2, 3, 4, 5))
    foreach ($case in @(@('missing file', (Join-Path $tmp 'none.ico')), @('broken file', $broken))) {
        $fallback = $null
        try { $fallback = New-AppIcon $case[1] } catch { Check $case[0] $false "threw: $($_.Exception.Message)" }
        Check "$($case[0]) gives an icon" ($fallback -is [Drawing.Icon])
        if ($fallback) {
            $px = $fallback.ToBitmap().GetPixel(10, 4)   # the blue tile of the drawn icon
            Check "$($case[0]) gives the drawn icon" ($px.B -gt $px.R) "(pixel $px)"
        }
    }
} finally {
    [IO.Directory]::Delete($tmp, $true)
}
"app icon: $failed failed"
if ($failed) { exit 1 }
