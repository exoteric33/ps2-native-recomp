# The app's choice of the renderer (app\app.ps1, host\keymap.cpp): one game, all games, and the choice a game built later starts with. It writes
# the 'renderer' line of a game's keys.ini and tools\update\renderer.txt, nothing else.
# No window, no game. Run:  powershell -NoProfile -File tests\app-new-graphics.ps1        (prints "app new-graphics: 0 failed")
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version 2
$app = Get-Content -LiteralPath (Join-Path $PSScriptRoot '..\app\app.ps1') -Raw
foreach ($name in 'Get-GameFile', 'Test-NewGraphics', 'Find-RendererLine', 'Get-NewGraphics', 'Set-NewGraphics',
                  'Get-RendererChoice', 'Set-RendererChoice', 'Get-RendererState', 'Set-RendererForAll', 'Set-RendererForGame', 'Use-RendererChoice',
                  'Test-KnownGame', 'Get-KnownNames', 'Initialize-RendererChoice') {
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
    Check 'classic is written down for a game without a file: the game itself would start with the new one' ((Text) -ceq "$KeysMark`nrenderer = classic`n")
    Put "cross = K`n"; Set-NewGraphics 'g' $false
    Check 'a file without the line is classic already: nothing written' ((Text) -ceq "cross = K`n")
    Remove-Item -LiteralPath $file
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
    Check 'all classic' ((Get-RendererState $all) -eq 'classic')
    Check 'no game: no state' ((Get-RendererState @()) -eq '')
    Check 'only a game without the new one: no state' ((Get-RendererState @('old')) -eq '')
    Set-RendererForAll $all $true
    Check 'new for all' ((Get-NewGraphics 'a') -and (Get-NewGraphics 'b') -and (Get-RendererState $all) -eq 'new')
    Check 'a game without it is left alone' (-not (Test-Path -LiteralPath "$GamesDir\old\keys.ini"))
    Check 'remembered' ((Get-RendererChoice) -eq 'new')
    Game 'later' $true; Use-RendererChoice 'later' $false ($all + 'later')
    Check 'a game built later starts with it' (Get-NewGraphics 'later')
    Use-RendererChoice 'old' $true $all
    Check 'a build without it changes nothing' (-not (Test-Path -LiteralPath "$GamesDir\old\keys.ini"))
    Set-RendererForGame 'b' $false $all
    Check 'mixed' ((Get-RendererState $all) -eq 'mixed')
    Check 'one that differs does not change what is remembered' ((Get-RendererChoice) -eq 'new')
    Use-RendererChoice 'b' $true $all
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

    # who starts with what: a new player, a player who has games, an update. Built is a build in the app: its name, then what the player's list holds
    function Fresh { Remove-Item -LiteralPath $Root -Recurse -Force; New-Item -ItemType Directory -Force -Path $GamesDir | Out-Null }
    function Exe([string]$name) { [IO.File]::WriteAllText("$Root\build\native-$name\ps2run.exe", ''); [IO.File]::WriteAllText("$GamesDir\$name\app.json", '{}') }
    function Built([string]$name, [bool]$has, $names) { $again = Test-KnownGame $name; Game $name $has; Exe $name; Use-RendererChoice $name $again $names }
    function Line([string]$name) { $f = "$GamesDir\$name\keys.ini"; if (-not (Test-Path -LiteralPath $f)) { return 'no file' }; $t = [IO.File]::ReadAllText($f, $Latin1); if ($t -match '(?m)^renderer = (\w+)') { $Matches[1] } else { 'no line' } }
    function Open-App { Initialize-RendererChoice (Get-KnownNames) }

    Fresh; Open-App
    Check 'new player: noted' ((Get-RendererChoice) -eq 'new')
    Built 'one' $true @('one')
    Check 'new player: the first game' ((Line 'one') -eq 'pcsx2')
    Open-App; Built 'two' $true @('one', 'two')
    Check 'new player: the second game' ((Line 'two') -eq 'pcsx2')
    Set-NewGraphics 'one' $false; Set-NewGraphics 'two' $false    # F1 in both games: the tiles show classic
    Built 'three' $true @('one', 'three', 'two')
    Check 'a new game follows what the tiles show' ((Line 'three') -eq 'classic')
    Built 'one' $true @('one', 'three', 'two')
    Check 'built again: keeps its own' ((Line 'one') -eq 'classic')

    Fresh; Open-App; Built 'plain' $false @('plain')
    Check 'a game built without the new renderer: nothing is written' ((Line 'plain') -eq 'no file')
    Built 'plain' $true @('plain')
    Check 'and once it has it, a new player gets it' ((Line 'plain') -eq 'pcsx2')

    Fresh   # games but no choice; the update brings this app, then every game is built again
    Game 'played' $true; Exe 'played'; [IO.File]::WriteAllText("$GamesDir\played\keys.ini", "cross = K`n")
    Game 'waiting' $true; Exe 'waiting'                          # built, never started
    Game 'older' $false; Exe 'older'; [IO.File]::WriteAllText("$GamesDir\older\keys.ini", "cross = K`n")
    Open-App
    Check 'games but no choice: noted as classic' ((Get-RendererChoice) -eq 'classic')
    $mine = 'older', 'played', 'waiting'
    foreach ($n in $mine) { Built $n $true $mine }
    Check 'an update changes no game' (-not (Get-NewGraphics 'played') -and -not (Get-NewGraphics 'older') -and (Line 'waiting') -eq 'classic')
    Built 'next' $true ($mine + 'next')
    Check 'and a new game is like the others' ((Line 'next') -eq 'classic')
    Open-App; Check 'the note stays' ((Get-RendererChoice) -eq 'classic')

    Fresh   # the only game was switched with F1, no choice noted
    Game 'mine' $true; Exe 'mine'; Set-NewGraphics 'mine' $true; Open-App
    Check 'every game draws with the new one: noted as new' ((Get-RendererChoice) -eq 'new')

    Fresh   # one switched with F1, one older without the new renderer
    Game 'mine' $true; Exe 'mine'; Set-NewGraphics 'mine' $true
    Game 'older' $false; Exe 'older'; [IO.File]::WriteAllText("$GamesDir\older\keys.ini", "cross = K`n")
    Open-App; Built 'older' $true @('mine', 'older')
    Check 'an existing game does not follow another one' (-not (Get-NewGraphics 'older'))

    Fresh   # a choice from before the update
    Game 'mine' $true; Exe 'mine'; Set-RendererForAll @('mine') $true
    Open-App; Built 'mine' $true @('mine'); Built 'next' $true @('mine', 'next')
    Check 'a picked new renderer stays' ((Get-RendererChoice) -eq 'new' -and (Get-NewGraphics 'mine') -and (Get-NewGraphics 'next'))
    Set-RendererForAll @('mine', 'next') $false
    Open-App; Built 'last' $true @('last', 'mine', 'next')
    Check 'a picked classic one, too' ((Get-RendererChoice) -eq 'classic' -and -not (Get-NewGraphics 'mine') -and (Line 'last') -eq 'classic')

    Fresh   # the last build was cancelled: the game is not in the list, but the player has it
    Game 'mine' $true; Exe 'mine'; Open-App
    Check 'a game whose build was cancelled counts' ((Get-RendererChoice) -eq 'classic')
    Fresh; New-Item -ItemType Directory -Force -Path "$GamesDir\tried" | Out-Null; [IO.File]::WriteAllText("$GamesDir\tried\app.json", '{}'); Open-App
    Check 'a first build that never finished does not' ((Get-RendererChoice) -eq 'new')
    Fresh; Game 'mine' $true; Built 'mine' $true @('mine')
    Check 'no note at all: a first game still starts with the new one' ((Line 'mine') -eq 'pcsx2')
} finally { if (Test-Path -LiteralPath $Root) { Remove-Item -LiteralPath $Root -Recurse -Force } }
"app new-graphics: $failed failed"
exit $(if ($failed) { 1 } else { 0 })
