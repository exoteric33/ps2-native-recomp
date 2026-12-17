# The app's switch for the new graphics writes the 'renderer' line of a game's keys.ini and nothing else (app\app.ps1, host\keymap.cpp).
# No window, no game. Run:  powershell -NoProfile -File tests\app-new-graphics.ps1        (prints "app new-graphics: 0 failed")
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version 2
$app = Get-Content -LiteralPath (Join-Path $PSScriptRoot '..\app\app.ps1') -Raw
foreach ($name in 'Get-GameFile', 'Test-NewGraphics', 'Find-RendererLine', 'Get-NewGraphics', 'Set-NewGraphics') {
    $fn = [regex]::Match($app, '(?ms)^function ' + $name + '\b(?:[^\r\n]*\}\r?$|.*?^\}\r?$)')
    if (-not $fn.Success) { throw "$name not found in app.ps1" }
    . ([scriptblock]::Create($fn.Value))
}
foreach ($name in 'KeysMark', 'Latin1') { . ([scriptblock]::Create([regex]::Match($app, '(?m)^\$' + $name + ' = .*$').Value)) }
$failed = 0
function Check([string]$label, [bool]$ok) { if (-not $ok) { $script:failed++; "FAIL: $label" } }
$Root = Join-Path ([IO.Path]::GetTempPath()) ('app-graphics-' + [Guid]::NewGuid().ToString('N'))
$GamesDir = Join-Path $Root 'games'
try {
    New-Item -ItemType Directory -Force -Path "$GamesDir\g", "$Root\build\native-g" | Out-Null
    $file = "$GamesDir\g\keys.ini"
    function Text { [IO.File]::ReadAllText($file, $Latin1) }
    function Put([string]$text) { [IO.File]::WriteAllText($file, $text, $Latin1) }
    Check 'a program from before has no new graphics' (-not (Test-NewGraphics 'g'))
    [IO.File]::WriteAllText("$Root\build\native-g\.port-config", "sdl2-required -O2 C:/a/libps2runtime.a`n")
    Check 'a program without them' (-not (Test-NewGraphics 'g'))
    [IO.File]::WriteAllText("$Root\build\native-g\.port-config", "sdl2-required -O2 C:/a/libps2runtime.a pcsx2-renderer C:/a/libps2pcsx2gs.a`n")
    Check 'a program with them' (Test-NewGraphics 'g')
    Check 'no file: classic' (-not (Get-NewGraphics 'g'))
    Set-NewGraphics 'g' $false
    Check 'switching off what is off writes nothing' (-not (Test-Path -LiteralPath $file))
    Set-NewGraphics 'g' $true
    Check 'before the first start' ((Text) -ceq "$KeysMark`nrenderer = pcsx2`n")
    Check 'the game knows the mark' ([IO.File]::ReadAllText((Join-Path $PSScriptRoot '..\host\keymap.hpp')).Contains('"' + $KeysMark + '"'))
    $odd = "# J" + [char]0xFC + "rgen`r`ncross = K`r`n# renderer = classic`r`nscale = 4`r`n"   # a comment is not the line; every other byte stays
    Put $odd
    Check 'a comment does not count' (-not (Get-NewGraphics 'g'))
    Set-NewGraphics 'g' $true
    Check 'added at the end' ((Text) -ceq ($odd + "renderer = pcsx2`n"))
    Check 'read back' (Get-NewGraphics 'g')
    Put "renderer = classic`r`nlook = soft`r`n Renderer=PCSX2 `r`nscale = 2"
    Check 'the last line wins, any letters' (Get-NewGraphics 'g')
    Set-NewGraphics 'g' $false
    Check 'changed in place' ((Text) -ceq "renderer = classic`r`nlook = soft`r`nrenderer = classic`r`nscale = 2")
    Check 'off' (-not (Get-NewGraphics 'g'))
} finally { if (Test-Path -LiteralPath $Root) { Remove-Item -LiteralPath $Root -Recurse -Force } }
"app new-graphics: $failed failed"
exit $(if ($failed) { 1 } else { 0 })
