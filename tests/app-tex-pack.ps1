# Offline test of the Windows launcher's HD texture pack helpers (app\app.ps1): naming grammar, replacements auto-detection,
# switches.txt sync/preservation, portability, Test-SetupNeeded, and HD textures chip label. Plain ASCII, CRLF.
# Run: powershell -NoProfile -File tests\app-tex-pack.ps1   (prints "app tex-pack: 0 failed")
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version 2

$appPath = Join-Path $PSScriptRoot '..\app\app.ps1'
$app = Get-Content -LiteralPath $appPath -Raw

$helperNames = @(
    'Test-GameName', 'Get-GameFile', 'Read-Game', 'New-GameRecord', 'Write-Game',
    'Resolve-AppPath', 'Get-RootRelative', 'Get-SwitchFilePath', 'Resolve-SwitchLine',
    'Read-TexturePackSwitchState', 'Read-TexturePackSwitch', 'Get-GameRelativePackPath',
    'Sync-TexturePackSwitch', 'Resolve-GameTexturePackPath', 'Get-GameTexturePack', 'Set-GameTexturePack', 'Get-TexturePackErrorText',
    'Get-RegionTokenSize', 'Test-RegionToken', 'Get-TexturePackFileKey', 'Test-TexturePackFileName',
    'Test-HasTextureFiles', 'Scan-TexturePack', 'Resolve-LaunchTexturePack',
    'Get-TexPackSummary', 'Format-Size', 'ConvertTo-Arg', 'Get-PinnedWgpuVersion', 'Test-SetupNeeded',
    'Get-ExtraKind', 'Get-ExtraLabels'
)
foreach ($name in $helperNames) {
    $fn = [regex]::Match($app, '(?ms)^function ' + $name + '\b.*?^}\r?$')
    if (-not $fn.Success) { throw "function $name not found in app.ps1" }
    . ([scriptblock]::Create($fn.Value))
}
$WholeFile = '<the patch file as it is>'   # used by Get-ExtraKind under StrictMode

$Root = Join-Path ([IO.Path]::GetTempPath()) ('app-tex-pack-' + [Guid]::NewGuid().ToString('N'))
$GamesDir = Join-Path $Root 'games'
New-Item -ItemType Directory -Path $GamesDir | Out-Null

$failed = 0
function Check([string]$label, [bool]$ok) {
    if (-not $ok) { $script:failed++; "FAIL: $label" }
}

