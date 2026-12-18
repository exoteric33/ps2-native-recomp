# The app's choice of the renderer (app\app.ps1, host\keymap.cpp): one game, all games, and the choice a game built later starts with. It writes
# the 'renderer' line of a game's keys.ini and tools\update\renderer.txt, nothing else.
# No window, no game. Run:  powershell -NoProfile -File tests\app-new-graphics.ps1        (prints "app new-graphics: 0 failed")
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version 2
$app = Get-Content -LiteralPath (Join-Path $PSScriptRoot '..\app\app.ps1') -Raw
foreach ($name in 'Get-GameFile', 'Test-NewGraphics', 'Find-RendererLine', 'Get-NewGraphics', 'Set-NewGraphics',
                  'Get-RendererChoice', 'Set-RendererChoice', 'Get-RendererState', 'Set-RendererForAll', 'Set-RendererForGame', 'Use-RendererChoice') {
    $fn = [regex]::Match($app, '(?ms)^function ' + $name + '\b(?:[^\r\n]*\}\r?$|.*?^\}\r?$)')
    if (-not $fn.Success) { throw "$name not found in app.ps1" }
    . ([scriptblock]::Create($fn.Value))
}
foreach ($name in 'KeysMark', 'Latin1') { . ([scriptblock]::Create([regex]::Match($app, '(?m)^\$' + $name + ' = .*$').Value)) }
$failed = 0
function Check([string]$label, [bool]$ok) { if (-not $ok) { $script:failed++; "FAIL: $label" } }
$Root = Join-Path ([IO.Path]::GetTempPath()) ('app-graphics-' + [Guid]::NewGuid().ToString('N'))
$GamesDir = Join-Path $Root 'games'
$UpdateDir = Join-Path $Root 'tools\update'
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

    # all games: a and b have both renderers, old has only the classic one
    function Game([string]$name, [bool]$has) {
        New-Item -ItemType Directory -Force -Path "$GamesDir\$name", "$Root\build\native-$name" | Out-Null
        [IO.File]::WriteAllText("$Root\build\native-$name\.port-config", "sdl2-required$(if ($has) { ' pcsx2-renderer x' })`n")
    }
    Game 'a' $true; Game 'b' $true; Game 'old' $false
    $all = 'a', 'b', 'old'
    Check 'nothing picked yet' ((Get-RendererChoice) -eq '')
    Game 'first' $true; Use-RendererChoice 'first'
    Check 'a game built before any choice is classic and gets no file' (-not (Test-Path -LiteralPath "$GamesDir\first\keys.ini"))
    Check 'all classic' ((Get-RendererState $all) -eq 'classic')
    Check 'no game: no state' ((Get-RendererState @()) -eq '')
    Check 'only a game without the new one: no state' ((Get-RendererState @('old')) -eq '')
    Set-RendererForAll $all $true
    Check 'new for all' ((Get-NewGraphics 'a') -and (Get-NewGraphics 'b') -and (Get-RendererState $all) -eq 'new')
    Check 'a game without it is left alone' (-not (Test-Path -LiteralPath "$GamesDir\old\keys.ini"))
    Check 'remembered' ((Get-RendererChoice) -eq 'new')
    Game 'later' $true; Use-RendererChoice 'later'
    Check 'a game built later starts with it' (Get-NewGraphics 'later')
    Use-RendererChoice 'old'
    Check 'a build without it changes nothing' (-not (Test-Path -LiteralPath "$GamesDir\old\keys.ini"))
    Set-RendererForGame 'b' $false $all
    Check 'mixed' ((Get-RendererState $all) -eq 'mixed')
    Check 'one that differs does not change what is remembered' ((Get-RendererChoice) -eq 'new')
    Use-RendererChoice 'b'
    Check 'built again: its own choice stays' (-not (Get-NewGraphics 'b'))
    Set-RendererForGame 'a' $false $all
    Check 'all agree again: remembered' ((Get-RendererChoice) -eq 'classic' -and (Get-RendererState $all) -eq 'classic')
    Set-RendererForAll $all $true
    Set-RendererForAll $all $false
    Check 'classic for all' (-not (Get-NewGraphics 'a') -and -not (Get-NewGraphics 'b') -and (Get-RendererChoice) -eq 'classic')
    Set-RendererForAll $all $true
    [IO.File]::WriteAllText("$UpdateDir\renderer.txt", 'rubbish')
    Check 'an unreadable note counts as nothing picked' ((Get-RendererChoice) -eq '')
    # a file that cannot be written: the others get the choice, the caller hears about it
    Set-RendererForAll $all $false
    Set-ItemProperty -LiteralPath "$GamesDir\a\keys.ini" -Name IsReadOnly -Value $true
    $told = $false
    try { Set-RendererForAll $all $true } catch { $told = $true }
    Set-ItemProperty -LiteralPath "$GamesDir\a\keys.ini" -Name IsReadOnly -Value $false
    Check 'one file that cannot be written' ($told -and (Get-NewGraphics 'b') -and -not (Get-NewGraphics 'a'))
} finally { if (Test-Path -LiteralPath $Root) { Remove-Item -LiteralPath $Root -Recurse -Force } }
"app new-graphics: $failed failed"
exit $(if ($failed) { 1 } else { 0 })