try {
    # 1. Valid and invalid PCSX2 pack file names (mirrors runtime/src/gs/gpu/pcsx2tex.cpp parse_filename)
    Check 'valid base dds' (Test-TexturePackFileName 'b38682b8c6805173-00002500.dds')
    Check 'valid uppercase extension PNG' (Test-TexturePackFileName 'b38682b8c6805173-00002500.PNG')
    Check 'valid clut+region png' (Test-TexturePackFileName 'fadd7f8038f3651-d1f464bbc4398814-r33x16-00006614.png')
    Check 'valid one-zero region r0x16' (Test-TexturePackFileName 'b38682b8c6805173-r0x16-00002500.png')
    Check 'valid one-zero region r16x0' (Test-TexturePackFileName 'b38682b8c6805173-r16x0-00002500.png')
    Check 'valid legacy packed region' (Test-TexturePackFileName '0123456789abcdef-r00250005004a000a-00001234.dds')
    Check 'valid 15-digit legacy region r800000000000000' (Test-TexturePackFileName 'b38682b8c6805173-r800000000000000-00002500.dds')
    Check 'valid negative-minx legacy region r001000000000fff0' (Test-TexturePackFileName 'b38682b8c6805173-r001000000000fff0-00002500.dds')
    Check 'valid negative-range legacy region r8010800080108000' (Test-TexturePackFileName 'b38682b8c6805173-r8010800080108000-00002500.dds')
    Check 'reject r0x0 region' (-not (Test-TexturePackFileName 'b38682b8c6805173-r0x0-00002500.png'))
    Check 'reject over-8192 region' (-not (Test-TexturePackFileName 'b38682b8c6805173-r9000x9000-00002500.png'))
    Check 'reject legacy region maxx < minx' (-not (Test-TexturePackFileName 'b38682b8c6805173-r0000000000050010-00002500.dds'))
    Check 'reject legacy region all-ones without throwing' (-not (Test-TexturePackFileName 'b38682b8c6805173-rffffffffffffffff-00002500.dds'))
    Check 'reject legacy region high-bit overflow width without throwing' (-not (Test-TexturePackFileName 'b38682b8c6805173-r0000000000008000-00002500.dds'))
    Check 'reject legacy region maxy=-32768 < miny=0 without throwing' (-not (Test-TexturePackFileName 'b38682b8c6805173-r8000000000000000-00002500.dds'))
    Check 'reject non-ASCII digit in region' (-not (Test-TexturePackFileName ("b38682b8c6805173-r$([char]0x0661)6x16-00002500.png")))
    Check 'reject dump mip suffix' (-not (Test-TexturePackFileName 'b38682b8c6805173-00002500-mip1.png'))
    Check 'reject arbitrary png' (-not (Test-TexturePackFileName 'readme.png'))
    Check 'runtime Name key normalizes padded/TCC-bit-14 .dds and .png' ((Get-TexturePackFileKey '000000000000000A-00005dd3.dds') -eq 'a|0|00001dd3|0,0' -and (Get-TexturePackFileKey '000000000000000A-00005dd3.dds') -eq (Get-TexturePackFileKey 'a-00001dd3.png'))
    Check 'runtime Name key clears TCC bit 14 when bits high bit is set' ((Get-TexturePackFileKey 'ffffffffffffffff-ffffffff.dds') -eq 'ffffffffffffffff|0|ffffbfff|0,0')
    Check 'runtime Name key aligns legacy packed region and modern WxH' ((Get-TexturePackFileKey '0123456789abcdef-r00250005004a000a-00001554.dds') -eq (Get-TexturePackFileKey '123456789abcdef-r64x32-00001554.png'))

    # 2. Scan-TexturePack on parent serial folder auto-selects replacements\ (ignoring dumps\)
    $packRoot = Join-Path $Root 'packs\SCUS-97142'
    $repDir = Join-Path $packRoot 'replacements\UI'
    $repSub = Join-Path $repDir 'sub'
    $dumpDir = Join-Path $packRoot 'dumps'
    New-Item -ItemType Directory -Force -Path $repSub, $dumpDir | Out-Null
    [IO.File]::WriteAllBytes((Join-Path $repDir '0000000000000001-rffffffffffffffff-00002500.dds'), @(0, 1))
    [IO.File]::WriteAllBytes((Join-Path $repDir 'b38682b8c6805173-00002500.dds'), @(0, 1, 2, 3))
    [IO.File]::WriteAllBytes((Join-Path $repDir 'bad_name.png'), @(0, 1))
    [IO.File]::WriteAllBytes((Join-Path $repSub 'a-00002500.png'), @(0, 1))
    [IO.File]::WriteAllBytes((Join-Path $dumpDir 'fadd7f8038f3651-00002500.png'), @(0, 1))
    $scan = Scan-TexturePack $packRoot
    Check 'parent auto-detects replacements' ($scan.Ok -and $scan.AutoSub -and ($scan.Path -ieq (Join-Path $packRoot 'replacements')))
    Check 'junk high-bit legacy name does not abort sibling or subdir scan' ($scan.Count -eq 2 -and $scan.Skipped -eq 2 -and -not $scan.MultiGame)
    $overFiles = Scan-TexturePack $packRoot -MaxFiles 1
    Check 'Scan-TexturePack rejects pack over MaxFiles' (-not $overFiles.Ok -and $overFiles.Truncated -and $overFiles.Error -match 'replacement textures')
    $overEntries = Scan-TexturePack $packRoot -MaxVisited 1
    Check 'Scan-TexturePack rejects pack over MaxVisited' (-not $overEntries.Ok -and $overEntries.Truncated -and $overEntries.Error -match 'entries')

    $multiRoot = Join-Path $Root 'packs\multi'
    $m1 = Join-Path $multiRoot 'SCUS-97142\replacements'
    $m2 = Join-Path $multiRoot 'SLUS-20001\replacements'
    New-Item -ItemType Directory -Force -Path $m1, $m2 | Out-Null
    [IO.File]::WriteAllBytes((Join-Path $m1 'a-00002500.dds'), @(0, 1))
    [IO.File]::WriteAllBytes((Join-Path $m2 'b-00002500.dds'), @(0, 1))
    $mScan = Scan-TexturePack $multiRoot
    Check 'multi-game parent is rejected cleanly' (-not $mScan.Ok -and -not $mScan.AutoSub -and $mScan.MultiGame -and ($mScan.Error -match 'multiple replacements'))

    $nestedRoot = Join-Path $Root 'packs\nested'
    $nestedLeaf = Join-Path $nestedRoot 'SCUS-97142\replacements\sub\replacements'
    New-Item -ItemType Directory -Force -Path $nestedLeaf | Out-Null
    [IO.File]::WriteAllBytes((Join-Path $nestedLeaf 'c-00002500.dds'), @(0, 1))
    $nScan = Scan-TexturePack $nestedRoot
    Check 'nested replacements inside single game replacements is not treated as MultiGame' ($nScan.Ok -and -not $nScan.MultiGame -and $nScan.Count -eq 1)

    $overBytes = Scan-TexturePack $packRoot -MaxPathBytes 1
    Check 'Scan-TexturePack rejects pack exceeding MaxPathBytes' (-not $overBytes.Ok -and $overBytes.Truncated -and ($overBytes.Error -match 'path storage'))

    $byteTest = Join-Path $Root 'packs\byte_dup'
    $ddsSub = Join-Path $byteTest 'longer_subdir'
    New-Item -ItemType Directory -Force -Path $ddsSub | Out-Null
    $pngPath = Join-Path $byteTest 'a-00002500.png'
    $ddsPath = Join-Path $ddsSub 'a-00002500.dds'
    [IO.File]::WriteAllBytes($pngPath, @(0, 1))
    [IO.File]::WriteAllBytes($ddsPath, @(0, 1))
    $pngBytes = [Text.Encoding]::UTF8.GetByteCount($pngPath)
    $bRep = Scan-TexturePack $byteTest -MaxPathBytes $pngBytes
    Check 'Scan-TexturePack rejects when winning .dds pushes path storage over MaxPathBytes' (-not $bRep.Ok -and $bRep.Truncated -and ($bRep.Error -match 'path storage'))

    $byteTest2 = Join-Path $Root 'packs\byte_dup2'
    $pngSub2 = Join-Path $byteTest2 'longer_subdir'
    New-Item -ItemType Directory -Force -Path $pngSub2 | Out-Null
    $ddsPath2 = Join-Path $byteTest2 'a-00002500.dds'
    $pngPath2 = Join-Path $pngSub2 'a-00002500.png'
    [IO.File]::WriteAllBytes($ddsPath2, @(0, 1))
    [IO.File]::WriteAllBytes($pngPath2, @(0, 1))
    $ddsBytes2 = [Text.Encoding]::UTF8.GetByteCount($ddsPath2)
    $bKeep = Scan-TexturePack $byteTest2 -MaxPathBytes $ddsBytes2
    Check 'Scan-TexturePack ignores shadowed .png path bytes when .dds wins under MaxPathBytes' ($bKeep.Ok -and $bKeep.Count -eq 1 -and $bKeep.Duplicates -eq 1)

    # 2b. Unique runtime Name counting (ignores .dds/.png/TCC-bit-14 duplicates) and >1024-file replacements auto-detection
    $dupDir = Join-Path $Root 'packs\dups\replacements'
    New-Item -ItemType Directory -Force -Path $dupDir | Out-Null
    [IO.File]::WriteAllBytes((Join-Path $dupDir '000000000000000A-00005dd3.dds'), @(0, 1))
    [IO.File]::WriteAllBytes((Join-Path $dupDir 'a-00001dd3.png'), @(0, 1))
    [IO.File]::WriteAllBytes((Join-Path $dupDir 'b-00002500.dds'), @(0, 1))
    $dupOk = Scan-TexturePack $dupDir -MaxFiles 2
    Check 'unique Name key deduplicates shadows and respects MaxFiles' ($dupOk.Ok -and $dupOk.Count -eq 2 -and $dupOk.Duplicates -eq 1 -and $dupOk.Skipped -eq 0)
    $dupOver = Scan-TexturePack $dupDir -MaxFiles 1
    Check 'unique Name key rejects packs exceeding MaxFiles' (-not $dupOver.Ok -and $dupOver.Truncated)

    $noisyRoot = Join-Path $Root 'packs\noisy'
    $noisyRep = Join-Path $noisyRoot 'replacements'
    $noisySub = Join-Path $noisyRep 'zzzz'
    $noisyDump = Join-Path $noisyRoot 'dumps'
    New-Item -ItemType Directory -Force -Path $noisySub, $noisyDump | Out-Null
    for ($i = 0; $i -lt 1030; $i++) {
        [IO.File]::WriteAllBytes((Join-Path $noisyRep ('note_{0:D4}.txt' -f $i)), @(0))
    }
    [IO.File]::WriteAllBytes((Join-Path $noisySub 'a-00002500.dds'), @(0, 1))
    [IO.File]::WriteAllBytes((Join-Path $noisyDump 'b-00002500.png'), @(0, 1))
    $noisyScan = Scan-TexturePack $noisyRoot
    Check 'replacements auto-detect survives >1024 unrelated files without falling back to dumps' ($noisyScan.Ok -and $noisyScan.AutoSub -and ($noisyScan.Path -ieq $noisyRep) -and $noisyScan.Count -eq 1)

    # 3. Archive-only and wrong-name folders fail with helpful messages
    $zipDir = Join-Path $Root 'packs\zipped'
    New-Item -ItemType Directory -Force -Path $zipDir | Out-Null
    [IO.File]::WriteAllBytes((Join-Path $zipDir 'pack.zip'), @(80, 75))
    $zScan = Scan-TexturePack $zipDir
    Check 'archive-only folder explains to extract' (-not $zScan.Ok -and $zScan.Error -match 'Extract')

    $badDir = Join-Path $Root 'packs\renamed'
    New-Item -ItemType Directory -Force -Path $badDir | Out-Null
    [IO.File]::WriteAllBytes((Join-Path $badDir 'hero.png'), @(0))
    $bScan = Scan-TexturePack $badDir
    Check 'non-PCSX2 images explain naming' (-not $bScan.Ok -and $bScan.Error -match 'PCSX2')

    # 4. Persistence in app.json and switches.txt (preserving comments and unrelated switches)
    $gName = 'Primal'
    Write-Game @{ name = $gName; source = 'H:\Games\Primal.iso'; built = '2026-12-15T12:00:00'; iso = 'disc.iso'; sections = @('60 fps', $WholeFile) }
    $swFile = Get-GameFile $gName 'switches.txt'
    [IO.File]::WriteAllText($swFile, "# user comment`r`nPS2_SCALE=3`r`nPS2_TEX_PACK=old\\path`r`n", (New-Object Text.UTF8Encoding($false)))
    $targetPack = Join-Path $packRoot 'replacements'
    Set-GameTexturePack $gName $targetPack
    $swLines = @([IO.File]::ReadAllLines($swFile, [Text.Encoding]::UTF8))
    Check 'keeps user comment' ($swLines -contains '# user comment')
    Check 'keeps unrelated switch' ($swLines -contains 'PS2_SCALE=3')
    Check 'replaces PS2_TEX_PACK cleanly' (@($swLines | Where-Object { $_ -like 'PS2_TEX_PACK=*' }).Count -eq 1 -and (Read-TexturePackSwitch $gName) -eq '..\..\packs\SCUS-97142\replacements')
    Check 'Get-GameTexturePack resolves saved pack' ((Get-GameTexturePack $gName) -eq $targetPack)
    $labels = @(Get-ExtraLabels (Read-Game $gName))
    Check 'Get-ExtraLabels adds HD textures chip and patch chips' (($labels -contains 'HD textures') -and ($labels -contains '60 fps') -and ($labels -contains 'Patch file'))

    # 5. Clearing removes PS2_TEX_PACK without deleting other switches; clearing empty switches.txt deletes file
    Set-GameTexturePack $gName ''
    Check 'clear keeps unrelated switches' ((Get-Content -LiteralPath $swFile -Raw) -match 'PS2_SCALE=3' -and (Read-TexturePackSwitch $gName) -eq '')
    [IO.File]::WriteAllText($swFile, "PS2_TEX_PACK=foo\r\n", (New-Object Text.UTF8Encoding($false)))
    [void](Sync-TexturePackSwitch $gName '')
    Check 'empty switches.txt removed on clear' (-not (Test-Path -LiteralPath $swFile))

    # 6. Switch parsing parity with host/switch_file.cpp, UTF-16LE preservation, portability, and 3-state disable
    [IO.File]::WriteAllText($swFile, "PS2_TEX_PACK=`"C:\my pack\replacements`"`r`n", (New-Object Text.UTF8Encoding($false)))
    Check 'reads quoted PS2_TEX_PACK value' ((Read-TexturePackSwitch $gName) -eq 'C:\my pack\replacements')
    [IO.File]::WriteAllText($swFile, "# utf16 comment`r`nPS2_SCALE=3`r`nPS2_TEX_PACK=old\\path`r`n", [Text.Encoding]::Unicode)
    Set-GameTexturePack $gName $targetPack
    $swAfterUtf16 = @([IO.File]::ReadAllLines($swFile, [Text.Encoding]::UTF8))
    Check 'UTF-16LE switches.txt preserves comments and switches without mojibake' (($swAfterUtf16 -contains '# utf16 comment') -and ($swAfterUtf16 -contains 'PS2_SCALE=3') -and (Read-TexturePackSwitch $gName) -eq '..\..\packs\SCUS-97142\replacements')
    $movedRoot = Join-Path ([IO.Path]::GetTempPath()) ('app-tex-pack-moved-' + [Guid]::NewGuid().ToString('N'))
    try {
        Copy-Item -LiteralPath $Root -Destination $movedRoot -Recurse -Force
        $origRoot = $Root; $origGames = $GamesDir
        $Root = $movedRoot; $GamesDir = Join-Path $movedRoot 'games'
        try {
            Check 'moving app folder preserves portable root pack path' ((Get-GameTexturePack $gName) -eq (Join-Path $movedRoot 'packs\SCUS-97142\replacements'))
        } finally {
            $Root = $origRoot; $GamesDir = $origGames
        }
    } finally {
        Remove-Item -LiteralPath $movedRoot -Recurse -Force -ErrorAction SilentlyContinue
    }
    Check 'ConvertTo-Arg quotes drive root, trailing slash, UNC, and embedded quote' ((ConvertTo-Arg 'C:\') -eq '"C:\\"' -and (ConvertTo-Arg 'C:\my pack\') -eq '"C:\my pack\\"' -and (ConvertTo-Arg 'C:\my pack') -eq '"C:\my pack"' -and (ConvertTo-Arg '\\server\share\pack') -eq '"\\server\share\pack"' -and (ConvertTo-Arg 'a\"b') -eq '"a\\\"b"' -and (ConvertTo-Arg '0') -eq '0')
    $overridePack = Join-Path $Root 'packs\hand_edited'
    [IO.File]::WriteAllText($swFile, "PS2_TEX_PACK=$overridePack`r`n", (New-Object Text.UTF8Encoding($false)))
    Check 'hand-edited switches.txt overrides app.json tex_pack' ((Get-GameTexturePack $gName) -eq $overridePack)
    [IO.File]::WriteAllText($swFile, "set `"PS2_TEX_PACK=$overridePack`"`r`nps2_tex_pack=D:\ignored\r`nPS2_TEX_PACK=`r`n", (New-Object Text.UTF8Encoding($false)))
    Check 'empty trailing and lowercase PS2_TEX_PACK are ignored like switch_file.cpp' ((Read-TexturePackSwitch $gName) -eq $overridePack)
    [IO.File]::WriteAllText($swFile, "PS2_TEX_PACK=0`r`n", (New-Object Text.UTF8Encoding($false)))
    $swState = Read-TexturePackSwitchState $gName
    Check 'PS2_TEX_PACK=0 returns disabled state and outranks app.json' ($swState.State -eq 'disabled' -and (Get-GameTexturePack $gName) -eq '' -and ((Get-ExtraLabels (Read-Game $gName)) -notcontains 'HD textures'))
    $rootOnlyRel = Join-Path $Root 'my_pack'
    $gameOnlyRel = Join-Path $GamesDir "$gName\my_pack"
    New-Item -ItemType Directory -Force -Path $rootOnlyRel | Out-Null
    [IO.File]::WriteAllText($swFile, "PS2_TEX_PACK=my_pack`r`n", (New-Object Text.UTF8Encoding($false)))
    Check 'relative switch path resolves against games\<name> rather than app root' ((Get-GameTexturePack $gName) -eq [IO.Path]::GetFullPath($gameOnlyRel))

    # 6b. switches.txt locked I/O safety and 64 KB read cap
    [IO.File]::WriteAllText($swFile, "# keep me`r`nPS2_SCALE=3`r`nPS2_TEX_PACK=old\\path`r`n", (New-Object Text.UTF8Encoding($false)))
    $lockFs = [IO.File]::Open($swFile, [IO.FileMode]::Open, [IO.FileAccess]::ReadWrite, [IO.FileShare]::None)
    try {
        # app.json names a pack: it stays on screen while switches.txt cannot be read
        $savedGame = Read-Game $gName
        $savedGame.tex_pack = 'my_pack'
        Write-Game $savedGame
        $lockedState = Read-TexturePackSwitchState $gName
        $syncOk = Sync-TexturePackSwitch $gName $targetPack
        Check 'locked switches.txt read returns error state and aborts sync without truncating' ($lockedState.State -eq 'error' -and -not $syncOk)
        # app.json still names a pack: it stays on screen while switches.txt cannot be read
        Check 'locked switches.txt keeps the saved pack on screen' ((Get-GameTexturePack $gName) -eq (Resolve-AppPath 'my_pack'))
        Check 'the HD textures chip stays on while switches.txt is locked' ((Get-ExtraLabels (Read-Game $gName)) -contains 'HD textures')
        $lockedLaunch = Resolve-LaunchTexturePack $gName
        Check 'locked switches.txt reports the error and the launch asks before starting without it' ($lockedLaunch.Status -eq 'error' -and $lockedLaunch.Error -match 'switches.txt' -and $lockedLaunch.Error -match [regex]::Escape($lockedState.Error))
        # a save that cannot reach switches.txt keeps the old pack and reports the failure
        $saveOk = Set-GameTexturePack $gName $targetPack
        Check 'a save with a locked switches.txt fails and keeps the previous pack' (-not $saveOk -and (Read-Game $gName).tex_pack -ne '')
        # a game without a saved pack runs as it is: no question, no noise
        $noPackGame = Read-Game $gName
        $noPackGame.tex_pack = ''
        Write-Game $noPackGame
        $noPackLaunch = Resolve-LaunchTexturePack $gName
        Check 'a game without a saved pack runs without the HD texture question when switches.txt is locked' ($noPackLaunch.Status -eq 'none' -and -not $noPackLaunch.Error)
        # corrupt app.json with locked switches.txt: saved pack is unknown, launcher stops with an error
        $appJsonPath = Get-GameFile $gName 'app.json'
        $savedAppJson = Get-Content -LiteralPath $appJsonPath -Raw -Encoding UTF8
        try {
            [IO.File]::WriteAllText($appJsonPath, '{broken json', (New-Object Text.UTF8Encoding($false)))
            $unknownLaunch = Resolve-LaunchTexturePack $gName
            Check 'corrupt app.json with locked switches.txt reports unknown saved pack error' ($unknownLaunch.Status -eq 'error' -and $unknownLaunch.Error -match 'cannot be read either')
            Remove-Item -LiteralPath $appJsonPath -Force
            $missingRecordLaunch = Resolve-LaunchTexturePack $gName
            Check 'missing app.json with locked switches.txt reports unknown saved pack error' ($missingRecordLaunch.Status -eq 'error' -and $missingRecordLaunch.Error -match 'cannot be read either')
        } finally {
            [IO.File]::WriteAllText($appJsonPath, $savedAppJson, (New-Object Text.UTF8Encoding($false)))
        }
    } finally {
        $lockFs.Dispose()
    }
    $afterLock = Get-Content -LiteralPath $swFile -Raw
    Check 'locked switches.txt keeps original comments and switches intact' ($afterLock -match '# keep me' -and $afterLock -match 'PS2_SCALE=3' -and (Read-TexturePackSwitch $gName) -eq 'old\\path')
    $bigPad = ('# ' + ('x' * 78) + "`r`n") * 850
    [IO.File]::WriteAllText($swFile, $bigPad + "PS2_TEX_PACK=C:\beyond_64k`r`n", (New-Object Text.UTF8Encoding($false)))
    Check 'switches.txt read ignores lines past 64 KB like host/main.cpp' ((Read-TexturePackSwitchState $gName).State -eq 'absent')

    # 7. Test-SetupNeeded detects missing Windows binaries, missing/stale .platform, custom stamp, or foreign wgpu-native
    $setupRoot = Join-Path $Root 'setup_root'
    $savedRoot = $Root
    $Root = $setupRoot
    try {
        New-Item -ItemType Directory -Force -Path (Join-Path $setupRoot 'scripts'), (Join-Path $setupRoot 'build\tools'), (Join-Path $setupRoot 'third_party\wgpu-native\lib'), (Join-Path $setupRoot 'third_party\sdl2\lib') | Out-Null
        [IO.File]::WriteAllText((Join-Path $setupRoot 'scripts\fetch_wgpu.sh'), "pinned=v29.0.1.1`n", (New-Object Text.UTF8Encoding($false)))
        foreach ($stub in 'build\tools\eerecomp.exe', 'build\tools\vurecomp.exe', 'third_party\wgpu-native\lib\libwgpu_native.a', 'third_party\sdl2\lib\libSDL2.dll.a') {
            [IO.File]::WriteAllBytes((Join-Path $setupRoot $stub), @(0))
        }
        Check 'Test-SetupNeeded true when .platform stamp missing' (Test-SetupNeeded)
        $stampPath = Join-Path $setupRoot 'third_party\wgpu-native\.platform'
        [IO.File]::WriteAllText($stampPath, "windows-x86_64-gnu v28.0.0.0`n", (New-Object Text.UTF8Encoding($false)))
        Check 'Test-SetupNeeded true on wgpu version mismatch' (Test-SetupNeeded)
        [IO.File]::WriteAllText($stampPath, "windows-x86_64-gnu v30.0.0.1 custom`n", (New-Object Text.UTF8Encoding($false)))
        Check 'Test-SetupNeeded false on custom wgpu stamp' (-not (Test-SetupNeeded))
        [IO.File]::WriteAllText($stampPath, "windows-x86_64-gnu v29.0.1.1`n", (New-Object Text.UTF8Encoding($false)))
        Check 'Test-SetupNeeded false when stamped Windows tools present' (-not (Test-SetupNeeded))
        $soPath = Join-Path $setupRoot 'third_party\wgpu-native\lib\libwgpu_native.so'
        [IO.File]::WriteAllBytes($soPath, @(0))
        Check 'Test-SetupNeeded true on Linux wgpu .so even with stamp' (Test-SetupNeeded)
        Remove-Item -LiteralPath $soPath -Force
        Remove-Item -LiteralPath (Join-Path $setupRoot 'scripts\fetch_wgpu.sh') -Force
        Check 'Test-SetupNeeded true when fetch_wgpu.sh missing' (Test-SetupNeeded)
    } finally {
        $Root = $savedRoot
    }

    # 8. Resolve-LaunchTexturePack validates saved packs before launch
    $launchDir = Join-Path $Root 'packs\launch_check'
    New-Item -ItemType Directory -Force -Path $launchDir | Out-Null
    [IO.File]::WriteAllBytes((Join-Path $launchDir 'a-00002500.dds'), @(0, 1))
    [IO.File]::WriteAllBytes((Join-Path $launchDir 'b-00002500.dds'), @(0, 1))
    Set-GameTexturePack $gName $launchDir
    $lpOk = Resolve-LaunchTexturePack $gName
    Check 'Resolve-LaunchTexturePack accepts valid saved pack' ($lpOk.Status -eq 'ok' -and ($lpOk.Path -ieq $launchDir))
    $lpCap = Resolve-LaunchTexturePack $gName -MaxFiles 1
    Check 'Resolve-LaunchTexturePack rejects saved pack over cap' ($lpCap.Status -eq 'invalid' -and ($lpCap.Error -match 'replacement textures'))
    $lpPathCap = Resolve-LaunchTexturePack $gName -MaxPathBytes 1
    Check 'Resolve-LaunchTexturePack rejects saved pack over MaxPathBytes' ($lpPathCap.Status -eq 'invalid' -and ($lpPathCap.Error -match 'path storage'))
    $lpSizeCap = Resolve-LaunchTexturePack $gName -MaxFileBytes 1
    Check 'Resolve-LaunchTexturePack rejects saved pack with only oversized files' ($lpSizeCap.Status -eq 'invalid' -and ($lpSizeCap.Error -match 'per-file limit'))
    # Oversized .dds shadows a small .png of the same key (runtime resolves duplicates before decode size check)
    $shadowDir = Join-Path $Root 'packs\shadow_oversize'
    New-Item -ItemType Directory -Force -Path $shadowDir | Out-Null
    [IO.File]::WriteAllBytes((Join-Path $shadowDir 'c-00002500.dds'), @(0, 1, 2, 3))
    [IO.File]::WriteAllBytes((Join-Path $shadowDir 'c-00002500.png'), @(0))
    $shadowScan = Scan-TexturePack $shadowDir -MaxFileBytes 2
    Check 'oversized .dds winner shadows small .png and is not counted as ready' (-not $shadowScan.Ok -and $shadowScan.Count -eq 0 -and $shadowScan.Oversized -eq 1 -and $shadowScan.Duplicates -eq 1)
    Remove-Item -LiteralPath (Join-Path $launchDir 'a-00002500.dds'), (Join-Path $launchDir 'b-00002500.dds') -Force
    $lpEmpty = Resolve-LaunchTexturePack $gName
    Check 'Resolve-LaunchTexturePack rejects emptied saved pack' ($lpEmpty.Status -eq 'invalid' -and ($lpEmpty.Error -match 'no longer usable'))
    Remove-Item -LiteralPath $launchDir -Recurse -Force
    $lpMiss = Resolve-LaunchTexturePack $gName
    Check 'Resolve-LaunchTexturePack detects missing saved pack' ($lpMiss.Status -eq 'missing')
    Set-GameTexturePack $gName $multiRoot
    $lpMulti = Resolve-LaunchTexturePack $gName
    Check 'Resolve-LaunchTexturePack rejects multi-game saved pack' ($lpMulti.Status -eq 'invalid' -and ($lpMulti.Error -match 'multiple replacements'))
    Set-GameTexturePack $gName ''
    $lpNone = Resolve-LaunchTexturePack $gName
    Check 'Resolve-LaunchTexturePack returns none when cleared' ($lpNone.Status -eq 'none')
    [IO.File]::WriteAllText($swFile, "PS2_TEX_PACK=0`r`n", (New-Object Text.UTF8Encoding($false)))
    $lpOff = Resolve-LaunchTexturePack $gName
    Check 'Resolve-LaunchTexturePack returns none when disabled' ($lpOff.Status -eq 'none')
} finally {
    Remove-Item -LiteralPath $Root -Recurse -Force -ErrorAction SilentlyContinue
}

"app tex-pack: $failed failed"
exit $(if ($failed) { 1 } else { 0 })
