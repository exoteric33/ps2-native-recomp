# PS2 Native Recomp: the Windows app. Double-click Start.cmd (in the folder above this one) to open it.
#
# One window, four screens: welcome, choose the disc image, build, done (Play / desktop shortcut). It adds no build
# logic of its own and runs the repo's scripts as child processes, with only the portable tools on the PATH:
#   1. scripts\portable.ps1 -ForApp   downloads the build tools into tools\portable (only what is missing; the
#                                     "@app download <done> <total>" lines of that script drive the progress bar),
#   2. scripts\setup.sh --native-only fetches the graphics and window libraries, builds the translator tools,
#   3. scripts\port.sh <name> <image> --native-only   turns the disc image into build\native-<name>\ps2run.exe.
# A built game can be made faster (the button "Make it faster" on the done and welcome screens): the same port.sh with
# --no-explore, which compiles the vector programs that ps2run recorded while the game was played.
# Their output goes to games\<name>\build.log and shows under "Show details". After a build the game's start command
# is kept in games\<name>\app.json, which Play, the desktop shortcut and the welcome screen read. Details: docs\app.md
#
# Windows PowerShell 5.1 and WinForms only (both are part of Windows 10/11). Keep this file plain ASCII: PowerShell 5.1
# reads a file without a byte order mark in the ANSI code page.

Set-StrictMode -Version 2
$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'

$Root = Split-Path -Parent $PSScriptRoot
$ToolsDir = Join-Path $Root 'tools\portable'
$GamesDir = Join-Path $Root 'games'
$AppTitle = 'PS2 Native Recomp'
$ToolsDownloadMb = 312   # portable.ps1 (284 MB) + wgpu-native (15 MB) + SDL2 (14 MB), see docs\portable.md

# The player's home folder shows as "~" in the app's logs (app.log, build.log, pack.log and the build log on screen): players post
# them in public, and C:\Users\<name>\... names them. The rules are those of the runner (runtime\include\ps2\hide_home.hpp):
# the folder, its 8.3 short form and its Git Bash form (/c/Users/<name>), without case, \ and / alike, and only
# where the folder stands on its own (C:\Users\al is not C:\Users\alice, D:\x\C:\Users\al is not inside it). A home folder shorter
# than 3 characters is never replaced. PS2_LOG_FULL_PATHS=1 keeps the real paths, for local debugging.
function New-HomePattern {
    if ($env:PS2_LOG_FULL_PATHS -eq '1') { return $null }
    $homes = New-Object 'Collections.Generic.List[string]'
    $profileDir = [string]$env:USERPROFILE
    $add = {
        param([string]$h)
        $h = $h.TrimEnd('\', '/')
        if ($h.Length -lt 3 -or $h -match '^[A-Za-z]:$' -or $h -notmatch '[\\/]') { return }
        if (-not $homes.Contains($h)) { $homes.Add($h) }
    }
    & $add $profileDir
    if ($homes.Count -eq 0) { return $null }
    try { & $add ((New-Object -ComObject Scripting.FileSystemObject).GetFolder($profileDir).ShortPath) } catch { }
    if ($profileDir -match '^([A-Za-z]):(.*)$') { & $add ('/' + $Matches[1].ToLowerInvariant() + $Matches[2]) }
    $parts = @($homes | Sort-Object Length -Descending | ForEach-Object {
        (($_ -split '[\\/]') | ForEach-Object { [Text.RegularExpressions.Regex]::Escape($_) }) -join '[\\/]'
    })
    $name = '[\w.~$\\/-]'    # what may not stand right before the folder (a part of a name or a slash)
    $after = '[^\w.~$\\/-]'  # what ends the name after it, besides a slash, the end, and a full stop followed by one of these
    $pattern = '(?<!' + $name + ')(?:' + ($parts -join '|') + ')(?=[\\/]|\z|' + $after + '|\.(?:\z|' + $after + '))'
    return New-Object Text.RegularExpressions.Regex($pattern, [Text.RegularExpressions.RegexOptions]'IgnoreCase, CultureInvariant')
}
$HomePattern = $null
try { $HomePattern = New-HomePattern } catch { }

function Hide-Home([string]$text) {
    if ($null -eq $HomePattern -or [string]::IsNullOrEmpty($text)) { return $text }
    return $HomePattern.Replace($text, '~')
}

# The problem report of "Send a report": New-ProblemReport and Hide-Private build it, and report-send.ps1 sends it to
# the project's report inbox when the player presses Send. Nothing opens a browser or a mail program.
. (Join-Path $PSScriptRoot 'report.ps1')
. (Join-Path $PSScriptRoot 'report-send.ps1')

function Write-AppLog([string]$text) {
    try {
        New-Item -ItemType Directory -Force -Path $GamesDir | Out-Null
        Add-Content -LiteralPath (Join-Path $GamesDir 'app.log') -Value ('{0:s} {1}' -f (Get-Date), (Hide-Home $text)) -Encoding UTF8
    } catch { }
}

function Show-Fatal([string]$text) {
    Write-AppLog $text
    try {
        Add-Type -AssemblyName System.Windows.Forms
        [void][Windows.Forms.MessageBox]::Show("The app hit a problem and could not continue.`n`n$text`n`nThe details are in $(Join-Path $GamesDir 'app.log')", $AppTitle, 'OK', 'Error')
    } catch { }
}

# Everything below is wrapped, so a failure shows a message box instead of a window that silently never opens.
try {

# A file from a zip download carries the "from the internet" mark; clear it on our own scripts (the launcher already
# runs them with the execution policy bypassed, this only keeps PowerShell from asking questions).
try { Get-ChildItem -LiteralPath $PSScriptRoot, (Join-Path $Root 'scripts') -File -Filter *.ps1 | Unblock-File } catch { }

Add-Type -AssemblyName System.Windows.Forms
Add-Type -AssemblyName System.Drawing
try {
    # Draw sharp (not stretched) on screens with 125 % / 150 % scaling.
    Add-Type -Namespace Ps2App -Name Native -MemberDefinition '[System.Runtime.InteropServices.DllImport("user32.dll")] public static extern bool SetProcessDPIAware();'
    [void][Ps2App.Native]::SetProcessDPIAware()
} catch { }
[Windows.Forms.Application]::EnableVisualStyles()
try { [Windows.Forms.Application]::SetCompatibleTextRenderingDefault($false) } catch { }
[Windows.Forms.Application]::SetUnhandledExceptionMode('CatchException')
[Windows.Forms.Application]::add_ThreadException({ param($sender, $e) Show-Fatal $e.Exception.ToString() })

# ---------------------------------------------------------------------------------------------------------------------
# Helpers that know nothing about the window

function Get-SafeName([string]$fileName) {
    $n = [IO.Path]::GetFileNameWithoutExtension($fileName)
    $n = $n -replace '\([^)]*\)|\[[^\]]*\]', ' '                      # "(USA)", "[SLUS-12345]"
    $n = $n.Normalize([Text.NormalizationForm]::FormD) -replace '\p{M}', ''  # u-umlaut -> u
    $n = ($n -replace '[^A-Za-z0-9]+', '-').Trim('-')
    if ($n.Length -gt 32) { $n = $n.Substring(0, 32).Trim('-') }
    if (-not $n) { $n = 'game' }
    $n
}

function Test-GameName([string]$name) { $name -match '^[A-Za-z0-9][A-Za-z0-9_-]{0,31}$' }

function Get-GameFile([string]$name, [string]$file) { Join-Path (Join-Path $GamesDir $name) $file }

function Read-Game([string]$name, [switch]$Strict) {
    $file = Get-GameFile $name 'app.json'
    if (-not (Test-Path -LiteralPath $file)) { return $null }
    try { $json = Get-Content -LiteralPath $file -Raw -Encoding UTF8 | ConvertFrom-Json }
    catch { if ($Strict) { throw }; return $null }
    $game = New-GameRecord $name
    foreach ($key in @($game.Keys)) {
        if ($key -eq 'sections') { continue }
        $prop = $json.PSObject.Properties[$key]
        if ($prop -and $null -ne $prop.Value) { $game[$key] = [string]$prop.Value }
    }
    $list = $json.PSObject.Properties['sections']
    if ($list -and $null -ne $list.Value) { $game.sections = @($list.Value | ForEach-Object { [string]$_ }) }
    $game
}

# What the app keeps per game in games\<name>\app.json. pnach, sections, patches and widescreen are about the PCSX2 patches the
# game was built with: the patch file and the ticked sections (the choice is offered again at the next build), the list of
# data patches that ps2run writes into memory while the game runs, and whether the game is played in 16:9.
function New-GameRecord([string]$name) {
    @{ name = $name; source = ''; built = ''; took = ''; elf = ''; iso = ''; pnach = ''; sections = @(); patches = ''; widescreen = ''; tex_pack = ''; trophy_lua = ''; trophy_trp = ''; trophy_meta = ''; trophy_ra = '' }
}

function Write-Game($game) {
    $full = New-GameRecord $game.name
    foreach ($key in @($game.Keys)) { $full[$key] = $game[$key] }
    $full.sections = @($full.sections)
    New-Item -ItemType Directory -Force -Path (Join-Path $GamesDir $full.name) | Out-Null
    ($full | ConvertTo-Json) | Set-Content -LiteralPath (Get-GameFile $full.name 'app.json') -Encoding UTF8
}

# A name is free when no game folder uses it, or the folder was made by this app for the same disc image.
function Get-NameProblem([string]$name, [string]$image) {
    if (-not (Test-GameName $name)) { return 'Use letters, numbers, - and _ only (up to 32 characters, starting with a letter or number).' }
    $folder = Join-Path $GamesDir $name
    if (-not (Test-Path -LiteralPath $folder)) { return $null }
    $game = Read-Game $name
    if ($game -and $game.source -ieq $image) { return $null }
    'A different game already uses this name. Please choose another name.'
}

function Get-FreeName([string]$name, [string]$image) {
    $candidate = $name
    for ($i = 2; (Get-NameProblem $candidate $image) -and $i -lt 100; $i++) { $candidate = "$name-$i" }
    $candidate
}

# Built games, newest first (all of them; the welcome screen scrolls): the ones with an app.json that says built and a runner that exists.
function Get-BuiltGames {
    $found = @()
    if (Test-Path -LiteralPath $GamesDir) {
        foreach ($dir in Get-ChildItem -LiteralPath $GamesDir -Directory) {
            $game = Read-Game $dir.Name
            if ($game -and $game.built -and (Test-Path -LiteralPath (Join-Path $Root "build\native-$($dir.Name)\ps2run.exe"))) { $found += $game }
        }
    }
    @($found | Sort-Object { $_.built } -Descending)
}

function Resolve-AppPath([string]$path) {
    if ([IO.Path]::IsPathRooted($path)) { return $path }
    Join-Path $Root $path
}

# The path as app.json keeps it: relative to the app folder when it lies inside it (so the folder can be moved), else as it is.
function Get-RootRelative([string]$file) {
    if ($file.StartsWith($Root + '\', [StringComparison]::OrdinalIgnoreCase)) { return $file.Substring($Root.Length + 1) }
    $file
}

function Get-RegionTokenSize([string]$token) {
    try {
        if (-not $token -or $token.Length -lt 2 -or $token[0] -cne 'r') { return '' }
        $body = $token.Substring(1)
        $sep = $body.IndexOf('x', [StringComparison]::Ordinal)
        if ($sep -ge 0) {
            $wStr = $body.Substring(0, $sep)
            $hStr = $body.Substring($sep + 1)
            if ($wStr -notmatch '^[0-9]{1,5}$' -or $hStr -notmatch '^[0-9]{1,5}$') { return '' }
            $rw = [int]::Parse($wStr, [Globalization.CultureInfo]::InvariantCulture)
            $rh = [int]::Parse($hStr, [Globalization.CultureInfo]::InvariantCulture)
            if (($rw -gt 0 -or $rh -gt 0) -and $rw -le 8192 -and $rh -le 8192) { return "$rw,$rh" }
            return ''
        }
        if ($body -notmatch '^[0-9a-fA-F]{1,16}$') { return '' }
        $hex16 = $body.PadLeft(16, '0')
        $maxy = [int][Convert]::ToUInt16($hex16.Substring(0, 4), 16); if ($maxy -ge 32768) { $maxy -= 65536 }
        $miny = [int][Convert]::ToUInt16($hex16.Substring(4, 4), 16); if ($miny -ge 32768) { $miny -= 65536 }
        $maxx = [int][Convert]::ToUInt16($hex16.Substring(8, 4), 16); if ($maxx -ge 32768) { $maxx -= 65536 }
        $minx = [int][Convert]::ToUInt16($hex16.Substring(12, 4), 16); if ($minx -ge 32768) { $minx -= 65536 }
        if ($maxx -lt $minx -or $maxy -lt $miny) { return '' }
        $rw = $maxx - $minx
        $rh = $maxy - $miny
        if (($rw -gt 0 -or $rh -gt 0) -and $rw -le 8192 -and $rh -le 8192) { return "$rw,$rh" }
        ''
    } catch {
        ''
    }
}

function Test-RegionToken([string]$token) {
    [bool](Get-RegionTokenSize $token)
}

function Get-TexturePackFileKey([string]$file) {
    try {
        if (-not $file) { return '' }
        $dot = $file.LastIndexOf('.')
        if ($dot -le 0) { return '' }
        $ext = $file.Substring($dot).ToLowerInvariant()
        if ($ext -ne '.dds' -and $ext -ne '.png') { return '' }
        $parts = $file.Substring(0, $dot).Split('-')
        if ($parts.Length -lt 2 -or $parts.Length -gt 4) { return '' }
        foreach ($p in $parts) { if (-not $p) { return '' } }
        if ($parts[0] -notmatch '^[0-9a-fA-F]{1,16}$') { return '' }
        if ($parts[$parts.Length - 1] -notmatch '^[0-9a-fA-F]{8}$') { return '' }
        $texKey = [Convert]::ToUInt64($parts[0], 16).ToString('x')
        $bitsVal = [Convert]::ToUInt32($parts[$parts.Length - 1], 16)
        if (($bitsVal -band [uint32]0x4000) -ne 0) { $bitsVal -= [uint32]0x4000 }
        $bitsKey = '{0:x8}' -f $bitsVal
        $clutKey = '0'
        $regKey = '0,0'
        if ($parts.Length -eq 3) {
            if ($parts[1][0] -ceq 'r') {
                $regKey = Get-RegionTokenSize $parts[1]
                if (-not $regKey) { return '' }
            } else {
                if ($parts[1] -notmatch '^[0-9a-fA-F]{1,16}$') { return '' }
                $clutKey = [Convert]::ToUInt64($parts[1], 16).ToString('x')
            }
        } elseif ($parts.Length -eq 4) {
            if ($parts[1] -notmatch '^[0-9a-fA-F]{1,16}$') { return '' }
            $clutKey = [Convert]::ToUInt64($parts[1], 16).ToString('x')
            $regKey = Get-RegionTokenSize $parts[2]
            if (-not $regKey) { return '' }
        }
        "$texKey|$clutKey|$bitsKey|$regKey"
    } catch {
        ''
    }
}

function Test-TexturePackFileName([string]$file) {
    [bool](Get-TexturePackFileKey $file)
}

function Get-SwitchFilePath([string]$name) {
    $plain = Get-GameFile $name 'switches.txt'
    if (Test-Path -LiteralPath $plain -PathType Leaf) { return $plain }
    $doubled = Get-GameFile $name 'switches.txt.txt'
    if (Test-Path -LiteralPath $doubled -PathType Leaf) { return $doubled }
    $plain
}

function Resolve-SwitchLine([string]$raw) {
    $line = $raw.Trim()
    if (-not $line -or $line.StartsWith('#')) { return '' }
    if ($line -imatch '^set\s+(.*)$') { $line = $Matches[1].Trim() }
    if ($line.Length -ge 2 -and $line.StartsWith('"') -and $line.EndsWith('"')) { $line = $line.Substring(1, $line.Length - 2).Trim() }
    $line
}

# Why the last read or write of a game's switches.txt failed: the dialogs show it, the log keeps it too.
$script:LastTexturePackError = ''

function Get-TexturePackErrorText {
    $why = Get-Variable -Name LastTexturePackError -ValueOnly -ErrorAction SilentlyContinue
    if ($why) { return $why }
    'no further detail'
}

function Read-TexturePackSwitchState([string]$name) {
    $file = Get-SwitchFilePath $name
    if (-not (Test-Path -LiteralPath $file -PathType Leaf)) { return @{ State = 'absent'; Value = '' } }
    $state = 'absent'
    $found = ''
    $maxBytes = 65536
    try {
        $fs = [IO.File]::Open($file, [IO.FileMode]::Open, [IO.FileAccess]::Read, [IO.FileShare]::ReadWrite)
        try {
            $buf = New-Object byte[] $maxBytes
            $total = 0
            while ($total -lt $maxBytes) {
                $n = $fs.Read($buf, $total, $maxBytes - $total)
                if ($n -le 0) { break }
                $total += $n
            }
            $ms = New-Object IO.MemoryStream($buf, 0, $total)
            try {
                $sr = New-Object IO.StreamReader($ms, [Text.Encoding]::UTF8, $true)
                try {
                    while ($null -ne ($raw = $sr.ReadLine())) {
                        $inner = Resolve-SwitchLine $raw
                        if (-not $inner) { continue }
                        $eq = $inner.IndexOf('=')
                        if ($eq -lt 0) { continue }
                        $key = $inner.Substring(0, $eq).Trim()
                        if ($key -cne 'PS2_TEX_PACK') { continue }
                        $val = $inner.Substring($eq + 1).Trim()
                        if ($val.Length -ge 2 -and $val.StartsWith('"') -and $val.EndsWith('"')) { $val = $val.Substring(1, $val.Length - 2).Trim() }
                        if (-not $val) { continue }
                        if ($val -eq '0') { $state = 'disabled'; $found = '' } else { $state = 'path'; $found = $val }
                    }
                } finally {
                    $sr.Dispose()
                }
            } finally {
                $ms.Dispose()
            }
        } finally {
            $fs.Dispose()
        }
    } catch {
        $script:LastTexturePackError = $_.Exception.Message
        if (Get-Command Write-AppLog -ErrorAction SilentlyContinue) { Write-AppLog "switches.txt read failed for '$name': $($_.Exception.Message)" }
        return @{ State = 'error'; Value = ''; Error = $_.Exception.Message }
    }
    @{ State = $state; Value = $found }
}

function Read-TexturePackSwitch([string]$name) {
    $st = Read-TexturePackSwitchState $name
    if ($st.State -eq 'path') { return $st.Value }
    ''
}

function Get-GameRelativePackPath([string]$name, [string]$folder) {
    if (-not $folder) { return '' }
    $full = (Resolve-AppPath $folder).TrimEnd('\', '/')
    if ($full -match '^[A-Za-z]:$') { $full += '\' }
    $gamePrefix = (Join-Path $GamesDir $name).TrimEnd('\', '/') + '\'
    if ($full.StartsWith($gamePrefix, [StringComparison]::OrdinalIgnoreCase)) {
        return $full.Substring($gamePrefix.Length)
    }
    $rootPrefix = $Root.TrimEnd('\', '/') + '\'
    if ($full.StartsWith($rootPrefix, [StringComparison]::OrdinalIgnoreCase)) {
        return '..\..\' + $full.Substring($rootPrefix.Length)
    }
    $full
}

# Updates only PS2_TEX_PACK in switches.txt. Reads with BOM detection (any UTF-16LE file is rewritten as UTF-8
# without BOM with all comments and other switches preserved, which host/switch_file.cpp reads identically).
function Sync-TexturePackSwitch([string]$name, [string]$folder) {
    $script:LastTexturePackError = ''
    $file = Get-SwitchFilePath $name
    $kept = New-Object 'Collections.Generic.List[string]'
    $existed = Test-Path -LiteralPath $file -PathType Leaf
    if ($existed) {
        try {
            $fs = [IO.File]::Open($file, [IO.FileMode]::Open, [IO.FileAccess]::Read, [IO.FileShare]::ReadWrite)
            try {
                $sr = New-Object IO.StreamReader($fs, [Text.Encoding]::UTF8, $true)
                try {
                    while ($null -ne ($raw = $sr.ReadLine())) {
                        $inner = Resolve-SwitchLine $raw
                        if ($inner -and $inner -cmatch '^PS2_TEX_PACK\s*=') { continue }
                        $kept.Add($raw)
                    }
                } finally {
                    $sr.Dispose()
                }
            } finally {
                $fs.Dispose()
            }
        } catch {
            $script:LastTexturePackError = $_.Exception.Message
            if (Get-Command Write-AppLog -ErrorAction SilentlyContinue) { Write-AppLog "switches.txt read failed for '$name': $($_.Exception.Message)" }
            return $false
        }
    }
    if ($folder) {
        $stored = Get-GameRelativePackPath $name $folder
        $formatted = if ($stored -match '^\s|\s$') { '"' + $stored + '"' } else { $stored }
        $kept.Add("PS2_TEX_PACK=$formatted")
    }
    $hasContent = @($kept | Where-Object { $_.Trim() -ne '' }).Count -gt 0
    if ($hasContent) {
        $tmp = "$file.tmp.$([Guid]::NewGuid().ToString('N'))"
        try {
            New-Item -ItemType Directory -Force -Path (Join-Path $GamesDir $name) | Out-Null
    if ($b.Trophies -and $b.Trophies.Ra -and (Test-Path -LiteralPath $b.Trophies.Ra)) {
        $raSrcDir = Split-Path -Parent $b.Trophies.Ra
        $raDstDir = Join-Path (Join-Path $GamesDir $name) 'trophy-assets'
        if ([IO.Path]::GetFullPath($raSrcDir).TrimEnd('\') -ine [IO.Path]::GetFullPath($raDstDir).TrimEnd('\')) {
            New-Item -ItemType Directory -Force -Path $raDstDir | Out-Null
            Get-ChildItem -LiteralPath $raSrcDir | ForEach-Object { Copy-Item -LiteralPath $_.FullName -Destination $raDstDir -Recurse -Force }
            $b.Trophies.Ra = Join-Path $raDstDir 'ra_set.json'
        }
    }
            $text = ($kept -join "`r`n") + "`r`n"
            [IO.File]::WriteAllText($tmp, $text, (New-Object Text.UTF8Encoding($false)))
            if ([IO.File]::Exists($file)) { [IO.File]::Replace($tmp, $file, $null) }
            else { [IO.File]::Move($tmp, $file) }
            return $true
        } catch {
            if (Test-Path -LiteralPath $tmp -PathType Leaf) { try { [IO.File]::Delete($tmp) } catch { } }
            $script:LastTexturePackError = $_.Exception.Message
            if (Get-Command Write-AppLog -ErrorAction SilentlyContinue) { Write-AppLog "switches.txt write failed for '$name': $($_.Exception.Message)" }
            return $false
        }
    } elseif ($existed -and -not $folder) {
        try {
            Remove-Item -LiteralPath $file -Force -ErrorAction Stop
            return $true
        } catch {
            $script:LastTexturePackError = $_.Exception.Message
            if (Get-Command Write-AppLog -ErrorAction SilentlyContinue) { Write-AppLog "switches.txt remove failed for '$name': $($_.Exception.Message)" }
            return $false
        }
    }
    $true
}

function Resolve-GameTexturePackPath([string]$name, [string]$raw) {
    if (-not $raw) { return '' }
    if ([IO.Path]::IsPathRooted($raw)) { return $raw }
    $joined = Join-Path (Join-Path $GamesDir $name) $raw
    try { return [IO.Path]::GetFullPath($joined) } catch { return $joined }
}

function Get-GameTexturePack([string]$name) {
    $st = Read-TexturePackSwitchState $name
    # switches.txt is what the game reads; when it cannot be read the last saved pack (app.json) stays on screen and the launch asks
    # before it starts without it (Resolve-LaunchTexturePack)
    if ($st.State -eq 'disabled') { return '' }
    if ($st.State -eq 'path') { return Resolve-GameTexturePackPath $name $st.Value }
    $game = Read-Game $name
    if ($game -and $game.tex_pack) { return Resolve-AppPath $game.tex_pack }
    ''
}

function Set-GameTexturePack([string]$name, [string]$folder) {
    $game = Read-Game $name
    $prev = if ($game) { $game.tex_pack } else { '' }
    if ($game) {
        $game.tex_pack = if ($folder) { Get-RootRelative $folder } else { '' }
        Write-Game $game
    }
    if (-not (Sync-TexturePackSwitch $name $folder)) {
        # both stores stay on the old pack: app.json is restored, and the caller shows the failure
        if ($game) { $game.tex_pack = $prev; Write-Game $game }
        return $false
    }
    $true
}

function Test-HasTextureFiles([string]$folder, [int]$MaxVisited = 262144) {
    if (-not (Test-Path -LiteralPath $folder -PathType Container)) { return $false }
    $stack = New-Object 'Collections.Generic.Stack[string]'
    $stack.Push($folder)
    $visited = 0
    while ($stack.Count -gt 0) {
        $cur = $stack.Pop()
        $di = New-Object IO.DirectoryInfo($cur)
        if (($di.Attributes -band [IO.FileAttributes]::ReparsePoint) -ne 0) { continue }
        try {
            foreach ($f in $di.EnumerateFiles()) {
                if (++$visited -gt $MaxVisited) { return $false }
                if (($f.Attributes -band [IO.FileAttributes]::ReparsePoint) -ne 0) { continue }
                if (Test-TexturePackFileName $f.Name) { return $true }
            }
            foreach ($sub in $di.EnumerateDirectories()) {
                if (++$visited -gt $MaxVisited) { return $false }
                if (($sub.Attributes -band [IO.FileAttributes]::ReparsePoint) -eq 0) { $stack.Push($sub.FullName) }
            }
        } catch { }
    }
    $false
}

function Scan-TexturePack([string]$folder, [int]$MaxFiles = 65536, [int]$MaxVisited = 262144, [int]$MaxPathBytes = 16777216, [long]$MaxFileBytes = 67108864) {
    if (-not $folder -or -not (Test-Path -LiteralPath $folder -PathType Container)) {
        return @{ Ok = $false; Path = $folder; AutoSub = $false; MultiGame = $false; Count = 0; Duplicates = 0; Skipped = 0; Oversized = 0; Archives = 0; Truncated = $false; Error = 'That folder does not exist.' }
    }
    $clean = $folder.TrimEnd('\', '/')
    if ($clean -match '^[A-Za-z]:$') { $clean += '\' }
    $autoSub = $false
    if ((Split-Path -Leaf $clean) -ine 'replacements') {
        $subRep = Join-Path $clean 'replacements'
        if (Test-HasTextureFiles $subRep $MaxVisited) {
            $clean = $subRep
            $autoSub = $true
        }
    }
    $stack = New-Object 'Collections.Generic.Stack[object]'
    $stack.Push(@{ Path = $clean; InRep = ((Split-Path -Leaf $clean) -ieq 'replacements') })
    $visited = 0
    $seenPaths = New-Object 'Collections.Generic.Dictionary[string, string]' ([StringComparer]::Ordinal)
    $seenSizes = New-Object 'Collections.Generic.Dictionary[string, long]' ([StringComparer]::Ordinal)
    [long]$pathBytes = 0
    $duplicates = 0
    $otherImg = 0
    $oversized = 0
    $symlinks = 0
    $archives = 0
    $repDirs = 0
    $tooManyFiles = $false
    $tooManyEntries = $false
    $tooManyPathBytes = $false
    $scanError = ''
    while ($stack.Count -gt 0) {
        $item = $stack.Pop()
        $cur = $item.Path
        $curInRep = $item.InRep
        $di = New-Object IO.DirectoryInfo($cur)
        try {
            foreach ($f in $di.EnumerateFiles()) {
                if (++$visited -gt $MaxVisited) { $tooManyEntries = $true; break }
                if (($f.Attributes -band [IO.FileAttributes]::ReparsePoint) -ne 0) { $symlinks++; continue }
                $ext = $f.Extension.ToLowerInvariant()
                if ($ext -eq '.dds' -or $ext -eq '.png') {
                    $key = Get-TexturePackFileKey $f.Name
                    if ($key) {
                        $fullPath = $f.FullName
                        $newBytes = [Text.Encoding]::UTF8.GetByteCount($fullPath)
                        if ($seenPaths.ContainsKey($key)) {
                            $duplicates++
                            $prevPath = $seenPaths[$key]
                            $prevExt = [IO.Path]::GetExtension($prevPath).ToLowerInvariant()
                            $replace = ($prevExt -eq '.png' -and $ext -eq '.dds') -or
                                       ($prevExt -eq $ext -and [string]::CompareOrdinal($fullPath, $prevPath) -lt 0)
                            if ($replace) {
                                $nextBytes = $pathBytes - [Text.Encoding]::UTF8.GetByteCount($prevPath) + $newBytes
                                if ($nextBytes -gt $MaxPathBytes) { $tooManyPathBytes = $true; break }
                                $seenPaths[$key] = $fullPath
                                $seenSizes[$key] = $f.Length
                                $pathBytes = $nextBytes
                            }
                        } else {
                            if ($seenPaths.Count -ge $MaxFiles) { $tooManyFiles = $true; break }
                            if (($pathBytes + $newBytes) -gt $MaxPathBytes) { $tooManyPathBytes = $true; break }
                            $seenPaths[$key] = $fullPath
                            $seenSizes[$key] = $f.Length
                            $pathBytes += $newBytes
                        }
                    } else {
                        $otherImg++
                    }
                } elseif ($ext -eq '.zip' -or $ext -eq '.7z' -or $ext -eq '.rar') {
                    $archives++
                }
            }
            if ($tooManyEntries -or $tooManyFiles -or $tooManyPathBytes) { break }
            foreach ($sub in $di.EnumerateDirectories()) {
                if (++$visited -gt $MaxVisited) { $tooManyEntries = $true; break }
                if (($sub.Attributes -band [IO.FileAttributes]::ReparsePoint) -ne 0) { $symlinks++; continue }
                $childInRep = $curInRep
                if (-not $curInRep -and $sub.Name -ieq 'replacements' -and (Test-HasTextureFiles $sub.FullName $MaxVisited)) {
                    $repDirs++
                    $childInRep = $true
                    if ($repDirs -gt 1) { break }
                }
                $stack.Push(@{ Path = $sub.FullName; InRep = $childInRep })
            }
            if ($tooManyEntries -or $tooManyFiles -or $tooManyPathBytes -or $repDirs -gt 1 -or $scanError) { break }
        } catch [UnauthorizedAccessException] {
            if ($cur -ieq $clean) { $scanError = $_.Exception.Message; break }
            $symlinks++
        } catch {
            $scanError = $_.Exception.Message
            break
        }
    }
    # Apply the per-file size cap to each duplicate winner, matching runtime (pcsx2tex.cpp resolves duplicates at load; gpu.cpp skips winners over 64 MiB at decode).
    foreach ($sz in $seenSizes.Values) {
        if ($sz -gt $MaxFileBytes) { $oversized++ }
    }
    [long]$usableBytes = 0
    foreach ($sz in $seenSizes.Values) {
        if ($sz -le $MaxFileBytes) { $usableBytes += $sz }
    }
    $valid = $seenPaths.Count - $oversized
    $multiGame = ($repDirs -gt 1)
    $truncated = $tooManyEntries -or $tooManyFiles -or $tooManyPathBytes
    $err = ''
    if ($scanError) {
        $err = "Could not finish reading this folder ($scanError). Check that the folder is readable and try again."
    } elseif ($multiGame) {
        $err = "Found multiple replacements subfolders here. Choose one game's replacements folder (for example SCUS-97142\replacements)."
    } elseif ($tooManyEntries) {
        $err = "This folder has more than $MaxVisited entries. The runtime ignores packs above $MaxVisited entries; choose a single game's replacements folder."
    } elseif ($tooManyFiles) {
        $err = "Found more than $MaxFiles replacement textures. The runtime ignores packs above $MaxFiles replacements; choose a single game's replacements folder."
    } elseif ($tooManyPathBytes) {
        $err = "Pack path storage exceeds $MaxPathBytes bytes. The runtime ignores packs above $MaxPathBytes path bytes; move the pack to a shorter path or choose a single game's replacements folder."
    } elseif ($valid -eq 0) {
        if ($oversized -gt 0) {
            $limitText = Format-Size $MaxFileBytes
            $err = "Found $oversized texture pack file(s), but each exceeds the runtime $limitText per-file limit."
        } elseif ($otherImg -gt 0) {
            $err = "Found $otherImg image file(s), but none use PCSX2 texture pack names (<hash>-<bits>.dds or .png)."
        } elseif ($archives -gt 0) {
            $err = 'Found an archive file here, but no unpacked .dds or .png textures. Extract the pack first, then choose its replacements folder.'
        } else {
            $err = 'No .dds or .png texture pack files were found in this folder.'
        }
    }
    @{ Ok = ($valid -gt 0 -and -not $truncated -and -not $multiGame -and -not $scanError); Path = $clean; AutoSub = $autoSub; MultiGame = $multiGame; Count = $valid; Duplicates = $duplicates; Skipped = ($otherImg + $symlinks + $oversized); Oversized = $oversized; Archives = $archives; Truncated = $truncated; Bytes = $usableBytes; Error = $err }
}

function Resolve-LaunchTexturePack([string]$name, [int]$MaxFiles = 65536, [int]$MaxVisited = 262144, [int]$MaxPathBytes = 16777216, [long]$MaxFileBytes = 67108864) {
    $swState = Read-TexturePackSwitchState $name
    if ($swState.State -eq 'error') {
        $why = if ($swState.Error) { $swState.Error } else { Get-TexturePackErrorText }
        $savedPack = ''
        $packState = 'known'
        try {
            $g = Read-Game $name -Strict
            if ($null -eq $g) { $packState = 'unknown' }
            elseif ($g.tex_pack) { $savedPack = $g.tex_pack }
        }
        catch {
            $packState = 'unknown'
            if (Get-Command Write-AppLog -ErrorAction SilentlyContinue) { Write-AppLog "app.json for '$name' cannot be read: $($_.Exception.Message)" }
        }
        if ($packState -eq 'unknown') {
            # the saved pack is unknown: the launcher cannot say there is none, so it stops here
            return @{ Status = 'error'; Path = ''; Error = "Cannot read switches.txt for '$name':`n$why`n`nThe saved HD texture pack cannot be read either, so the launcher does not know whether one is set."; NeedSync = $false }
        }
        if (-not $savedPack) {
            # no pack was ever saved: there is none to lose, the game runs as it is
            return @{ Status = 'none'; Path = ''; Error = ''; NeedSync = $false }
        }
        return @{ Status = 'error'; Path = ''; Error = "Cannot read switches.txt for '$name':`n$why`n`nThe saved HD texture pack ($savedPack) cannot be used for this launch."; NeedSync = $false }
    }
    $game = Read-Game $name
    $packDir = Get-GameTexturePack $name
    if (-not $packDir) {
        return @{ Status = 'none'; Path = ''; Error = ''; NeedSync = $false }
    }
    if (-not (Test-Path -LiteralPath $packDir -PathType Container)) {
        return @{ Status = 'missing'; Path = $packDir; Error = "The HD texture pack folder for '$name' was moved or deleted:`n$packDir"; NeedSync = $false }
    }
    $scan = Scan-TexturePack $packDir -MaxFiles $MaxFiles -MaxVisited $MaxVisited -MaxPathBytes $MaxPathBytes -MaxFileBytes $MaxFileBytes
    if (-not $scan.Ok) {
        return @{ Status = 'invalid'; Path = $packDir; Error = "The HD texture pack folder for '$name' is no longer usable:`n$packDir`n$($scan.Error)"; NeedSync = $false }
    }
    $needSync = ($swState.State -eq 'absent' -and $null -ne $game -and [bool]$game.tex_pack)
    @{ Status = 'ok'; Path = $scan.Path; Error = ''; NeedSync = $needSync }
}

function Get-TexPackSummary([string]$folder) {
    if (-not $folder) { return 'No pack chosen. You can also add or change one after building (no rebuild needed).' }
    $leaf = Split-Path -Leaf ($folder.TrimEnd('\', '/'))
    if (-not $leaf) { $leaf = $folder }
    "Chosen folder: $leaf (saved into switches.txt when built)."
}

function Format-Size([double]$bytes) {
    if ($bytes -ge 1GB) { return ('{0:0.0} GB' -f ($bytes / 1GB)) }
    if ($bytes -lt 1MB) { return ('{0:0} KB' -f [Math]::Max(1, $bytes / 1KB)) }
    '{0:0} MB' -f ($bytes / 1MB)
}

function Format-Time([double]$seconds) { '{0}:{1:00}' -f [int][Math]::Floor($seconds / 60), [int]($seconds % 60) }

function ConvertTo-PosixPath([string]$path) {
    $path = $path.Replace('\', '/')
    if ($path -match '^([A-Za-z]):/(.*)$') { return $Matches[1] + ':/' + $Matches[2] }   # bash.exe takes C:/dir/file
    $path
}

# One argument of a Windows command line, quoted using the rules of CommandLineToArgvW (a " becomes \", backslashes before
# a " or a closing quote are doubled so both bash.exe and ps2run.exe get the argument intact, including trailing backslashes on
# drive roots like C:\). Plain words stay bare. Section names of patch files have spaces, colons and now and then quotes,
# ampersands, brackets or an apostrophe; all of them survive this.
function ConvertTo-Arg([string]$text) {
    if ($text -ne '' -and $text -match '^[A-Za-z0-9_./:=+-]+$') { return $text }
    $quoted = New-Object Text.StringBuilder
    [void]$quoted.Append('"')
    $backslashes = 0
    foreach ($ch in $text.ToCharArray()) {
        if ($ch -eq '\') { $backslashes++ }
        elseif ($ch -eq '"') { [void]$quoted.Append('\' * ($backslashes * 2 + 1)).Append('"'); $backslashes = 0 }
        else { if ($backslashes) { [void]$quoted.Append('\' * $backslashes); $backslashes = 0 }; [void]$quoted.Append($ch) }
    }
    if ($backslashes) { [void]$quoted.Append('\' * ($backslashes * 2)) }
    [void]$quoted.Append('"')
    $quoted.ToString()
}

# A desktop shortcut with Unicode paths. WScript.Shell keeps paths in the ANSI code page, so for a folder with letters outside it
# (Chinese on a Western Windows) it cannot make a working shortcut (it throws, or leaves "?" in the target); IShellLinkW can.
# The icon is a file and an index (0 = the first icon of the file), not WScript's "file,0" text.
function New-Shortcut([string]$lnk, [string]$target, [string]$arguments, [string]$workDir, [string]$iconFile, [string]$description) {
    if (-not ('Ps2App.ShellLink' -as [type])) {
        Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
using System.Text;
namespace Ps2App {
    public static class ShellLink {
        [ComImport, Guid("00021401-0000-0000-C000-000000000046")] class CShellLink { }
        [ComImport, InterfaceType(ComInterfaceType.InterfaceIsIUnknown), Guid("000214F9-0000-0000-C000-000000000046")]
        interface IShellLinkW {
            void GetPath([Out, MarshalAs(UnmanagedType.LPWStr)] StringBuilder pszFile, int cch, IntPtr pfd, uint fFlags);
            void GetIDList(out IntPtr ppidl);
            void SetIDList(IntPtr pidl);
            void GetDescription([Out, MarshalAs(UnmanagedType.LPWStr)] StringBuilder pszName, int cch);
            void SetDescription([MarshalAs(UnmanagedType.LPWStr)] string pszName);
            void GetWorkingDirectory([Out, MarshalAs(UnmanagedType.LPWStr)] StringBuilder pszDir, int cch);
            void SetWorkingDirectory([MarshalAs(UnmanagedType.LPWStr)] string pszDir);
            void GetArguments([Out, MarshalAs(UnmanagedType.LPWStr)] StringBuilder pszArgs, int cch);
            void SetArguments([MarshalAs(UnmanagedType.LPWStr)] string pszArgs);
            void GetHotkey(out short pwHotkey);
            void SetHotkey(short wHotkey);
            void GetShowCmd(out int piShowCmd);
            void SetShowCmd(int iShowCmd);
            void GetIconLocation([Out, MarshalAs(UnmanagedType.LPWStr)] StringBuilder pszIconPath, int cch, out int piIcon);
            void SetIconLocation([MarshalAs(UnmanagedType.LPWStr)] string pszIconPath, int iIcon);
            void SetRelativePath([MarshalAs(UnmanagedType.LPWStr)] string pszPathRel, uint dwReserved);
            void Resolve(IntPtr hwnd, uint fFlags);
            void SetPath([MarshalAs(UnmanagedType.LPWStr)] string pszFile);
        }
        [ComImport, InterfaceType(ComInterfaceType.InterfaceIsIUnknown), Guid("0000010b-0000-0000-C000-000000000046")]
        interface IPersistFile {
            void GetClassID(out Guid pClassID);
            [PreserveSig] int IsDirty();
            void Load([MarshalAs(UnmanagedType.LPWStr)] string pszFileName, uint dwMode);
            void Save([MarshalAs(UnmanagedType.LPWStr)] string pszFileName, [MarshalAs(UnmanagedType.Bool)] bool fRemember);
            void SaveCompleted([MarshalAs(UnmanagedType.LPWStr)] string pszFileName);
            void GetCurFile([MarshalAs(UnmanagedType.LPWStr)] out string ppszFileName);
        }
        public static void Create(string lnk, string target, string arguments, string workDir, string iconFile, string description) {
            IShellLinkW link = (IShellLinkW)new CShellLink();
            link.SetPath(target);
            link.SetArguments(arguments);
            link.SetWorkingDirectory(workDir);
            link.SetIconLocation(iconFile, 0);
            link.SetDescription(description);
            ((IPersistFile)link).Save(lnk, true);
        }
    }
}
'@
    }
    [Ps2App.ShellLink]::Create($lnk, $target, $arguments, $workDir, $iconFile, $description)
}

function Get-InstallProblem {
    # Any letters work in the folder name: tar.exe (it reads its command line in the ANSI code page) is run inside the folder
    # with plain file names by scripts\portable.ps1 and scripts\fetch_*.sh, and the desktop shortcut is written with
    # IShellLinkW (Unicode, see New-Shortcut) instead of WScript.Shell.
    # The compiler's folders are deep and Windows stops at 260 characters.
    if ($Root.Length -gt 90) {
        return "The path of this folder is too long for the build tools (Windows stops at 260 characters):`n$Root`nPlease move the whole app folder to a short path such as C:\PS2Native, then start it again."
    }
    # The build runs in Git Bash and CMake/Ninja. An apostrophe, &, ( ), $, a backtick, a comma, a space and any
    # letters work in the folder name (tests/odd_path.py). These do not: a ; (it splits the PATH, and bash.exe cannot even start), a %
    # (cmd.exe expands it in every link command), and [ ] (CMake finds no compiler id when it is started from bash in such a folder).
    $bad = @(foreach ($ch in ';', '%', '[', ']') { if ($Root.Contains($ch)) { $ch } })
    if ($bad.Count -gt 0) {
        return "The name of this folder has a character the build tools cannot handle ($($bad -join ' ')):`n$Root`nPlease move the whole app folder to a folder whose path has none of them, such as C:\PS2Native, then start it again."
    }
    $null
}

# True when the file is a disc image: an .iso with 2048-byte sectors, or a CD dumped as .bin with 2352-byte sectors (a sync pattern
# starts every sector). Either way the volume descriptor, "CD001", lies in sector 16.
function Test-DiscBytes([string]$path) {
    $stream = [IO.File]::Open($path, 'Open', 'Read', 'ReadWrite')
    try {
        $head = New-Object byte[] 16
        $got = $stream.Read($head, 0, 16)
        $at = 0x8000
        if ($got -eq 16 -and $head[0] -eq 0 -and $head[11] -eq 0 -and @($head[1..10] | Where-Object { $_ -ne 255 }).Count -eq 0) {
            $at = 16 * 2352 + $(if ($head[15] -eq 1) { 16 } else { 24 })
        }
        $id = New-Object byte[] 6
        [void]$stream.Seek($at, 'Begin')
        $read = $stream.Read($id, 0, 6)
    } finally { $stream.Dispose() }
    return ($read -eq 6 -and $id[0] -eq 1 -and [Text.Encoding]::ASCII.GetString($id, 1, 5) -eq 'CD001')
}

# The .bin file a .cue sheet names (its first FILE line), next to the sheet; $null when there is none.
function Get-CueTarget([string]$cue) {
    foreach ($line in (Get-Content -LiteralPath $cue -TotalCount 40 -ErrorAction SilentlyContinue)) {
        if ($line -match '^\s*FILE\s+(?:"([^"]+)"|(\S+))') {
            $name = if ($Matches[1]) { $Matches[1] } else { $Matches[2] }
            $target = Join-Path (Split-Path -Parent $cue) $name
            if (Test-Path -LiteralPath $target -PathType Leaf) { return $target }
            return $null
        }
    }
    $null
}

# What a .chd file says about itself, read from its 124-byte header (nothing is unpacked here): @{ Error = <plain sentence> } or
# @{ Size = <bytes of the plain image it unpacks to> }. scripts\chd.py reads version 5 files with these compressions.
$ChdCodecs = @('zlib', 'lzma', 'huff', 'flac', 'zstd', 'cdzl', 'cdlz', 'cdfl', 'cdzs')
function Get-ChdInfo([string]$path) {
    $buf = New-Object byte[] 124
    try {
        $fs = [IO.File]::OpenRead($path)
        try { $n = $fs.Read($buf, 0, 124) } finally { $fs.Dispose() }
    } catch { return @{ Size = 0; Error = 'This file cannot be read.' } }
    if ($n -lt 124 -or [Text.Encoding]::ASCII.GetString($buf, 0, 8) -ne 'MComprHD') { return @{ Size = 0; Error = 'This does not look like a .chd disc image.' } }
    $version = ([int]$buf[12] -shl 24) + ([int]$buf[13] -shl 16) + ([int]$buf[14] -shl 8) + [int]$buf[15]
    if ($version -ne 5) { return @{ Size = 0; Error = "This .chd file is an old version ($version). Only version 5 files work: make a new one with a current chdman, or choose an .iso." } }
    for ($i = 104; $i -lt 124; $i++) { if ($buf[$i] -ne 0) { return @{ Size = 0; Error = 'This .chd file needs a second (parent) .chd file, which the app cannot use. Choose an .iso instead.' } } }
    for ($c = 0; $c -lt 4; $c++) {
        $tag = [Text.Encoding]::ASCII.GetString($buf, 16 + 4 * $c, 4)
        if ($tag -ne ([string][char]0 * 4) -and $ChdCodecs -notcontains $tag) { return @{ Size = 0; Error = "This .chd file uses a compression ($tag) that the app cannot read. Make a new one with chdman createdvd or createcd, or choose an .iso." } }
    }
    $size = [uint64]0
    for ($i = 32; $i -lt 40; $i++) { $size = $size * 256 + $buf[$i] }
    @{ Size = [int64]$size; Error = '' }
}

function Test-DiscImage([string]$path) {
    if (-not (Test-Path -LiteralPath $path -PathType Leaf)) { return 'That file does not exist.' }
    switch ([IO.Path]::GetExtension($path).ToLower()) {
        '.iso' {
            if (-not (Test-DiscBytes $path)) {
                return 'This does not look like a PS2 disc image. It has to be an .iso file with normal 2048-byte sectors, made from the DVD.'
            }
        }
        { $_ -in '.bin', '.img' } {
            if (-not (Test-DiscBytes $path)) { return 'This does not look like a PS2 disc image. It has to be a .bin (with its .cue file) or an .iso made from the disc.' }
        }
        '.cue' {
            $target = Get-CueTarget $path
            if (-not $target) { return 'This .cue file names a .bin file that is not in the same folder.' }
            if (-not (Test-DiscBytes $target)) { return 'The .bin file of this .cue does not look like a PS2 disc image.' }
        }
        '.zip' {
            Add-Type -AssemblyName System.IO.Compression.FileSystem
            try {
                $zip = [IO.Compression.ZipFile]::OpenRead($path)
                try { $hasIso = @($zip.Entries | Where-Object { $_.FullName -match '\.(iso|bin|img)$' }).Count -gt 0 } finally { $zip.Dispose() }
            } catch { return 'This .zip file cannot be opened.' }
            if (-not $hasIso) { return 'There is no .iso or .bin file inside this .zip.' }
        }
        '.7z' {
            if (-not (Test-Path -LiteralPath (Join-Path $env:ProgramFiles '7-Zip\7z.exe'))) {
                return 'A .7z file needs the free program 7-Zip (7-zip.org). Install it, or unpack the .iso yourself and choose that.'
            }
        }
        '.chd' {
            $info = Get-ChdInfo $path
            if ($info.Error) { return $info.Error }
        }
        default { return 'Please choose an .iso file (or a .bin with its .cue file), or a .zip, .7z or .chd file.' }
    }
    $null
}

# What is still to fetch. portable.ps1 is dot-sourced inside this function so that its settings and names do not leak.
function Get-ToolchainState {
    . (Join-Path $Root 'scripts\portable.ps1')
    $missing = @()
    $bytes = [int64]0
    foreach ($tool in $tools) {
        if (-not (Is-Installed $tool)) {
            $missing += [pscustomobject]@{ Name = $tool.Name; Title = $tool.Title; Size = [int64]$tool.Size }
            $bytes += [int64]$tool.Size
        }
    }
    [pscustomobject]@{ Missing = $missing; Bytes = $bytes; HasEnv = (Test-Path -LiteralPath (Join-Path $Dir 'env.ps1')) }
}

# The app's own Python (the one the build uses) is there and complete.
function Test-AppPython {
    . (Join-Path $Root 'scripts\portable.ps1')
    $python = $tools | Where-Object { $_.Name -eq 'python' } | Select-Object -First 1
    [bool](Is-Installed $python)
}

function Get-PinnedWgpuVersion {
    $fetch = Join-Path $Root 'scripts\fetch_wgpu.sh'
    if (Test-Path -LiteralPath $fetch -PathType Leaf) {
        try {
            foreach ($raw in [IO.File]::ReadAllLines($fetch, [Text.Encoding]::UTF8)) {
                if ($raw.Trim() -match '^pinned=([^\s#]+)') { return $Matches[1] }
            }
        } catch { }
    }
    ''
}

function Test-SetupNeeded {
    foreach ($file in 'build\tools\eerecomp.exe', 'build\tools\vurecomp.exe', 'third_party\wgpu-native\lib\libwgpu_native.a', 'third_party\sdl2\lib\libSDL2.dll.a') {
        if (-not (Test-Path -LiteralPath (Join-Path $Root $file))) { return $true }
    }
    foreach ($foreign in 'third_party\wgpu-native\lib\libwgpu_native.so', 'third_party\wgpu-native\lib\libwgpu_native.dylib') {
        if (Test-Path -LiteralPath (Join-Path $Root $foreign)) { return $true }
    }
    $pinned = Get-PinnedWgpuVersion
    if (-not $pinned) { return $true }
    $wgpuStamp = Join-Path $Root 'third_party\wgpu-native\.platform'
    if (-not (Test-Path -LiteralPath $wgpuStamp -PathType Leaf)) { return $true }
    try {
        $text = ([IO.File]::ReadAllText($wgpuStamp)).Trim()
        $pinnedOk = $text -match ('^windows-\S+\s+' + [regex]::Escape($pinned) + '$')
        $customOk = $text -match '^windows-\S+\s+\S+\s+custom$'
        if (-not $pinnedOk -and -not $customOk) { return $true }
    } catch { return $true }
    $false
}

# The command that starts a built game: the runner, its arguments and the folder to start it in.
function Get-PlayCommand([string]$name) {
    $game = Read-Game $name
    if (-not $game -or -not $game.built) { return $null }
    $exe = Join-Path $Root "build\native-$name\ps2run.exe"
    if (-not (Test-Path -LiteralPath $exe)) { return $null }
    $elf = Resolve-AppPath $game.elf
    $iso = Resolve-AppPath $game.iso
    $arguments = '"{0}" --disc "{1}" --window' -f $elf, $iso
    # A game built with PCSX2 patches is played the way port.sh's closing "Play it natively" line says: the patched program
    # (elf above is that one), the list of data patches the runner writes into memory, and the 16:9 picture when a ticked
    # section is made for a 16:9 screen.
    if ($game.widescreen) { $arguments += ' --widescreen' }
    if ($game.patches) { $arguments += ' --patches "{0}"' -f (Resolve-AppPath $game.patches) }
    $arguments += ' --memcard "{0}"' -f (Get-GameFile $name "$name.ps2")
    @{ Exe = $exe; Elf = $elf; Iso = $iso; Card = (Get-GameFile $name "$name.ps2"); Dir = (Join-Path $GamesDir $name); Arguments = $arguments }
}

# How many vector programs (VU1 microprograms) were recorded since the last build. ps2run writes every vector program it has to
# interpret into games\<name>\vu1, one .bin file each and only when that file is not there yet. A build compiles all the files of
# that folder into the game program (port.sh step 5 and 6), so a .bin file that is newer than build\native-<name>\ps2run.exe was
# recorded after the program was built and is not in it yet. The exe is the last thing a build makes, so a build that was
# cancelled or failed half way leaves the old exe and its files still count. Files the build had to leave to the interpreter are
# older than the exe too, so they are not counted again and again.
function Get-RecordedCount([string]$name) {
    $dir = Join-Path (Join-Path $GamesDir $name) 'vu1'
    if (-not (Test-Path -LiteralPath $dir -PathType Container)) { return 0 }
    $exe = Join-Path $Root "build\native-$name\ps2run.exe"
    $since = [DateTime]::MinValue
    if (Test-Path -LiteralPath $exe) { $since = [IO.File]::GetLastWriteTimeUtc($exe) }
    $count = 0
    foreach ($file in [IO.Directory]::EnumerateFiles($dir, '*.bin')) {
        if ([IO.File]::GetLastWriteTimeUtc($file) -gt $since) { $count++ }
    }
    $count
}

# A running game keeps its ps2run.exe open, and Windows then refuses to replace it: found by the path of the program, so another
# copy of the app (or a developer's build in another folder) is not mistaken for this game.
function Test-GameRunning([string]$exe) {
    foreach ($process in @(Get-Process -Name 'ps2run' -ErrorAction SilentlyContinue)) {
        try { if ($process.Path -ieq $exe) { return $true } } catch { }
    }
    $false
}

# ---------------------------------------------------------------------------------------------------------------------
# Updates. The only network use is two small lookups at the start (the newest version of the public repo) and, when a newer
# version is out, the download of its zip: by itself when the app opens and nothing else is going on (docs/auto-update.md), or
# when the player presses Update on the welcome card (a build or game was started first). Nothing is ever uploaded.
#
# How the versions are told apart: the newest one is the commit id GitHub names for the branch main of the public repo (a 40-digit
# hex text, asked with the "sha" media type). The installed one is tools\update\installed.txt, written by an update. A copy that
# came straight from the zip has no such file; it is compared file by file with the newest version instead (GitHub lists the
# git hash of every file; the app hashes its own files the same way, .md files and .github left out), and when they are equal the
# file is written. The zip of a commit carries the commit id as its zip comment, which is how a downloaded zip is checked.

$UpdateRepo = 'exoteric33/ps2-native-recomp'
$UpdateApi = "https://api.github.com/repos/$UpdateRepo"
$UpdateArchive = "https://github.com/$UpdateRepo/archive"
# For tests only (docs\app.md): a local test server instead of GitHub. Anything but a local address is ignored.
if ($env:PS2APP_UPDATE_TEST -match '^http://(127\.0\.0\.1|localhost):\d+$') { $UpdateApi = $env:PS2APP_UPDATE_TEST + '/api'; $UpdateArchive = $env:PS2APP_UPDATE_TEST + '/archive' }
$UpdateDir = Join-Path $Root 'tools\update'
# What an update never touches: everything the player made or downloaded, and a git clone's own folder.
# The look for a newer version gets 10 s to answer; comparing the app's own files (no network) gets 40 s in all.
$CheckLimitSec = 10
$CheckCompareLimitSec = 40
$UpdateKeep = @('games', 'tools', 'build', 'generated', 'isos', 'third_party', 'wt', 'logs', 'downloads', '.git')
# Subdirectories under tools\ that belong to the player's local install (downloaded compilers/python and the updater's own
# staging area). Any other entry shipped inside tools\ (such as tools\ps2_disc_toolkit) is repo-tracked and updated normally.
$UpdateToolsKeep = @('portable', 'update')

function Test-UpdateKept([string]$rel) {
    $norm = $rel.Replace('/', '\').ToLower()
    if ($UpdateKeep -contains $norm) { return $true }
    if ($norm -like 'tools\*') {
        $sub = $norm.Substring(6).Split('\')[0]
        if ($UpdateToolsKeep -contains $sub) { return $true }
    }
    $false
}

function Get-InstalledVersion {
    $file = Join-Path $UpdateDir 'installed.txt'
    try { if (Test-Path -LiteralPath $file) { $text = (Get-Content -LiteralPath $file -Raw).Trim(); if ($text -match '^[0-9a-f]{40}$') { return $text } } } catch { }
    ''
}

# A clone made with git is updated with git, and a developer can switch the lookup off.
function Test-UpdateAllowed {
    if ($env:PS2APP_NO_UPDATE_CHECK -eq '1') { return $false }
    if (Test-Path -LiteralPath (Join-Path $Root '.git')) { return $false }
    $true
}

# The games waiting to be built again after an update: tools\update\rebuild.txt, one game name per line.
function Get-PendingRebuild {
    $file = Join-Path $UpdateDir 'rebuild.txt'
    $names = @()
    try {
        if (Test-Path -LiteralPath $file) {
            foreach ($line in Get-Content -LiteralPath $file) {
                $n = $line.Trim()
                if ((Test-GameName $n) -and (Test-Path -LiteralPath (Join-Path $Root "build\native-$n\ps2run.exe"))) { $names += $n }
            }
        }
    } catch { }
    @($names)
}

function Set-PendingRebuild($names) {
    $file = Join-Path $UpdateDir 'rebuild.txt'
    try {
        if (@($names).Count -eq 0) { if (Test-Path -LiteralPath $file) { Remove-Item -LiteralPath $file -Force }; return }
        New-Item -ItemType Directory -Force -Path $UpdateDir | Out-Null
        Set-Content -LiteralPath $file -Value @($names) -Encoding UTF8
    } catch { Write-AppLog $_.Exception.ToString() }
}

# Every game that was built (not only the three on the welcome screen), in alphabetical order.
function Get-AllBuiltNames {
    $found = @()
    if (Test-Path -LiteralPath $GamesDir) {
        foreach ($dir in Get-ChildItem -LiteralPath $GamesDir -Directory) {
            $game = Read-Game $dir.Name
            if ($game -and $game.built -and (Test-Path -LiteralPath (Join-Path $Root "build\native-$($dir.Name)\ps2run.exe"))) { $found += $dir.Name }
        }
    }
    @($found | Sort-Object)
}

# The worker runs in its own runspace (a second thread), so the window never waits for the network. It talks to the window through
# the synchronized table $sh: Result is empty while it works. Mode 'check' says whether a newer version exists; mode 'download'
# fetches, checks and unpacks it into tools\update\new.
$UpdateWorker = @'
param($sh, $mode, $api, $archive, $root, $dir, $sha)
$ErrorActionPreference = 'Stop'
try {
    [Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12
    function Open-Get([string]$url, [string]$accept, [int]$timeout) {
        $req = [Net.HttpWebRequest]::Create($url)
        $req.UserAgent = 'ps2-native-recomp-app'
        $req.Accept = $accept
        $req.Timeout = $timeout
        $req.ReadWriteTimeout = $timeout
        $req.GetResponse()
    }
    function Get-Text([string]$url, [string]$accept) {
        $r = Open-Get $url $accept 10000
        try { (New-Object IO.StreamReader($r.GetResponseStream(), [Text.Encoding]::UTF8)).ReadToEnd() } finally { $r.Close() }
    }
    function Get-BlobSha([byte[]]$bytes) {
        $head = [Text.Encoding]::ASCII.GetBytes("blob $($bytes.Length)`0")
        $hash = [Security.Cryptography.SHA1]::Create()
        [void]$hash.TransformBlock($head, 0, $head.Length, $null, 0)
        [void]$hash.TransformFinalBlock($bytes, 0, $bytes.Length)
        ($hash.Hash | ForEach-Object { $_.ToString('x2') }) -join ''
    }
    function ConvertTo-Lf([byte[]]$bytes) {
        $out = New-Object IO.MemoryStream
        for ($i = 0; $i -lt $bytes.Length; $i++) {
            if ($bytes[$i] -eq 13 -and $i + 1 -lt $bytes.Length -and $bytes[$i + 1] -eq 10) { continue }
            $out.WriteByte($bytes[$i])
        }
        ,$out.ToArray()
    }
    function Compare-TreeToFiles($tree, [string]$root) {
        $same = $true
        $count = 0
        foreach ($entry in $tree.tree) {
            if ($entry.type -ne 'blob') { continue }
            $path = [string]$entry.path
            if ($path -like '*.md' -or $path -like '.github/*') { continue }
            $count++
            $file = Join-Path $root ($path.Replace('/', '\'))
            if (-not (Test-Path -LiteralPath $file -PathType Leaf)) { $same = $false; break }
            $bytes = [IO.File]::ReadAllBytes($file)
            if ((Get-BlobSha $bytes) -eq [string]$entry.sha) { continue }
            # GitHub's zip applies .gitattributes (eol=crlf for .ps1/.cmd/.bat), so such a file holds CRLF while git stores LF:
            # compare once more with CRLF turned into LF (git's own text normalisation), only for files that contain a CR.
            if ([Array]::IndexOf($bytes, [byte]13) -ge 0 -and (Get-BlobSha (ConvertTo-Lf $bytes)) -eq [string]$entry.sha) { continue }
            $same = $false; break
        }
        @{ Same = $same; Count = $count }
    }
    if ($mode -eq 'check') {
        $newest = (Get-Text "$api/commits/main" 'application/vnd.github.sha').Trim()
        if ($newest -notmatch '^[0-9a-f]{40}$') { throw 'unexpected answer' }
        $sh.Sha = $newest
        $installed = ''
        try { $installed = (Get-Content -LiteralPath (Join-Path $dir 'installed.txt') -Raw).Trim() } catch { }
        # Earlier versions of the updater skipped tools\ completely, leaving installs upgraded from v0.0.5 without
        # tools\ps2_disc_toolkit even when installed.txt matched main. Fall through to the tree check if it is missing.
        if ($installed -eq $newest -and (Test-Path -LiteralPath (Join-Path $root 'tools\ps2_disc_toolkit\cli.py') -PathType Leaf)) { $sh.Result = 'current'; return }
        # Not the version this app recorded (or none): are the files the same as the newest version's anyway?
        $tree = (Get-Text "$api/git/trees/${newest}?recursive=1" 'application/vnd.github+json') | ConvertFrom-Json
        $sh.Phase = 'compare'   # the network part is over; hashing the own files is not held to the short limit
        $cmp = Compare-TreeToFiles $tree $root
        $same = $cmp.Same
        $count = $cmp.Count
        if ($same -and $count -gt 20) {
            New-Item -ItemType Directory -Force -Path $dir | Out-Null
            Set-Content -LiteralPath (Join-Path $dir 'installed.txt') -Value $newest -Encoding ASCII
            $sh.Result = 'current'
        } else { $sh.Result = 'newer' }
        return
    }

    # mode 'download'
    New-Item -ItemType Directory -Force -Path $dir | Out-Null
    $part = Join-Path $dir 'download.zip.part'
    $zipFile = Join-Path $dir 'download.zip'
    foreach ($f in $part, $zipFile) { if (Test-Path -LiteralPath $f) { Remove-Item -LiteralPath $f -Force } }
    $sh.Phase = 'download'
    $resp = Open-Get "$archive/$sha.zip" 'application/zip' 15000
    $sh.Total = [double]$resp.ContentLength
    $in = $resp.GetResponseStream()
    $out = [IO.File]::Create($part)
    try {
        $buffer = New-Object byte[] 65536
        while ($true) {
            if ($sh.Cancel) { $sh.Result = 'cancelled'; return }
            $n = $in.Read($buffer, 0, $buffer.Length)
            if ($n -le 0) { break }
            $out.Write($buffer, 0, $n)
            $sh.Done = $sh.Done + $n
            if ($sh.Done -gt 150MB) { throw 'invalid: too big' }
        }
    } finally { $out.Dispose(); $in.Dispose(); $resp.Close() }
    if ($sh.Total -gt 0 -and $sh.Done -ne $sh.Total) { throw 'network: the download broke off' }
    Move-Item -LiteralPath $part -Destination $zipFile

    # Is it the zip of the version that was looked up, made by the public repo? The zip comment is the commit id.
    $sh.Phase = 'check'
    $bytes = [IO.File]::ReadAllBytes($zipFile)
    $comment = $null
    for ($i = $bytes.Length - 22; $i -ge [Math]::Max(0, $bytes.Length - 22 - 65535); $i--) {
        if ($bytes[$i] -eq 0x50 -and $bytes[$i + 1] -eq 0x4B -and $bytes[$i + 2] -eq 5 -and $bytes[$i + 3] -eq 6) {
            $len = $bytes[$i + 20] + 256 * $bytes[$i + 21]
            if ($i + 22 + $len -eq $bytes.Length) { $comment = [Text.Encoding]::ASCII.GetString($bytes, $i + 22, $len); break }
        }
    }
    if ($null -eq $comment) { throw 'network: the zip file is incomplete' }
    if ($comment.Trim() -ne $sha) { throw 'invalid: the zip does not name the expected version' }
    Add-Type -AssemblyName System.IO.Compression
    Add-Type -AssemblyName System.IO.Compression.FileSystem
    $new = Join-Path $dir 'new'
    if (Test-Path -LiteralPath $new) { Remove-Item -LiteralPath $new -Recurse -Force }
    New-Item -ItemType Directory -Force -Path $new | Out-Null
    $zip = [IO.Compression.ZipFile]::OpenRead($zipFile)
    try {
        $top = $null
        $seen = @{}
        foreach ($entry in $zip.Entries) {
            $name = $entry.FullName.Replace('\', '/')
            $parts = @($name.Split('/') | Where-Object { $_ -ne '' })
            if ($parts.Count -eq 0) { continue }
            if ($name.StartsWith('/') -or $name -match ':' -or ($parts -contains '..')) { throw 'invalid: unsafe path in the zip' }
            if ($null -eq $top) { $top = $parts[0] } elseif ($parts[0] -ne $top) { throw 'invalid: more than one top folder' }
            if ($parts.Count -eq 1) { if ($name.EndsWith('/')) { continue } else { throw 'invalid: file outside the top folder' } }
            $rel = ($parts[1..($parts.Count - 1)]) -join '\'
            $seen[$parts[1].ToLower()] = $true
            $target = Join-Path $new $rel
            if ($name.EndsWith('/')) { New-Item -ItemType Directory -Force -Path $target | Out-Null; continue }
            New-Item -ItemType Directory -Force -Path (Split-Path -Parent $target) | Out-Null
            [IO.Compression.ZipFileExtensions]::ExtractToFile($entry, $target, $true)
        }
    } finally { $zip.Dispose() }
    # File times decide what the build tools compile again: a file with the same content as today's keeps today's time (so the
    # translator tools and the games' programs are not compiled again for nothing), a changed or new file gets the time of now
    # (the zip's own times are the commit's, which can be older than the programs that were built since).
    $stamp = [DateTime]::UtcNow
    $sha1 = [Security.Cryptography.SHA1]::Create()
    foreach ($f in Get-ChildItem -LiteralPath $new -Recurse -File -Force) {
        $rel = $f.FullName.Substring($new.Length + 1)
        $mine = Join-Path $root $rel
        $when = $stamp
        if (Test-Path -LiteralPath $mine -PathType Leaf) {
            try {
                $info = Get-Item -LiteralPath $mine -Force
                if ($info.Length -eq $f.Length -and ([BitConverter]::ToString($sha1.ComputeHash([IO.File]::ReadAllBytes($mine))) -eq [BitConverter]::ToString($sha1.ComputeHash([IO.File]::ReadAllBytes($f.FullName))))) { $when = $info.LastWriteTimeUtc }
            } catch { }   # a file in use counts as changed
        }
        $f.LastWriteTimeUtc = $when
    }
    foreach ($must in 'app\app.ps1', 'app\ui.cs', 'app\report.ps1', 'app\report-send.ps1', 'Start.cmd', 'scripts\port.sh', 'scripts\setup.sh', 'CMakeLists.txt') {
        if (-not (Test-Path -LiteralPath (Join-Path $new $must))) { throw "invalid: $must is missing" }
    }
    $sh.Result = 'ready'
} catch {
    $text = $_.Exception.Message
    $sh.Error = $text
    $sh.Result = if ($text -like 'invalid:*') { 'invalid' } elseif ($text -like 'network:*' -or $sh.Phase -ne 'check') { 'failed' } else { 'unpack' }
    foreach ($f in Get-ChildItem -LiteralPath $dir -File -ErrorAction SilentlyContinue | Where-Object { $_.Name -like 'download*' }) { Remove-Item -LiteralPath $f.FullName -Force -ErrorAction SilentlyContinue }
} finally {
    if ($sh.Result -eq 'cancelled') {
        foreach ($f in Get-ChildItem -LiteralPath $dir -File -ErrorAction SilentlyContinue | Where-Object { $_.Name -like 'download*' }) { Remove-Item -LiteralPath $f.FullName -Force -ErrorAction SilentlyContinue }
    }
}
'@

function Start-UpdateWorker([string]$mode, [string]$sha) {
    $sh = [hashtable]::Synchronized(@{ Result = ''; Sha = $sha; Error = ''; Phase = ''; Done = [double]0; Total = [double]0; Cancel = $false })
    $runspace = [runspacefactory]::CreateRunspace()
    $runspace.ApartmentState = 'MTA'
    $runspace.Open()
    $ps = [powershell]::Create()
    $ps.Runspace = $runspace
    [void]$ps.AddScript($UpdateWorker).AddArgument($sh).AddArgument($mode).AddArgument($UpdateApi).AddArgument($UpdateArchive).AddArgument($Root).AddArgument($UpdateDir).AddArgument($sha)
    $handle = $ps.BeginInvoke()
    @{ Sh = $sh; Ps = $ps; Runspace = $runspace; Handle = $handle; Mode = $mode }
}

function Stop-UpdateWorker($job) {
    if ($null -eq $job) { return }
    try { $job.Sh.Cancel = $true } catch { }
    # Never wait for the network: the thread is a background thread and ends with the app.
    try { [void]$job.Ps.BeginStop($null, $null) } catch { }
}

# A rename on the same drive: it happens completely or not at all (Move-Item copies and deletes file by file when it cannot
# rename, and a failure half way leaves a folder in two places).
function Move-Entry([string]$from, [string]$to) {
    if (Test-Path -LiteralPath $from -PathType Container) { [IO.Directory]::Move($from, $to) } else { [IO.File]::Move($from, $to) }
}

# Puts the unpacked version (tools\update\new) in place of the app's own files. Everything the player made stays (UpdateKeep).
# A top-level folder or file of the new version replaces the old one as a whole, so a source file that is gone in the new version
# is gone here too; the old ones are moved to tools\update\old first (a rename, nothing is copied), and when anything goes wrong
# they are moved back, so a failed update leaves the app as it was.
function Install-Update([string]$sha) {
    $new = Join-Path $UpdateDir 'new'
    $old = Join-Path $UpdateDir 'old'
    if (-not (Test-Path -LiteralPath (Join-Path $new 'app\app.ps1'))) { throw 'The unpacked update is incomplete.' }
    if (Test-Path -LiteralPath $old) { Remove-Item -LiteralPath $old -Recurse -Force }
    New-Item -ItemType Directory -Force -Path $old | Out-Null
    $newNames = @(Get-ChildItem -LiteralPath $new -Force | ForEach-Object { $_.Name } | Where-Object { $UpdateKeep -notcontains $_.ToLower() })
    # tools\ is kept at the top level so tools\portable and tools\update stay untouched, while repo-tracked entries
    # inside tools\ (e.g. tools\ps2_disc_toolkit) are installed and replaced individually.
    $newTools = Join-Path $new 'tools'
    if (Test-Path -LiteralPath $newTools -PathType Container) {
        $newNames += @(Get-ChildItem -LiteralPath $newTools -Force | Where-Object { $UpdateToolsKeep -notcontains $_.Name.ToLower() } | ForEach-Object { "tools\$($_.Name)" })
    }
    $manifest = Join-Path $UpdateDir 'files.txt'
    $oldNames = @()
    try { if (Test-Path -LiteralPath $manifest) { $oldNames = @(Get-Content -LiteralPath $manifest | Where-Object { $_ }) } } catch { }
    $gone = @($oldNames | Where-Object { ($newNames -notcontains $_) -and (-not (Test-UpdateKept $_)) -and (Test-Path -LiteralPath (Join-Path $Root $_)) })
    if (@($newNames + $gone | Where-Object { $_ -like 'tools\*' }).Count -gt 0) {
        New-Item -ItemType Directory -Force -Path (Join-Path $Root 'tools'), (Join-Path $old 'tools') | Out-Null
    }
    $undo = New-Object 'Collections.Generic.List[object]'
    try {
        foreach ($name in $gone) {
            Move-Entry (Join-Path $Root $name) (Join-Path $old $name)
            $undo.Add(@{ Kind = 'old'; Name = $name })
        }
        foreach ($name in $newNames) {
            $target = Join-Path $Root $name
            if (Test-Path -LiteralPath $target) {
                Move-Entry $target (Join-Path $old $name)
                $undo.Add(@{ Kind = 'old'; Name = $name })
            }
            Move-Entry (Join-Path $new $name) $target
            $undo.Add(@{ Kind = 'new'; Name = $name })
        }
    } catch {
        $problem = $_
        for ($i = $undo.Count - 1; $i -ge 0; $i--) {
            $step = $undo[$i]
            try {
                if ($step.Kind -eq 'new') { Move-Entry (Join-Path $Root $step.Name) (Join-Path $new $step.Name) }
                else { Move-Entry (Join-Path $old $step.Name) (Join-Path $Root $step.Name) }
            } catch { Write-AppLog ("Update rollback: " + $_.Exception.Message) }
        }
        throw $problem
    }
    # Done: remember the version and the names, and what is left to build again.
    Set-Content -LiteralPath $manifest -Value $newNames -Encoding UTF8
    Set-Content -LiteralPath (Join-Path $UpdateDir 'installed.txt') -Value $sha -Encoding ASCII
    Set-PendingRebuild (Get-AllBuiltNames)
    foreach ($leftover in 'old', 'new') {
        try { if (Test-Path -LiteralPath (Join-Path $UpdateDir $leftover)) { Remove-Item -LiteralPath (Join-Path $UpdateDir $leftover) -Recurse -Force } } catch { }
    }
    try { Remove-Item -LiteralPath (Join-Path $UpdateDir 'download.zip') -Force } catch { }
}

# One window per app folder: two at once would build into the same folders.
$created = $false
$Mutex = New-Object Threading.Mutex($true, ('Local\Ps2NativeRecompApp_' + ($Root.ToLower() -replace '[^a-z0-9]', '_')), [ref]$created)
if (-not $created) {
    [void][Windows.Forms.MessageBox]::Show('PS2 Native Recomp is already open. Look for its window in the taskbar.', $AppTitle, 'OK', 'Information')
    exit 0
}

# ---------------------------------------------------------------------------------------------------------------------
# Child processes

$State = @{ Build = $null; Image = ''; Name = ''; Game = $null; Playing = $null; PlayStarted = [datetime]::MinValue; Seq = 0; Patch = $null; Newest = ''; UpdateJob = $null; Batch = $null; Restarting = $false; AutoUpdate = $false; CheckStarted = [datetime]::MinValue; PackOut = ''
           Report = $null; ReportSystem = $null; ReportFrom = ''; ReportFilling = $false; ReportJob = $null; ReportSent = @{}
           TexPack = ''; TexPackTouched = $false; TexPackGame = ''; TexPackFrom = ''; TexPackScan = $null; TexPackCandidateScan = $null; TexPackCurrentValid = $true }

# PCSX2 patches of the chosen game (optional). Status: idle (not asked yet), working, found, none (the collection has no file for
# this game) or error. Chosen holds the ticked section names; Items the tick boxes (Key = section name, S = what pnach.py says).
$WholeFile = '<the patch file as it is>'
function New-PatchState {
    @{ Status = 'idle'; Message = ''; Detail = ''; File = ''; Title = ''; Warning = ''; Local = $false; Items = @(); Always = $null; Chosen = (New-Object 'Collections.Generic.List[string]'); Run = $null; Remembered = $false }
}
$State.Patch = New-PatchState
function New-TrophiesState {
    @{ Lua = ''; Trp = ''; Meta = ''; Ra = ''; TrpVersion = ''; Status = 'idle'; Summary = ''; Detail = ''; Error = ''; Run = $null
       RaGameId = ''; RaTitle = ''; RaCount = 0; RaPoints = 0; RaRetroPoints = 0; RaStatus = 'idle'; RaError = ''; RaLoading = $false; RaRun = $null; RaMode = ''; RaToken = ''; RaCachedToken = '' }
}
$State.Trophies = New-TrophiesState

# Starts a program with its output captured. When $buildEnvironment is set the child sees only the portable tools
# (tools\portable\env.ps1 does that to this process for the moment of the start; the app's own environment is put back).
function Start-Child([string]$exe, [string]$arguments, [bool]$buildEnvironment) {
    $saved = $null
    if ($buildEnvironment) {
        $saved = [Environment]::GetEnvironmentVariables('Process')
        & { . (Join-Path $ToolsDir 'env.ps1') -Quiet -Keep 'PS2_JOBS', 'PS2_SCALE' }
    }
    try {
        $psi = New-Object Diagnostics.ProcessStartInfo
        $psi.FileName = $exe
        $psi.Arguments = $arguments
        $psi.WorkingDirectory = $Root
        $psi.UseShellExecute = $false
        $psi.CreateNoWindow = $true
        $psi.RedirectStandardOutput = $true
        $psi.RedirectStandardError = $true
        $psi.StandardOutputEncoding = [Text.Encoding]::UTF8
        $psi.StandardErrorEncoding = [Text.Encoding]::UTF8
        $process = New-Object Diagnostics.Process
        $process.StartInfo = $psi
        $State.Seq++
        $id = "ps2app$($State.Seq)"
        [void](Register-ObjectEvent -InputObject $process -EventName OutputDataReceived -SourceIdentifier "$id.out")
        [void](Register-ObjectEvent -InputObject $process -EventName ErrorDataReceived -SourceIdentifier "$id.err")
        [void]$process.Start()
        $process.BeginOutputReadLine()
        $process.BeginErrorReadLine()
    }
    finally {
        if ($saved) {
            foreach ($name in @([Environment]::GetEnvironmentVariables('Process').Keys)) {
                if (-not $saved.Contains($name)) { [Environment]::SetEnvironmentVariable($name, $null, 'Process') }
            }
            foreach ($name in @($saved.Keys)) { [Environment]::SetEnvironmentVariable($name, [string]$saved[$name], 'Process') }
        }
    }
    @{ Process = $process; Id = $id }
}

# The lines the child printed since the last call, oldest first.
function Read-ChildOutput($child) {
    $lines = New-Object 'Collections.Generic.List[string]'
    $events = @(Get-Event -ErrorAction SilentlyContinue | Where-Object { $_.SourceIdentifier -like "$($child.Id).*" } | Sort-Object EventIdentifier)
    foreach ($e in $events) {
        $data = $e.SourceEventArgs.Data
        Remove-Event -EventIdentifier $e.EventIdentifier -ErrorAction SilentlyContinue
        if ($null -ne $data) { $lines.Add($data) }
    }
    ,$lines
}

function Stop-Child($child) {
    if ($null -eq $child) { return }
    try {
        if (-not $child.Process.HasExited) { & taskkill.exe /PID $child.Process.Id /T /F 2>&1 | Out-Null }
    } catch { }
    foreach ($sub in @(Get-EventSubscriber -ErrorAction SilentlyContinue | Where-Object { $_.SourceIdentifier -like "$($child.Id).*" })) {
        Unregister-Event -SubscriptionId $sub.SubscriptionId -ErrorAction SilentlyContinue
    }
    foreach ($e in @(Get-Event -ErrorAction SilentlyContinue | Where-Object { $_.SourceIdentifier -like "$($child.Id).*" })) {
        Remove-Event -EventIdentifier $e.EventIdentifier -ErrorAction SilentlyContinue
    }
}

# The newest "[n/m] ..." line ninja wrote to a log file it is writing right now: how far a compile is.
function Get-NinjaProgress([string]$file) {
    try {
        $info = Get-Item -LiteralPath $file -ErrorAction Stop
        if (([DateTime]::Now - $info.LastWriteTime).TotalSeconds -gt 4) { return $null }
        $stream = [IO.File]::Open($file, 'Open', 'Read', 'ReadWrite')
        try {
            $from = [Math]::Max(0, $stream.Length - 4096)
            [void]$stream.Seek($from, 'Begin')
            $bytes = New-Object byte[] ($stream.Length - $from)
            [void]$stream.Read($bytes, 0, $bytes.Length)
        } finally { $stream.Dispose() }
        $text = [Text.Encoding]::ASCII.GetString($bytes)
        $found = [regex]::Matches($text, '\[(\d+)/(\d+)\]')
        if ($found.Count -eq 0) { return $null }
        $last = $found[$found.Count - 1]
        @{ N = [int]$last.Groups[1].Value; M = [int]$last.Groups[2].Value }
    } catch { $null }
}

# ---------------------------------------------------------------------------------------------------------------------
# The window

# Layout is written for 96 dpi (800 x 600) and multiplied by $L. The process is DPI aware, so the fonts (sized in points)
# already grow with the screen scale; $FontMult only corrects them when $L differs from it. $L is the screen scale, but
# smaller when the window would not fit the screen (for example 125 % on a 1366 x 768 laptop).
# PS2APP_TEST_DPI=144 pretends to be a 150 % screen, to check the layout on a PC that has 100 %.
$Dpi = 96.0
try { $gfx = [Drawing.Graphics]::FromHwnd([IntPtr]::Zero); $Dpi = [double]$gfx.DpiX; $gfx.Dispose() } catch { }
$Real = $Dpi / 96
$L = $Real
if ($env:PS2APP_TEST_DPI) { $L = [double]$env:PS2APP_TEST_DPI / 96; $Real = 1.0 }
$area = [Windows.Forms.Screen]::PrimaryScreen.WorkingArea
$L = [Math]::Max(0.75, [Math]::Min($L, [Math]::Min(($area.Height - 48 * $Real) / 600, ($area.Width - 16 * $Real) / 800)))
$FontMult = $L / $Real
function S([double]$value) { [int][Math]::Round($value * $L) }
function New-Point([double]$x, [double]$y) { New-Object Drawing.Point((S $x), (S $y)) }
function New-Size([double]$w, [double]$h) { New-Object Drawing.Size((S $w), (S $h)) }

# The colours, written down once (RGB). The drawn controls (app\ui.cs) get the same values through Ps2Ui.Pal below.
function New-Rgb([int]$r, [int]$g, [int]$b) { [Drawing.Color]::FromArgb($r, $g, $b) }
$C = @{
    Ink = New-Rgb 232 240 255      # calm light text
    Muted = New-Rgb 166 184 218    # secondary text (still 7:1 on the dark page)
    Accent = New-Rgb 92 200 255    # the one cool accent: soft cyan-blue
    Danger = New-Rgb 255 142 142
    Good = New-Rgb 125 227 176
    Warn = New-Rgb 255 210 122
    Field = New-Rgb 10 20 48       # inside of a text box
    Page = New-Rgb 6 12 32         # behind the gradient, never seen
    Slab = New-Rgb 11 21 50        # the scrolling list of extras and the build log
}

Add-Type -TypeDefinition (Get-Content -Raw -LiteralPath (Join-Path $PSScriptRoot 'ui.cs')) -ReferencedAssemblies System.Windows.Forms, System.Drawing
[Ps2Ui.Pal]::Scale = $L
foreach ($key in 'Ink', 'Muted', 'Accent', 'Danger', 'Good', 'Warn', 'Field') { [Ps2Ui.Pal]::$key = $C[$key] }

function New-Font([double]$points, [bool]$bold = $false, [string]$family = 'Segoe UI') {
    $style = if ($bold) { [Drawing.FontStyle]::Bold } else { [Drawing.FontStyle]::Regular }
    New-Object Drawing.Font($family, [single]($points * $FontMult), $style, [Drawing.GraphicsUnit]::Point)
}
$TitleFont = 'Segoe UI Light'

function Add-Label($parent, [string]$name, [string]$text, [int]$x, [int]$y, [int]$w, [int]$h, $font, $color, [string]$align = 'TopLeft') {
    $label = New-Object Windows.Forms.Label
    $label.Name = $name
    $label.Text = $text
    $label.AutoSize = $false
    $label.Location = New-Point $x $y
    $label.Size = New-Size $w $h
    $label.Font = $font
    $label.ForeColor = $color
    $label.BackColor = [Drawing.Color]::Transparent
    $label.TextAlign = $align
    $label.UseMnemonic = $false
    $parent.Controls.Add($label)
    $label
}

function New-Glass($parent, [string]$name, [int]$x, [int]$y, [int]$w, [int]$h, [int]$glyph = 0) {
    $glass = New-Object Ps2Ui.Glass
    $glass.Name = $name
    $glass.Location = New-Point $x $y
    $glass.Size = New-Size $w $h
    $glass.Glyph = $glyph
    $parent.Controls.Add($glass)
    $glass
}

function Add-Badge($parent, [string]$name, [string]$number, [int]$x, [int]$y) {
    $badge = New-Object Ps2Ui.Badge
    $badge.Name = $name
    $badge.Text = $number
    $badge.Font = New-Font 11.5 $true
    $badge.Location = New-Point $x $y
    $badge.Size = New-Size 30 30
    $parent.Controls.Add($badge)
    $badge
}

function Set-ButtonEnabled($button, [bool]$enabled) { $button.Enabled = $enabled }

function Add-Button($parent, [string]$name, [string]$text, [int]$x, [int]$y, [int]$w, [int]$h, [string]$kind, [double]$points) {
    $button = New-Object Ps2Ui.Btn
    $button.Name = $name
    $button.Text = $text
    $button.AccessibleName = $text
    $button.Tag = $kind
    $button.Kind = $(if ($kind -eq 'primary') { 1 } else { 0 })
    $button.Location = New-Point $x $y
    $button.Size = New-Size $w $h
    $button.Font = New-Font $points ($kind -eq 'primary')
    $button.Cursor = [Windows.Forms.Cursors]::Hand
    $parent.Controls.Add($button)
    $button
}

# The project's icon (the red crab, assets\icon.ico, all sizes from 16 to 256 px). When the file is missing or cannot be read (an
# app folder that got only part of an update), the old small icon (a disc on a blue tile) is drawn in code instead.
function New-AppIcon([string]$file = (Join-Path $Root 'assets\icon.ico')) {
    if (Test-Path -LiteralPath $file -PathType Leaf) {
        try { return New-Object Drawing.Icon($file) } catch { }
    }
    $bmp = New-Object Drawing.Bitmap 32, 32
    $g = [Drawing.Graphics]::FromImage($bmp)
    $g.SmoothingMode = 'AntiAlias'
    $tile = [Ps2Ui.Pal]::Round((New-Object Drawing.RectangleF(1, 1, 30, 30)), 7)
    $brush = New-Object Drawing.Drawing2D.LinearGradientBrush((New-Object Drawing.Rectangle(0, 0, 32, 33)), (New-Rgb 52 126 238), (New-Rgb 8 22 74), 90)
    $g.FillPath($brush, $tile)
    $ring = New-Object Drawing.Pen((New-Rgb 150 224 255), 2.4)
    $g.DrawEllipse($ring, 7, 7, 18, 18)
    $g.FillEllipse((New-Object Drawing.SolidBrush((New-Rgb 8 22 74))), 13, 13, 6, 6)
    $g.Dispose()
    [Drawing.Icon]::FromHandle($bmp.GetHicon())
}

$form = New-Object Windows.Forms.Form
$form.Text = $AppTitle
$form.AutoScaleMode = 'None'
$form.ClientSize = New-Size 800 600
$form.StartPosition = 'CenterScreen'
$form.FormBorderStyle = 'FixedSingle'
$form.MaximizeBox = $false
$form.BackColor = $C.Page
$form.Font = New-Font 11
try { $form.Icon = New-AppIcon } catch { Write-AppLog $_.Exception.ToString() }

$P = @{}   # the screens
foreach ($screen in 'welcome', 'choose', 'customize', 'patches', 'texpack', 'trophies_source', 'trophies', 'ra_login', 'build', 'done', 'update', 'pack', 'report') {
    $panel = New-Object Ps2Ui.Page
    $panel.Name = "screen-$screen"
    $panel.Dock = 'Fill'
    $panel.Visible = $false
    $form.Controls.Add($panel)
    $P[$screen] = $panel
}
$U = @{}   # the controls the code talks to

# --- welcome: what the app does in three cards, and the games built before (like saves on a memory card)
$w = $P['welcome']
[void](Add-Label $w 'title' $AppTitle 38 16 720 54 (New-Font 28 $false $TitleFont) $C.Ink)
[void](Add-Label $w 'subtitle' 'Turn your own PlayStation 2 game into a program for this PC.' 41 70 720 26 (New-Font 12) $C.Muted)
$steps = @(
    @('1', 'Choose your disc', 'An .iso file ripped from a PS2 disc you own (or a .bin with its .cue file, a .chd file, or a .zip or .7z with one inside).'),
    @('2', 'Press Build', "Free build tools are downloaded once (about $ToolsDownloadMb MB). Then the game becomes a PC program: 5 to 30 minutes."),
    @('3', 'Press Play', 'Start the game from here, or make a desktop shortcut and start it from there next time.')
)
$x = 40
$U.stepCards = @()
# One plain line about the quiet look for a newer version (see Set-UpdateLine); right-aligned in the row of the title, on top of it.
$U.updLine = Add-Label $w 'updLine' '' 380 44 380 22 (New-Font 10) $C.Muted 'TopRight'
$U.updLine.BringToFront()
foreach ($s in $steps) {
    $card = New-Glass $w "stepcard$($s[0])" $x 104 232 142
    $U.stepCards += $card
    [void](Add-Badge $card "step$($s[0])" $s[0] 14 14)
    [void](Add-Label $card "step$($s[0])-title" $s[1] 54 16 170 26 (New-Font 12 $true) $C.Ink)
    [void](Add-Label $card "step$($s[0])-text" $s[2] 16 54 204 84 (New-Font 10) $C.Muted)
    $x += 244
}
$U.gamesHeader = Add-Label $w 'gamesHeader' 'YOUR GAMES' 40 258 110 20 (New-Font 9.5 $true) $C.Accent
$U.gamesRule = New-Object Ps2Ui.Rule
$U.gamesRule.Location = New-Point 142 267
$U.gamesRule.Size = New-Size 618 4
$w.Controls.Add($U.gamesRule)
$U.gamesEmpty = Add-Label $w 'gamesEmpty' 'Nothing built yet. A game you build shows up here like a save on a memory card, with a Play button.' 40 288 720 48 (New-Font 11.5) $C.Muted
$U.installProblem = Add-Label $w 'installProblem' '' 40 288 720 150 (New-Font 11.5 $true) $C.Danger
$U.start = Add-Button $w 'Start' 'Add a game' 240 502 320 58 'primary' 17
$U.sendReport = Add-Button $w 'SendReport' 'Send a report' 40 510 180 46 'secondary' 11
$U.privacy = Add-Label $w 'privacy' 'Your games are never uploaded: everything stays in this app''s folder (about 2 GB of disk space is needed).' 40 568 720 22 (New-Font 9.5) $C.Muted 'TopCenter'
# The games built before: one row each (Play, Extras, and Make it faster while vector programs wait to be compiled). Every built
# game gets a row. Three rows fit; with more, the rows (gamesContent) move behind the clipping panel (again) when the mouse wheel
# turns over the list or the scroll bar at its right edge is used, and a row that gets keyboard focus scrolls into view.
$U.again = New-Object Ps2Ui.ScrollView
$U.again.Name = 'again'
$U.again.Location = New-Point 40 284
$U.again.Size = New-Size 720 212
$w.Controls.Add($U.again)
$U.gamesContent = New-Object Ps2Ui.Clear
$U.gamesContent.Name = 'gamesContent'
$U.gamesContent.Location = New-Point 0 0
$U.gamesContent.Size = New-Size 720 212
$U.again.Controls.Add($U.gamesContent)
$U.gamesBar = New-Object Ps2Ui.DarkScroll
$U.gamesBar.Name = 'gamesBar'
$U.gamesBar.AccessibleName = 'Your games, scroll bar'
$U.gamesBar.Location = New-Point 764 284
$U.gamesBar.Size = New-Size 16 212
$U.gamesBar.Visible = $false
$w.Controls.Add($U.gamesBar)
$U.gamesScroll = New-Object Ps2Ui.ListScroller($U.again, $U.gamesContent, $U.gamesBar)
$U.gamesScroll.Step = S 36
$U.fasterButtons = @{}
$U.patchMode = ''
# The notice in the place of the three cards: a newer version is out (Update), or the app was updated and the games should be built
# again (Build my games again). See Update-Banner.
$U.noteCard = New-Glass $w 'NoteCard' 40 104 720 142
$U.noteCard.Visible = $false
$U.noteTitle = Add-Label $U.noteCard 'noteTitle' '' 18 12 440 30 (New-Font 15 $true) $C.Accent
$U.noteText = Add-Label $U.noteCard 'noteText' '' 18 44 440 62 (New-Font 10.5) $C.Ink
$U.noteSmall = Add-Label $U.noteCard 'noteSmall' '' 18 108 440 30 (New-Font 9) $C.Muted
$U.noteButton = Add-Button $U.noteCard 'NoteButton' 'Update' 478 18 226 66 'primary' 18
$U.noteLater = Add-Button $U.noteCard 'NoteLater' 'Not now' 478 92 226 40 'secondary' 11
$U.noteMode = ''

# --- choose: the disc image and the name, extras, optional HD texture pack, then Build
$w = $P['choose']
[void](Add-Label $w 'title' 'Add a game' 38 12 720 46 (New-Font 28 $false $TitleFont) $C.Ink)
$U.chooseSub = Add-Label $w 'text' 'Pick your disc, choose extras if you like, then press Build.' 41 60 720 22 (New-Font 11.5) $C.Muted
$card = New-Glass $w 'DiscCard' 40 88 720 222
[void](Add-Badge $card 'badge1' '1' 16 12)
[void](Add-Label $card 'cardTitle1' 'Your disc image' 56 14 400 24 (New-Font 13 $true) $C.Ink)
$U.choose = Add-Button $card 'ChooseImage' 'Choose disc image...' 16 48 250 46 'primary' 13.5
$U.fileName = Add-Label $card 'fileName' 'No disc image chosen yet.' 284 46 420 24 (New-Font 12 $true) $C.Muted
$U.filePath = Add-Label $card 'filePath' 'An .iso from a PS2 disc you own (or .bin + .cue, or .chd), or a .zip or .7z file that holds one.' 284 72 420 24 (New-Font 9.5) $C.Muted
$U.filePath.AutoEllipsis = $true
$U.imageError = Add-Label $card 'imageError' '' 16 98 688 30 (New-Font 10.5 $true) $C.Danger
[void](Add-Label $card 'nameLabel' 'Name of the game' 16 130 300 20 (New-Font 11 $true) $C.Ink)
$U.nameField = New-Object Ps2Ui.Field
$U.nameField.Name = 'GameNameFrame'
$U.nameField.Location = New-Point 16 152
$U.nameField.Size = New-Size 300 40
$card.Controls.Add($U.nameField)
$U.name = New-Object Windows.Forms.TextBox
$U.name.Name = 'GameName'
$U.name.AccessibleName = 'Name of the game'
$U.name.BorderStyle = 'None'
$U.name.BackColor = $C.Field
$U.name.ForeColor = $C.Ink
$U.name.Location = New-Point 12 9
$U.name.Size = New-Size 276 22
$U.name.Font = New-Font 12.5
$U.name.MaxLength = 32
$U.nameField.Controls.Add($U.name)
$U.name.Add_Enter({ $U.nameField.Hot = $true; $U.nameField.Invalidate() })
$U.name.Add_Leave({ $U.nameField.Hot = $false; $U.nameField.Invalidate() })
$U.nameHint = Add-Label $card 'nameHint' "Letters, numbers, - and _ only. It names the game's folder and its memory card." 336 152 368 38 (New-Font 10) $C.Muted
$U.nameError = Add-Label $card 'nameError' '' 16 196 688 20 (New-Font 10 $true) $C.Danger
$card = New-Glass $w 'ExtrasCard' 40 310 720 56
[void](Add-Badge $card 'badge2' '2' 16 10)
[void](Add-Label $card 'cardTitle2' 'Extras (optional)' 56 8 420 22 (New-Font 11.5 $true) $C.Ink)
$U.patchSummary = Add-Label $card 'PatchSummary' '' 56 29 438 22 (New-Font 9.5) $C.Muted
$U.patchSummary.AutoEllipsis = $true
$U.patchButton = Add-Button $card 'Patches' 'Choose extras...' 506 8 198 40 'secondary' 11
$card = New-Glass $w 'TexPackCard' 40 372 720 56
[void](Add-Badge $card 'badge3' '3' 16 10)
[void](Add-Label $card 'cardTitle3' 'HD texture pack (optional)' 56 8 420 22 (New-Font 11.5 $true) $C.Ink)
$U.chooseTexSummary = Add-Label $card 'TexPackSummary' '' 56 29 438 22 (New-Font 9.5) $C.Muted
$U.chooseTexSummary.AutoEllipsis = $true
$U.chooseTexButton = Add-Button $card 'ChooseTexPack' 'Choose pack...' 506 8 198 40 'secondary' 11
$card = New-Glass $w 'TrophiesCard' 40 434 720 56
[void](Add-Badge $card 'badge4' '4' 16 10)
[void](Add-Label $card 'cardTitle4' 'Trophies (optional)' 56 8 420 22 (New-Font 11.5 $true) $C.Ink)
$U.chooseTrophiesSummary = Add-Label $card 'TrophiesSummary' 'None' 56 29 438 22 (New-Font 9.5) $C.Muted
$U.chooseTrophiesSummary.AutoEllipsis = $true
$U.chooseTrophiesButton = Add-Button $card 'ChooseTrophies' 'Choose trophies...' 506 8 198 40 'secondary' 11
$U.buildNote = Add-Label $w 'buildNote' 'The first build takes 5 to 30 minutes.' 300 492 460 18 (New-Font 10) $C.Muted 'TopRight'
$U.chooseBack = Add-Button $w 'Back' 'Back' 40 512 150 52 'secondary' 13
$U.build = Add-Button $w 'Build' 'Build' 440 508 320 60 'primary' 17

# --- extras (the patches): what they are, what was found for this game, what is switched on
$w = $P['patches']
[void](Add-Label $w 'title' 'Extras for this game' 38 16 720 54 (New-Font 28 $false $TitleFont) $C.Ink)
$U.patchGame = Add-Label $w 'patchGame' '' 41 70 720 26 (New-Font 12) $C.Muted
$U.patchCard = New-Glass $w 'ExtrasInfoCard' 40 104 720 176
$U.patchIntro = Add-Label $U.patchCard 'patchIntro' '' 16 12 688 200 (New-Font 10.5) $C.Ink
$U.lookup = Add-Button $U.patchCard 'LookForPatches' 'Look for extras for this game' 16 120 330 46 'primary' 13
$U.browsePatch = Add-Button $U.patchCard 'ChoosePatchFile' 'Choose .pnach file...' 358 120 220 46 'secondary' 13
$U.patchStatus = Add-Label $U.patchCard 'PatchStatus' '' 362 118 342 50 (New-Font 11.5 $true) $C.Ink 'MiddleLeft'
$U.patchDetail = Add-Label $U.patchCard 'PatchDetail' '' 16 38 520 30 (New-Font 10) $C.Muted
$U.patchList = New-Object Windows.Forms.Panel
$U.patchList.Name = 'PatchList'
$U.patchList.AccessibleName = 'Extras found'
$U.patchList.Location = New-Point 40 192
$U.patchList.Size = New-Size 720 304
$U.patchList.AutoScroll = $true
$U.patchList.BorderStyle = 'None'
$U.patchList.BackColor = $C.Slab
$U.patchList.Visible = $false
$w.Controls.Add($U.patchList)
$U.patchList.Add_MouseEnter({ $U.patchList.Focus() })
# Dark scroll bars (Windows 10 1809 and newer; older Windows keeps the light ones).
try {
    Add-Type -Namespace Ps2App -Name Theme -MemberDefinition '[System.Runtime.InteropServices.DllImport("uxtheme.dll", CharSet = System.Runtime.InteropServices.CharSet.Unicode)] public static extern int SetWindowTheme(System.IntPtr h, string app, string list);'
    foreach ($dark in @($U.patchList)) { [void][Ps2App.Theme]::SetWindowTheme($dark.Handle, 'DarkMode_Explorer', $null) }
} catch { }
$U.patchNote = Add-Label $w 'patchNote' '' 40 504 380 56 (New-Font 10.5) $C.Muted
$U.patchesDone = Add-Button $w 'PatchesDone' 'Skip extras' 440 504 320 60 'primary' 16

# --- texpack (optional): choose a PCSX2 texture replacement pack folder (no rebuild required)
$w = $P['texpack']
[void](Add-Label $w 'title' 'HD texture pack' 38 16 720 54 (New-Font 28 $false $TitleFont) $C.Ink)
$U.texGame = Add-Label $w 'texGame' '' 41 70 720 26 (New-Font 12) $C.Muted
$card = New-Glass $w 'TexFolderCard' 40 106 720 192
[void](Add-Label $card 'texFolderLabel' 'Replacement pack folder' 16 12 688 24 (New-Font 12 $true) $C.Ink)
$U.texChoose = Add-Button $card 'TexChoose' 'Choose folder...' 16 46 220 48 'primary' 13
$U.texClear = Add-Button $card 'TexClear' 'Clear' 248 46 120 48 'secondary' 12
$U.texOpen = Add-Button $card 'TexOpen' 'Open folder' 380 46 160 48 'secondary' 12
$U.texStatus = Add-Label $card 'texStatus' 'No texture pack chosen.' 16 104 688 26 (New-Font 11.5 $true) $C.Ink
$U.texPath = Add-Label $card 'texPath' '' 16 134 688 48 (New-Font 9.5) $C.Muted
$U.texPath.AutoEllipsis = $true
$help = New-Glass $w 'TexHelpCard' 40 310 720 176
[void](Add-Label $help 'texHelpTitle' 'Good to know' 16 12 688 24 (New-Font 11.5 $true) $C.Accent)
$texHelpText = "Extract .zip or .7z packs first, then pick the extracted folder (for example SCUS-97142\replacements). If you pick the parent folder, its replacements subfolder is chosen automatically.`r`n" +
               "Supports PCSX2 .dds (uncompressed, BC1/BC2/BC3/BC7) and .png packs at 1x, 2x, 4x, or 8x resolution.`r`n" +
               "Most packs are 4x the game's own textures: run the game at the matching internal resolution (F1 > Resolution 4x) to see the detail.`r`n" +
               "Applies right away with no rebuild, both from Play and from desktop shortcuts (saved as PS2_TEX_PACK in games\<name>\switches.txt).`r`n" +
               "Works on the default renderer (inactive if PS2_GPU_HW=1 is set in switches.txt)."
[void](Add-Label $help 'texHelpBody' $texHelpText 16 40 688 128 (New-Font 10) $C.Muted)
$U.texNote = Add-Label $w 'texNote' '' 40 504 380 56 (New-Font 10.5) $C.Muted
$U.texDone = Add-Button $w 'TexDone' 'Done' 440 504 320 60 'primary' 16

# --- customize: unified hub for Extras, Texture Replacements, and Achievements of an already-built game
$w = $P['customize']
$U.custTitle = Add-Label $w 'custTitle' 'Customize' 38 16 720 54 (New-Font 28 $false $TitleFont) $C.Ink
[void](Add-Label $w 'custHint' 'Choose what to change for this game. Texture replacements apply immediately.' 41 70 720 26 (New-Font 12) $C.Muted)
$card = New-Glass $w 'CustExtrasCard' 40 118 720 84
[void](Add-Label $card 'custExtrasTitle' 'Extras (widescreen, 60 fps, patches)' 20 14 460 26 (New-Font 13.5 $true) $C.Ink)
$U.custExtrasSum = Add-Label $card 'custExtrasSum' '' 20 44 460 24 (New-Font 10) $C.Muted
$U.custExtrasSum.AutoEllipsis = $true
$U.custExtrasBtn = Add-Button $card 'CustExtrasBtn' 'Choose extras...' 496 20 204 44 'secondary' 11.5
$card = New-Glass $w 'CustTexCard' 40 218 720 84
[void](Add-Label $card 'custTexTitle' 'Texture Replacements' 20 14 460 26 (New-Font 13.5 $true) $C.Ink)
$U.custTexSum = Add-Label $card 'custTexSum' '' 20 44 460 24 (New-Font 10) $C.Muted
$U.custTexSum.AutoEllipsis = $true
$U.custTexBtn = Add-Button $card 'CustTexBtn' 'Choose pack...' 496 20 204 44 'secondary' 11.5
$card = New-Glass $w 'CustAchvCard' 40 318 720 84
[void](Add-Label $card 'custAchvTitle' 'Achievements' 20 14 460 26 (New-Font 13.5 $true) $C.Ink)
$U.custAchvSum = Add-Label $card 'custAchvSum' '' 20 44 460 24 (New-Font 10) $C.Muted
$U.custAchvSum.AutoEllipsis = $true
$U.custAchvBtn = Add-Button $card 'CustAchvBtn' 'Choose achievements...' 496 20 204 44 'secondary' 11.5
$U.custNote = Add-Label $w 'custNote' '' 40 424 720 24 (New-Font 10.5) $C.Muted
$U.custBack = Add-Button $w 'CustBack' 'Back' 40 508 160 52 'secondary' 13
$U.custRebuild = Add-Button $w 'CustRebuild' 'Rebuild' 520 508 240 52 'primary' 15

# --- trophies_source (optional): pick between PS2 Classic Lua or RetroAchievements
$w = $P['trophies_source']
[void](Add-Label $w 'title' 'Trophies (optional)' 38 16 720 54 (New-Font 28 $false $TitleFont) $C.Ink)
[void](Add-Label $w 'trophiesSourceHint' 'Choose where to load achievement definitions and icons for this game.' 41 70 720 26 (New-Font 12) $C.Muted)
$card = New-Glass $w 'TrophiesSrcLuaCard' 40 116 720 156
[void](Add-Label $card 'tsLuaTitle' 'PS2 Classic Trophies (*_trophies.lua)' 20 18 680 28 (New-Font 15 $true) $C.Ink)
[void](Add-Label $card 'tsLuaDesc' 'Import a PS2 Classics *_trophies.lua script and optional trophy00.trp container (PS3 v1, PS3/PSVita v2, or PS4 v3) with trophy_meta.json.' 20 52 680 38 (New-Font 10.5) $C.Muted)
$U.tsLuaBtn = Add-Button $card 'TsLuaBtn' 'Choose PS2 Classic Trophies...' 20 98 310 42 'primary' 12
$card = New-Glass $w 'TrophiesSrcRaCard' 40 288 720 166
[void](Add-Label $card 'tsRaTitle' 'RetroAchievements (Local Offline)' 20 18 680 28 (New-Font 15 $true) $C.Ink)
[void](Add-Label $card 'tsRaDesc' 'Look up this disc on RetroAchievements using your Web API key and download badges locally. Progress is saved on this PC only and never uploaded.' 20 52 680 42 (New-Font 10.5) $C.Muted)
$U.tsRaBtn = Add-Button $card 'TsRaBtn' 'Use RetroAchievements...' 20 104 310 42 'primary' 12
$U.tsBack = Add-Button $w 'TsBack' 'Back' 40 492 160 48 'secondary' 13
$U.tsClear = Add-Button $w 'TsClear' 'Clear achievements' 216 492 220 48 'secondary' 13

# --- trophies (optional): select PS2 Classic *_trophies.lua, trophy00.trp, and trophy_meta.json
$w = $P['trophies']
[void](Add-Label $w 'title' 'PS2 Classic Trophies' 38 16 720 54 (New-Font 28 $false $TitleFont) $C.Ink)
$U.trophiesGame = Add-Label $w 'trophiesGame' '' 41 70 720 26 (New-Font 12) $C.Muted
$card = New-Glass $w 'TrophiesLuaCard' 40 106 720 176
[void](Add-Label $card 'trophiesLuaLabel' 'PS2 Classic Trophy Lua script (*_trophies.lua)' 16 12 688 24 (New-Font 12 $true) $C.Ink)
$U.trophiesLuaChoose = Add-Button $card 'TrophiesLuaChoose' 'Choose trophies.lua...' 16 44 250 44 'primary' 12
$U.trophiesLuaClear = Add-Button $card 'TrophiesLuaClear' 'Clear' 278 44 120 44 'secondary' 12
$U.trophiesStatus = Add-Label $card 'trophiesStatus' 'No trophy script chosen.' 16 98 688 26 (New-Font 11.5 $true) $C.Ink
$U.trophiesDetail = Add-Label $card 'trophiesDetail' '' 16 126 688 42 (New-Font 9.5) $C.Muted
$U.trophiesDetail.AutoEllipsis = $true
$card = New-Glass $w 'TrophiesAssetsCard' 40 294 720 192
[void](Add-Label $card 'trophiesAssetsLabel' 'Optional icons and metadata (auto-discovered when next to the Lua file)' 16 12 688 24 (New-Font 11.5 $true) $C.Ink)
$U.trophiesTrpChoose = Add-Button $card 'TrophiesTrpChoose' 'Choose trophy00.trp...' 16 46 250 44 'secondary' 12
$U.trophiesTrpClear = Add-Button $card 'TrophiesTrpClear' 'Clear' 278 46 100 44 'secondary' 12
$U.trophiesTrpPath = Add-Label $card 'trophiesTrpPath' 'None' 392 50 312 36 (New-Font 9.5) $C.Muted 'MiddleLeft'
$U.trophiesTrpPath.AutoEllipsis = $true
$U.trophiesMetaChoose = Add-Button $card 'TrophiesMetaChoose' 'Choose trophy_meta.json...' 16 106 250 44 'secondary' 12
$U.trophiesMetaClear = Add-Button $card 'TrophiesMetaClear' 'Clear' 278 106 100 44 'secondary' 12
$U.trophiesMetaPath = Add-Label $card 'trophiesMetaPath' 'None' 392 110 312 36 (New-Font 9.5) $C.Muted 'MiddleLeft'
$U.trophiesMetaPath.AutoEllipsis = $true
$U.trophiesNote = Add-Label $w 'trophiesNote' '' 40 504 380 56 (New-Font 10.5) $C.Muted
$U.trophiesDone = Add-Button $w 'TrophiesDone' 'Done' 440 504 320 60 'primary' 16

# --- ra_login: RetroAchievements local offline lookup and download
$w = $P['ra_login']
[void](Add-Label $w 'title' 'RetroAchievements (Local Offline)' 38 16 720 50 (New-Font 24 $false $TitleFont) $C.Ink)
$U.raWarn = Add-Label $w 'raWarn' 'NOTE: This will NOT update progress on RetroAchievements - this is only to collect achievement data. All progress is local.' 40 68 720 38 (New-Font 10 $true) $C.Warn
$card = New-Glass $w 'RaLoginCard' 40 112 720 202
[void](Add-Label $card 'raUserLabel' 'Username' 18 14 200 22 (New-Font 11 $true) $C.Ink)
$U.raUser = New-Object Windows.Forms.TextBox
$U.raUser.Location = New-Point 18 38
$U.raUser.Size = New-Size 320 28
$U.raUser.Font = New-Font 11
$card.Controls.Add($U.raUser)
[void](Add-Label $card 'raKeyLabel' 'Password (or cached token)' 360 14 280 22 (New-Font 11 $true) $C.Ink)
$U.raKey = New-Object Windows.Forms.TextBox
$U.raKey.Location = New-Point 360 38
$U.raKey.Size = New-Size 340 28
$U.raKey.Font = New-Font 11
$U.raKey.UseSystemPasswordChar = $true
$card.Controls.Add($U.raKey)
$U.raApiLink = New-Object Windows.Forms.LinkLabel
$U.raApiLink.Text = 'Password is only used once to get a Connect token (never saved). https://retroachievements.org'
$U.raApiLink.Location = New-Point 18 74
$U.raApiLink.Size = New-Size 682 22
$U.raApiLink.Font = New-Font 9.5
$U.raApiLink.LinkColor = $C.Accent
$U.raApiLink.ActiveLinkColor = $C.Ink
$U.raApiLink.VisitedLinkColor = $C.Accent
$card.Controls.Add($U.raApiLink)
$U.raLookup = Add-Button $card 'RaLookup' 'Submit' 18 108 180 42 'primary' 12
$U.raStatus = Add-Label $card 'raStatus' 'Enter your RetroAchievements username and password to look up this game.' 214 108 486 44 (New-Font 10) $C.Muted 'MiddleLeft'
$U.raConfirmCard = New-Glass $w 'RaConfirmCard' 40 326 720 156
$U.raConfirmCard.Visible = $false
[void](Add-Label $U.raConfirmCard 'raMatchHeader' 'Matched RetroAchievements Set' 18 12 684 22 (New-Font 11 $true) $C.Muted)
$U.raMatchTitle = Add-Label $U.raConfirmCard 'raMatchTitle' '' 18 36 684 28 (New-Font 14 $true) $C.Ink
$U.raMatchMeta = Add-Label $U.raConfirmCard 'raMatchMeta' '' 18 68 684 24 (New-Font 10.5) $C.Muted
$U.raConfirm = Add-Button $U.raConfirmCard 'RaConfirm' 'Confirm & Download' 18 102 250 40 'primary' 12
$U.raBack = Add-Button $w 'RaBack' 'Back' 40 500 160 48 'secondary' 13
$U.raClear = Add-Button $w 'RaClear' 'Clear' 214 500 120 48 'secondary' 13

# --- build
$w = $P['build']
$U.buildTitle = Add-Label $w 'buildTitle' 'Building' 38 16 720 54 (New-Font 26 $false $TitleFont) $C.Ink
$U.buildCard = New-Glass $w 'BuildCard' 40 84 720 206
$U.status = Add-Label $U.buildCard 'status' '' 18 14 684 58 (New-Font 15 $true) $C.Ink
$U.detail = Add-Label $U.buildCard 'detail' '' 18 74 684 44 (New-Font 11) $C.Muted
$U.bar = New-Object Ps2Ui.Bar
$U.bar.Name = 'Progress'
$U.bar.AccessibleName = 'Progress'
$U.bar.AccessibleRole = 'ProgressBar'
$U.bar.Location = New-Point 18 128
$U.bar.Size = New-Size 684 22
$U.bar.Minimum = 0
$U.bar.Maximum = 1000
$U.buildCard.Controls.Add($U.bar)
$U.elapsed = Add-Label $U.buildCard 'elapsed' '' 18 158 480 22 (New-Font 10.5) $C.Muted
$U.percent = Add-Label $U.buildCard 'percent' '' 542 156 160 24 (New-Font 11 $true) $C.Ink 'TopRight'
$U.buildExtras = Add-Label $U.buildCard 'buildExtras' '' 18 180 684 20 (New-Font 10) $C.Muted
$U.tip = Add-Label $w 'tip' 'This can take a while. You can leave this window open and use your PC for other things. Please do not shut the PC down.' 42 306 716 50 (New-Font 11) $C.Muted
$U.log = New-Object Windows.Forms.TextBox
$U.log.Name = 'Log'
$U.log.AccessibleName = 'Build log'
$U.log.Multiline = $true
$U.log.ReadOnly = $true
$U.log.ScrollBars = 'Vertical'
$U.log.WordWrap = $true
$U.log.MaxLength = 4000000
$U.log.BorderStyle = 'FixedSingle'
$U.log.BackColor = $C.Field
$U.log.ForeColor = $C.Ink
$U.log.Font = New-Font 9 $false 'Consolas'
$U.log.Location = New-Point 40 302
$U.log.Size = New-Size 720 194
$U.log.Visible = $false
$w.Controls.Add($U.log)
try { [void][Ps2App.Theme]::SetWindowTheme($U.log.Handle, 'DarkMode_Explorer', $null) } catch { }
$U.details = Add-Button $w 'ShowDetails' 'Show details' 40 508 200 52 'secondary' 13
$U.cancel = Add-Button $w 'Cancel' 'Cancel' 600 508 160 52 'secondary' 13
$U.retry = Add-Button $w 'TryAgain' 'Try again' 400 502 180 58 'primary' 14
$U.buildBack = Add-Button $w 'BackToChoose' 'Back' 600 508 160 52 'secondary' 13
$U.buildReport = Add-Button $w 'BuildReport' 'Send a report' 252 508 136 52 'secondary' 11

# --- done: the game like a save on a memory card, then Play
$w = $P['done']
[void](Add-Label $w 'title' 'Your game is ready' 40 14 720 28 (New-Font 13 $true) $C.Accent)
$U.doneCard = New-Glass $w 'GameCard' 40 48 720 178 1
$U.doneName = Add-Label $U.doneCard 'doneName' '' 76 10 628 40 (New-Font 22 $true) $C.Ink
$U.doneText = Add-Label $U.doneCard 'doneText' '' 76 52 628 40 (New-Font 11) $C.Muted
$U.doneChipsLabel = Add-Label $U.doneCard 'doneExtrasLabel' 'Extras:' 76 98 60 26 (New-Font 10.5 $true) $C.Muted 'MiddleLeft'
$U.doneHint = Add-Label $U.doneCard 'doneHint' '' 76 130 628 42 (New-Font 10) $C.Muted
$U.play = Add-Button $w 'Play' 'Play' 220 236 360 66 'primary' 22
$U.shortcut = Add-Button $w 'MakeShortcut' 'Make desktop shortcut' 130 308 260 46 'secondary' 13
$U.onefile = Add-Button $w 'MakeOneFile' 'Make portable...' 410 308 260 46 'secondary' 13
$U.doneResult = Add-Label $w 'doneResult' '' 40 358 720 22 (New-Font 11) $C.Muted 'TopCenter'
# Make it faster: shown only when vector programs were recorded since the last build (see Get-RecordedCount).
$U.fasterBox = New-Glass $w 'FasterBox' 40 384 720 80
$U.fasterBox.Visible = $false
[void](Add-Label $U.fasterBox 'FasterText' 'Was the game slow in places you saw for the first time? Make it faster (takes a few minutes at most).' 16 6 470 46 (New-Font 11) $C.Ink)
$U.fasterCount = Add-Label $U.fasterBox 'FasterCount' '' 16 54 470 22 (New-Font 10) $C.Muted
$U.faster = Add-Button $U.fasterBox 'MakeFaster' 'Make it faster' 496 15 208 50 'secondary' 14
[void](Add-Label $w 'doneTip' 'Tip: in the game window, F1 opens the menu (saves, keys, picture) and F11 switches full screen on and off.' 40 470 720 22 (New-Font 10) $C.Muted 'TopCenter')
$U.another = Add-Button $w 'BuildAnother' 'Add another game' 40 512 186 48 'secondary' 11.5
$U.customize = Add-Button $w 'Customize' 'Customize...' 238 512 370 48 'secondary' 11.5
$U.myGames = Add-Button $w 'MyGames' 'My games' 620 512 140 48 'secondary' 12

# --- update: downloading the newest version, a failure, and the result of Build my games again
$w = $P['update']
$U.updTitle = Add-Label $w 'updTitle' 'Updating the app' 38 16 720 54 (New-Font 26 $false $TitleFont) $C.Ink
$U.updCard = New-Glass $w 'UpdateCard' 40 84 720 170
$U.updStatus = Add-Label $U.updCard 'updStatus' '' 18 14 684 58 (New-Font 15 $true) $C.Ink
$U.updDetail = Add-Label $U.updCard 'updDetail' '' 18 74 684 44 (New-Font 11) $C.Muted
$U.updBar = New-Object Ps2Ui.Bar
$U.updBar.Name = 'UpdateProgress'
$U.updBar.AccessibleName = 'Progress'
$U.updBar.AccessibleRole = 'ProgressBar'
$U.updBar.Location = New-Point 18 128
$U.updBar.Size = New-Size 684 22
$U.updBar.Minimum = 0
$U.updBar.Maximum = 1000
$U.updCard.Controls.Add($U.updBar)
$U.updList = Add-Label $w 'updList' '' 44 270 712 226 (New-Font 10.5) $C.Ink
$U.updCancel = Add-Button $w 'UpdateCancel' 'Cancel' 600 508 160 52 'secondary' 13
$U.updRetry = Add-Button $w 'UpdateTryAgain' 'Try again' 400 502 180 58 'primary' 14
$U.updBack = Add-Button $w 'UpdateBack' 'Back' 600 508 160 52 'secondary' 13
$U.updDone = Add-Button $w 'UpdateDone' 'Done' 440 502 320 60 'primary' 17

# --- pack: the portable game is made (Make portable)
$w = $P['pack']
$U.packTitle = Add-Label $w 'packTitle' 'Your portable game is ready' 38 16 720 54 (New-Font 26 $false $TitleFont) $C.Ink
$U.packCard = New-Glass $w 'PackCard' 40 84 720 330
$U.packStatus = Add-Label $U.packCard 'packStatus' '' 18 14 684 60 (New-Font 14 $true) $C.Ink
$U.packStatus.AutoEllipsis = $true
$U.packDetail = Add-Label $U.packCard 'packDetail' '' 18 84 684 236 (New-Font 11) $C.Muted
$U.packOpen = Add-Button $w 'OpenFolder' 'Open folder' 440 502 320 60 'primary' 17
$U.packBack = Add-Button $w 'PackBack' 'Back' 40 508 200 52 'secondary' 13

# Send a report: the game, an optional note, the report exactly as it is sent, one line on privacy, and Send. The
# report goes to the project's report inbox in the background (app\report-send.ps1); nothing opens a browser or a mail program.
$w = $P['report']
[void](Add-Label $w 'reportTitle' 'Send a report' 38 12 330 54 (New-Font 26 $false $TitleFont) $C.Ink)
[void](Add-Label $w 'reportGameLabel' 'Game:' 396 26 60 28 (New-Font 11.5 $true) $C.Ink 'MiddleRight')
$U.reportGame = New-Object Windows.Forms.ComboBox
$U.reportGame.Name = 'ReportGame'
$U.reportGame.AccessibleName = 'Game to report'
$U.reportGame.DropDownStyle = 'DropDownList'
$U.reportGame.FlatStyle = 'Flat'
$U.reportGame.BackColor = $C.Field
$U.reportGame.ForeColor = $C.Ink
$U.reportGame.Font = New-Font 11
$U.reportGame.Location = New-Point 460 26
$U.reportGame.Size = New-Size 300 28
$w.Controls.Add($U.reportGame)
# the note: optional; a grey hint sits in the empty box until the player clicks into it
[void](Add-Label $w 'reportNoteLabel' 'Your note (optional)' 40 76 400 24 (New-Font 11.5 $true) $C.Ink)
$U.reportNoteField = New-Object Ps2Ui.Field
$U.reportNoteField.Name = 'ReportNoteFrame'
$U.reportNoteField.Location = New-Point 40 100
$U.reportNoteField.Size = New-Size 720 84
$w.Controls.Add($U.reportNoteField)
$U.reportNote = New-Object Windows.Forms.TextBox
$U.reportNote.Name = 'ReportNote'
$U.reportNote.AccessibleName = 'Your note (optional): what went wrong, where in the game, and your GitHub name or e-mail if you want an answer'
$U.reportNote.Multiline = $true
$U.reportNote.AcceptsReturn = $true
$U.reportNote.WordWrap = $true
$U.reportNote.ScrollBars = 'None'
$U.reportNote.MaxLength = 4000   # the inbox keeps 4,000 characters of a note
$U.reportNote.BorderStyle = 'None'
$U.reportNote.BackColor = $C.Field
$U.reportNote.ForeColor = $C.Ink
$U.reportNote.Font = New-Font 11
$U.reportNote.Location = New-Point 12 9
$U.reportNote.Size = New-Size 696 66
$U.reportNoteField.Controls.Add($U.reportNote)
$U.reportHint = Add-Label $U.reportNote 'reportHint' 'What went wrong? Where in the game? Add your GitHub name or e-mail if you want an answer.' 0 0 696 26 (New-Font 11) $C.Muted
$U.reportHint.BackColor = $C.Field
$U.reportHint.Cursor = [Windows.Forms.Cursors]::IBeam
$U.reportHint.Add_Click({ $U.reportNote.Focus() })
$U.reportNote.Add_Enter({ $U.reportNoteField.Hot = $true; $U.reportNoteField.Invalidate(); $U.reportHint.Visible = $false })
$U.reportNote.Add_Leave({ $U.reportNoteField.Hot = $false; $U.reportNoteField.Invalidate(); $U.reportHint.Visible = -not $U.reportNote.Text })
[void](Add-Label $w 'reportBoxLabel' 'The report (this is what is sent):' 40 192 720 22 (New-Font 10.5) $C.Muted)
$U.reportBox = New-Object Windows.Forms.TextBox
$U.reportBox.Name = 'ReportText'
$U.reportBox.AccessibleName = 'The report, exactly as it will be sent'
$U.reportBox.Multiline = $true
$U.reportBox.ReadOnly = $true
$U.reportBox.ScrollBars = 'Vertical'
$U.reportBox.WordWrap = $true
$U.reportBox.MaxLength = 200000
$U.reportBox.BorderStyle = 'FixedSingle'
$U.reportBox.BackColor = $C.Field
$U.reportBox.ForeColor = $C.Ink
$U.reportBox.Font = New-Font 9 $false 'Consolas'
$U.reportBox.Location = New-Point 40 214
$U.reportBox.Size = New-Size 720 206
$w.Controls.Add($U.reportBox)
try { [void][Ps2App.Theme]::SetWindowTheme($U.reportBox.Handle, 'DarkMode_Explorer', $null) } catch { }
$U.reportPrivacy = Add-Label $w 'reportPrivacy' 'Sends this report to the developer. No private information is in it, and nothing is sent until you press Send.' 40 426 720 24 (New-Font 10.5) $C.Muted
$U.reportResult = Add-Label $w 'reportResult' '' 40 452 720 46 (New-Font 11 $true) $C.Good
$U.reportBack = Add-Button $w 'ReportBack' 'Back' 40 508 140 52 'secondary' 13
$U.reportSend = Add-Button $w 'ReportSend' 'Send' 500 502 260 58 'primary' 16

function Show-Screen([string]$name) {
    foreach ($key in @($P.Keys)) { $P[$key].Visible = ($key -eq $name) }
    switch ($name) {
        'welcome' { $form.AcceptButton = $U.start; Update-Welcome }
        'choose' { $form.AcceptButton = $U.build; Update-ChooseState }
        'patches' { $form.AcceptButton = $U.patchesDone; Update-PatchScreen }
        'customize' { $form.AcceptButton = $U.custRebuild; Update-CustomizeScreen }
        'texpack' { $form.AcceptButton = $U.texDone; Update-TexPackScreen }
        'trophies_source' { $form.AcceptButton = $null }
        'trophies' { $form.AcceptButton = $U.trophiesDone; Update-TrophiesScreen }
        'ra_login' { $form.AcceptButton = $U.raLookup; Update-RaLoginScreen }
        'done' { $form.AcceptButton = $U.play; Update-FasterOffers }
        'update' { $form.AcceptButton = $null }
        'pack' { $form.AcceptButton = $U.packOpen }
        default { $form.AcceptButton = $null }
    }
}

# --- Words and shapes for the extras (patches). The patch file's own names are PCSX2's; this is only how they are shown.
# Name, PCSX2's note and pnach.py's "looks like a 16:9 set" flag in; a short label, a title and plain sentences out.
function Get-ExtraKind([string]$name, [string]$description, [bool]$wide) {
    if ($name -eq $WholeFile) {
        return @{ Kind = 'file'; Short = 'Patch file'; Title = 'Use the patch file as it is'; Does = 'The file has no named parts, so it is used as a whole.'; Careful = '' }
    }
    if ($wide -or $name -match '16\s*[:/x]\s*9|wide\s*screen') {
        return @{ Kind = 'wide'; Short = 'Widescreen'; Title = 'Widescreen (16:9)'; Does = 'Shows the game in 16:9 for a wide monitor, instead of the old 4:3 picture.'
                  Careful = 'Menus, videos and some effects may look stretched or cut off.' }
    }
    if ($name -match '60\s*-?\s*fps|\bfps\b|frame\s*rate|60\s*frames') {
        return @{ Kind = 'fps'; Short = '60 fps'; Title = '60 frames per second'; Does = 'Asks the game for 60 pictures a second instead of 30, so movement looks smoother.'
                  Careful = 'Some games tie their speed to the frame rate and may run too fast or act strangely. It also needs a fast PC.' }
    }
    $note = if ($description) { " ($description)" } else { '' }
    if ($name -match 'skip' -and $name -match 'cut\s*scene|intro|movie|video|fmv|logo|cinematic') {
        return @{ Kind = 'skip'; Short = 'Skip videos'; Title = 'Skip videos'; Does = "Lets you skip the game's videos or intro screens$note."; Careful = 'You may miss parts of the story.' }
    }
    if ($name -match 'infinite|unlimited|invincib|god\s*mode|cheat|unlock|all\s+(items|weapons|cars)|no\s+damage|one\s*hit') {
        return @{ Kind = 'cheat'; Short = 'Cheat'; Title = $name; Does = "A cheat: it changes the rules of the game$note."; Careful = 'It can make the game too easy and may change your saved games.' }
    }
    $does = if ($description) { "$description" } else { 'The patch file gives no description.' }
    if ($does -notmatch '[.!?)"]$') { $does += '.' }
    @{ Kind = 'other'; Short = $name; Title = $name; Does = $does; Careful = '' }
}

# The short labels of what a built game has, from the ticked sections kept in app.json.
function Get-ExtraLabels($game) {
    $labels = @()
    if ($game) {
        foreach ($section in @($game.sections)) { $labels += (Get-ExtraKind $section '' $false).Short }
        if ($game.widescreen -and ($labels -notcontains 'Widescreen')) { $labels = @('Widescreen') + $labels }
        $hasPack = if ($game.name) { [bool](Get-GameTexturePack $game.name) } else { [bool]$game.tex_pack }
        if ($hasPack) { $labels += 'HD textures' }
        if ($game.trophy_lua -or $game.trophy_ra) { $labels += 'Trophies' }
    }
    @($labels | Select-Object -Unique)
}

# Chips for those labels, left to right from $x; what does not fit before $maxRight becomes "+n".
function Add-ExtraChips($parent, $labels, [int]$x, [int]$y, [int]$maxRight, [string]$namePrefix) {
    $index = 0
    foreach ($label in $labels) {
        $index++
        $chip = New-Object Ps2Ui.Chip
        $chip.Name = "$namePrefix-$index"
        $chip.Text = $label
        $chip.Tone = 3
        $chip.Font = New-Font 9
        $chip.Fit()
        $remaining = $labels.Count - $index
        if ($x + $chip.Width -gt (S $maxRight) -and $index -gt 1) {
            $chip.Text = '+{0}' -f ($labels.Count - $index + 1); $chip.Tone = 0; $chip.Fit()
            $chip.Location = New-Object Drawing.Point($x, (S $y)); $parent.Controls.Add($chip)
            $skipped = @($labels[($index - 1)..($labels.Count - 1)])
            $Tip.SetToolTip($chip, ($skipped -join "`r`n"))
            return
        }
        $chip.Location = New-Object Drawing.Point($x, (S $y))
        $parent.Controls.Add($chip)
        $x += $chip.Width + (S 6)
    }
}

function Format-Took([string]$seconds) {
    $n = 0
    if (-not [int]::TryParse($seconds, [ref]$n) -or $n -le 0) { return '' }
    if ($n -lt 90) { return 'under 2 minutes' }
    '{0} minutes' -f [int][Math]::Round($n / 60)
}

function Format-Built([string]$built) {
    try { return ([datetime]$built).ToString('d MMM yyyy, HH:mm') } catch { return '' }
}

# ---------------------------------------------------------------------------------------------------------------------
# Welcome and choose

$InstallProblem = Get-InstallProblem
$Tip = New-Object Windows.Forms.ToolTip

function Start-Game([string]$name) {
    $play = Get-PlayCommand $name
    if (-not $play) { [void][Windows.Forms.MessageBox]::Show("The game '$name' is not built yet (or its files are gone). Please build it again.", $AppTitle, 'OK', 'Information'); return $false }
    if (-not (Test-Path -LiteralPath $play.Iso)) {
        [void][Windows.Forms.MessageBox]::Show("The disc image of '$name' is not at its old place any more:`n$($play.Iso)`nPut it back, or build the game again.", $AppTitle, 'OK', 'Information')
        return $false
    }
    $form.Cursor = [Windows.Forms.Cursors]::WaitCursor
    try { $launchPack = Resolve-LaunchTexturePack $name } finally { $form.Cursor = [Windows.Forms.Cursors]::Default }
    $extraArgs = ' --tex-pack 0'
    if ($launchPack.Status -eq 'error' -or $launchPack.Status -eq 'missing' -or $launchPack.Status -eq 'invalid') {
        $answer = [Windows.Forms.MessageBox]::Show("$($launchPack.Error)`n`nPlay without HD textures?", $AppTitle, 'YesNo', 'Question')
        if ($answer -ne 'Yes') { return $false }
    } elseif ($launchPack.Status -eq 'ok') {
        $extraArgs = ' --tex-pack ' + (ConvertTo-Arg $launchPack.Path)
        if ($launchPack.NeedSync) {
            try { [void](Sync-TexturePackSwitch $name $launchPack.Path) } catch { Write-AppLog "switches.txt sync failed for '$name': $($_.Exception.Message)" }
        }
    }
    $psi = New-Object Diagnostics.ProcessStartInfo
    $psi.FileName = $play.Exe
    $psi.Arguments = $play.Arguments + $extraArgs
    $psi.WorkingDirectory = $play.Dir
    $psi.UseShellExecute = $false
    $psi.CreateNoWindow = $true
    $State.PlayStarted = Get-Date
    $State.Playing = [Diagnostics.Process]::Start($psi)
    $State.PlayingName = $name
    $playTimer.Start()
    $true
}

# The log file the game wrote in this run, or $null. The game writes it first thing into games\<name>\logs (next to its memory card),
# or into %TEMP%\ps2run-logs when it cannot write there. A program that Windows could not even start (a missing DLL, a file that
# does not fit this Windows) never gets that far and leaves none.
function Find-GameLog([string]$name, [datetime]$since) {
    $found = @()
    foreach ($folder in (Get-GameFile $name 'logs'), (Join-Path ([IO.Path]::GetTempPath()) 'ps2run-logs')) {
        if (-not (Test-Path -LiteralPath $folder -PathType Container)) { continue }
        $found += @(Get-ChildItem -LiteralPath $folder -Filter 'ps2run_*.log' -File -ErrorAction SilentlyContinue | Where-Object { $_.LastWriteTime -ge $since.AddSeconds(-5) })
    }
    $found | Sort-Object LastWriteTime -Descending | Select-Object -First 1
}

# What the exit code of a program that stopped means, in words (the codes are Windows' own).
function Get-ExitCodeText([int]$code) {
    $hex = '{0:X8}' -f [BitConverter]::ToUInt32([BitConverter]::GetBytes($code), 0)
    $why = switch ($hex) {
        'C0000135' { 'Windows could not find a file the game program needs (a .dll)' }
        'C000007B' { 'a file of the game program does not fit this Windows (32 and 64 bit mixed)' }
        'C0000142' { 'a file of the game program could not start' }
        'C0000005' { 'the program used a wrong memory address' }
        'C000001D' { 'this PC''s processor cannot run an instruction of the program' }
        'C00000FD' { 'the program ran out of stack memory' }
        'C0000409' { 'the program stopped itself after a failed check' }
        '00000003' { 'the program stopped itself after a failed check' }
        # STATUS_APPLICATION_HANG: the window did not answer Windows for some seconds and was closed ("not responding"); nothing crashed
        'CFFFFFFF' { 'the game window stopped answering and was closed (Windows showed it as "not responding")' }
        default { '' }
    }
    if ($why) { "code $hex, $why" } else { "code $hex" }
}

# Whether a game that stopped did so because it was built on a PC with a newer processor (a copied app folder; scripts\cxx.sh uses AVX2 when
# the PC that builds has it). Newer builds check that themselves (host\cpu_check.cpp) and end with the same code as the crash of older ones.
function Test-WrongProcessor([int]$code, [bool]$hasAvx2) {
    ('{0:X8}' -f [BitConverter]::ToUInt32([BitConverter]::GetBytes($code), 0)) -eq 'C000001D' -and -not $hasAvx2
}

# While a game that this app started is open: when it ends, look again whether it recorded vector programs (Make it faster). A game
# started from a desktop shortcut is not watched; the app looks again when its window is activated (Add_Activated below).
$playTimer = New-Object Windows.Forms.Timer
$playTimer.Interval = 1500
$playTimer.Add_Tick({
    try {
        if ($null -eq $State.Playing -or $State.Playing.HasExited) {
            # Closing the game window ends it with code 0; anything else is a crash, and the game has no console to say so.
            $code = if ($State.Playing) { $State.Playing.ExitCode } else { 0 }
            $State.Playing = $null; $playTimer.Stop(); Update-FasterOffers
            if ($code -ne 0) {
                $logs = Get-GameFile $State.PlayingName 'logs'
                $meaning = Get-ExitCodeText $code
                $log = Find-GameLog $State.PlayingName $State.PlayStarted
                Write-AppLog "the game '$($State.PlayingName)' ended with $meaning; log: $(if ($log) { $log.FullName } else { 'none was written' })"
                if (Test-WrongProcessor $code ([Ps2Ui.Cpu]::HasAvx2)) {
                    Write-AppLog "the game '$($State.PlayingName)' was built for a processor with AVX2 and this one has none: it has to be built again here"
                    $sentence = "The game '$($State.PlayingName)' was built on a PC with a newer processor, so it cannot run on this one. Build it again here, then it runs."
                    if ($P['welcome'].Visible -or $P['done'].Visible) {
                        $answer = [Windows.Forms.MessageBox]::Show("$sentence`n`nDo you want to build it again now? It takes about as long as the first build.", $AppTitle, 'YesNo', 'Information')
                        if ($answer -eq 'Yes') { Start-Faster $State.PlayingName }
                    } else { [void][Windows.Forms.MessageBox]::Show($sentence, $AppTitle, 'OK', 'Information') }
                    return
                }
                # Send a report is offered only where the app can leave the screen it shows (not during a build or an update)
                $offer = $P['welcome'].Visible -or $P['done'].Visible
                $ask = if ($offer) { "`n`nDo you want to send a report about it? You see everything in it before anything is sent." } else { '' }
                $buttons = if ($offer) { 'YesNo' } else { 'OK' }
                if ($log) {
                    $answer = [Windows.Forms.MessageBox]::Show("The game '$($State.PlayingName)' stopped with an error ($meaning). If it keeps happening, the newest file in this folder says what went wrong:`n$($log.DirectoryName)$ask", $AppTitle, $buttons, 'Information')
                } else {
                    # no log of this run: the program did not get as far as writing one, so the folder above would be empty or hold old files
                    $answer = [Windows.Forms.MessageBox]::Show("The game '$($State.PlayingName)' stopped with an error ($meaning) before it could write a log, so there is no new file in:`n$logs`nPlease send this message with your report (and the file games\app.log in the program folder).$ask", $AppTitle, $buttons, 'Information')
                }
                if ($offer -and $answer -eq 'Yes') { Show-ReportScreen $State.PlayingName }
            }
        }
    } catch { $playTimer.Stop(); Write-AppLog $_.Exception.ToString() }
})

function Update-Welcome {
    Update-Banner
    $U.installProblem.Text = if ($InstallProblem) { $InstallProblem } else { '' }
    $U.installProblem.Visible = [bool]$InstallProblem
    $U.privacy.Visible = -not $InstallProblem
    Set-ButtonEnabled $U.start (-not $InstallProblem)
    $U.start.Visible = -not $InstallProblem
    foreach ($old in @($U.gamesContent.Controls)) { $U.gamesContent.Controls.Remove($old); $old.Dispose() }
    $U.fasterButtons = @{}
    $games = @(Get-BuiltGames)
    $keepScroll = $U.gamesScroll.Value
    $show = ($games.Count -gt 0 -and -not $InstallProblem)
    $U.gamesEmpty.Visible = (-not $show) -and (-not $InstallProblem)
    $U.sendReport.Visible = (-not $InstallProblem) -and (@(Get-ReportGames).Count -gt 0)
    $U.gamesHeader.Visible = -not $InstallProblem
    $U.gamesRule.Visible = -not $InstallProblem
    if (-not $show) { $U.gamesScroll.Reset(0, 0); return }
    $y = 0
    foreach ($g in $games) {
        $gameName = $g.name
        $row = New-Glass $U.gamesContent "Game-$gameName" 0 $y 720 66 1
        $row.Strong = $false
        $title = Add-Label $row "GameTitle-$gameName" $gameName 64 6 154 26 (New-Font 13 $true) $C.Ink
        $title.AutoEllipsis = $true
        $built = Format-Built $g.built
        $caption = if ($built) { "Built $built" } else { 'Built' }
        $line = Add-Label $row "GameBuilt-$gameName" $caption 64 36 132 20 (New-Font 9.5) $C.Muted
        $labels = @(Get-ExtraLabels $g)
        if ($labels.Count -gt 0) { Add-ExtraChips $row $labels (S 200) 36 356 "GameExtra-$gameName" }
        else { [void](Add-Label $row "GameNoExtras-$gameName" 'no extras' 200 36 100 20 (New-Font 9.5) $C.Muted) }
        $b = Add-Button $row "Play-$gameName" 'Play' 632 9 80 48 'primary' 13
        $b.AccessibleName = "Play $gameName"
        $b.Add_Click({ if (Start-Game $gameName) { } }.GetNewClosure())
        $cust = Add-Button $row "Customize-$gameName" 'Customize...' 486 9 138 48 'secondary' 10
        $cust.AccessibleName = "Customize $gameName"
        $Tip.SetToolTip($cust, 'Change extras, HD texture pack, and trophies for this game.')
        $cust.Add_Click({ Open-CustomizeScreen 'welcome' $gameName }.GetNewClosure())
        $o = Add-Button $row "OneFile-$gameName" 'Portable' 388 9 90 48 'secondary' 9.5
        $o.AccessibleName = "Make portable copy of $gameName"
        $Tip.SetToolTip($o, $PackHint)
        $o.Add_Click({ Start-PackAsk $gameName }.GetNewClosure())
        # Next to the title, only while vector programs were recorded since the build: same action as on the Done screen.
        $f = Add-Button $row "Faster-$gameName" 'Make it faster' 222 5 134 30 'secondary' 9
        $f.Visible = $false
        $f.Add_Click({ Start-Faster $gameName }.GetNewClosure())
        $U.fasterButtons[$gameName] = $f
        # Tab (or any keyboard focus) on a button of a row that is cut off scrolls the row into view; a mouse click does not move the list.
        foreach ($focusable in @($b, $cust, $o, $f)) {
            $focusable.Add_Enter({ param($sender, $args2) if ([Windows.Forms.Control]::MouseButtons -eq 'None') { $U.gamesScroll.ScrollIntoView($sender.Parent) } })
        }
        $y += 72
    }
    $U.gamesScroll.Reset((S ($y - 6)), $keepScroll)
    Update-FasterOffers
}

# The Make it faster offers that are on screen: the box of the Done screen and the buttons in the rows of the welcome screen.
# Only text and visibility change here, no control is replaced, so a click that is just landing is never lost. Called when
# a screen opens and whenever the window is activated again (the game window was in front while it recorded).
function Update-FasterOffers {
    if ($P['done'].Visible -and $State.Game) {
        $count = Get-RecordedCount $State.Game
        $U.fasterBox.Visible = $count -gt 0
        if ($count -gt 0) { $U.fasterCount.Text = Format-RecordedText $count }
    }
    if ($P['welcome'].Visible) {
        foreach ($gameName in @($U.fasterButtons.Keys)) {
            $button = $U.fasterButtons[$gameName]
            $count = Get-RecordedCount $gameName
            $button.Visible = $count -gt 0
            if ($count -gt 0) {
                $button.Text = "Make it faster ($count)"
                $button.AccessibleName = $button.Text
                $Tip.SetToolTip($button, ((Format-RecordedText $count) + ' The game may be slow in places you saw for the first time. Making it faster takes a few minutes at most.'))
            }
        }
    }
}

function Format-RecordedText([int]$count) {
    if ($count -eq 1) { return '1 new vector program was recorded since the last build.' }
    "$count new vector programs were recorded since the last build."
}

function Update-ChooseState {
    $problem = if ($State.Image) { Get-NameProblem $U.name.Text.Trim() $State.Image } else { $null }
    $U.nameError.Text = if ($State.Image -and $problem) { $problem } else { '' }
    Set-ButtonEnabled $U.build ([bool]$State.Image -and -not $problem)
    Set-ButtonEnabled $U.patchButton ([bool]$State.Image)
    Set-ButtonEnabled $U.chooseTexButton ([bool]$State.Image)
    if ($U.chooseTrophiesButton) { Set-ButtonEnabled $U.chooseTrophiesButton ([bool]$State.Image) }
    $U.patchSummary.Text = if ($State.Image) { Get-PatchSummary } else { 'Choose a disc image first. Then you can look for widescreen, 60 fps and other extras for this game.' }
    $U.patchSummary.ForeColor = if ($State.Image) { $C.Ink } else { $C.Muted }
    $U.chooseTexSummary.Text = if ($State.Image) { Get-TexPackSummary $State.TexPack } else { 'Choose a disc image first. Optional PCSX2 HD texture pack folder.' }
    $U.chooseTexSummary.ForeColor = if ($State.Image -and $State.TexPack) { $C.Ink } else { $C.Muted }
    Update-ChooseTrophiesSummary
}

function Set-Image([string]$path) {
    $problem = Test-DiscImage $path
    Reset-Patches
    Stop-RaRun
    $State.Trophies = New-TrophiesState
    $State.TexPack = ''
    $State.TexPackTouched = $false
    $U.imageError.Text = if ($problem) { $problem } else { '' }
    $U.chooseSub.Text = 'Pick your disc, choose extras if you like, then press Build.'
    $U.choose.Kind = $(if ($problem) { 1 } else { 0 })
    $U.choose.Invalidate()
    if ($problem) {
        $State.Image = ''
        $U.fileName.Text = 'That file cannot be used.'
        $U.fileName.ForeColor = $C.Danger
        $U.filePath.Text = $path
        $U.name.Text = ''
    } else {
        $State.Image = $path
        $sizeOf = if ($path -match '\.cue$') { Get-CueTarget $path } else { $path }  # a .cue sheet is tiny: show the size of its .bin
        $U.fileName.Text = '{0}   ({1})' -f [IO.Path]::GetFileName($path), (Format-Size (Get-Item -LiteralPath $sizeOf).Length)
        $U.fileName.ForeColor = $C.Ink
        $U.filePath.Text = $path
        $U.name.Text = Get-FreeName (Get-SafeName $path) $path
        Restore-Patches $U.name.Text $path
        $State.TexPack = Get-GameTexturePack $U.name.Text
        if ($path -match '\.chd$') {
            # the build turns it into a normal disc image that stays with the game: say what that costs
            $unpacked = (Get-ChdInfo $path).Size
            $U.chooseSub.Text = ('It is unpacked while building: about {0} stay with the game, so {1} of free disk space is needed.' -f (Format-Size $unpacked), (Format-Size ($unpacked + 3GB)))
        }
    }
    Update-ChooseState
}

function Reset-ChooseForm {
    Stop-RaRun
    Reset-Patches
    $State.Image = ''
    $State.TexPack = ''
    $State.TexPackTouched = $false
    $State.Trophies = New-TrophiesState
    $State.SubReturn = ''
    $U.fileName.Text = 'No file chosen yet.'
    $U.fileName.ForeColor = $C.Muted
    $U.filePath.Text = ''
    $U.imageError.Text = ''
    $U.name.Text = ''
    $U.nameError.Text = ''
    $U.chooseSub.Text = 'Pick your disc, choose extras if you like, then press Build.'
    $U.choose.Kind = 1
    $U.choose.Invalidate()
    Update-ChooseState
}

$U.start.Add_Click({ Reset-ChooseForm; Show-Screen 'choose' })
$U.chooseBack.Add_Click({ Show-Screen 'welcome' })
$U.choose.Add_Click({
    $dialog = New-Object Windows.Forms.OpenFileDialog
    $dialog.Title = 'Choose your PS2 disc image'
    $dialog.Filter = 'PS2 disc images (*.iso, *.cue, *.bin, *.chd, *.zip, *.7z)|*.iso;*.cue;*.bin;*.chd;*.zip;*.7z'
    $dialog.CheckFileExists = $true
    if (Test-Path -LiteralPath (Join-Path $Root 'isos')) { $dialog.InitialDirectory = Join-Path $Root 'isos' }
    if ($dialog.ShowDialog($form) -eq 'OK') { Set-Image $dialog.FileName }
    $dialog.Dispose()
})
$U.name.Add_TextChanged({ Update-ChooseState })
$U.patchButton.Add_Click({ $State.SubReturn = 'choose'; Show-Screen 'patches' })
$U.chooseTexButton.Add_Click({ Open-TexPackScreen 'choose' ($U.name.Text.Trim()) })

function Update-ChooseTrophiesSummary {
    if (-not $U.chooseTrophiesSummary) { return }
    if (-not $State.Image) {
        $U.chooseTrophiesSummary.Text = 'Choose a disc image first.'
        $U.chooseTrophiesSummary.ForeColor = $C.Muted
    } elseif ($State.Trophies.Ra) {
        $raLabel = if ($State.Trophies.RaTitle) { "RA: $($State.Trophies.RaTitle)" } else { [IO.Path]::GetFileName($State.Trophies.Ra) }
        if ($State.Trophies.RaCount -gt 0) { $raLabel += " ($($State.Trophies.RaCount) achievements)" }
        $U.chooseTrophiesSummary.Text = $raLabel
        $U.chooseTrophiesSummary.ForeColor = $C.Ink
    } elseif ($State.Trophies.Lua) {
        $fileName = [IO.Path]::GetFileName($State.Trophies.Lua)
        $U.chooseTrophiesSummary.Text = if ($State.Trophies.Summary) { "$fileName - $($State.Trophies.Summary)" } else { $fileName }
        $U.chooseTrophiesSummary.ForeColor = $C.Ink
    } else {
        $U.chooseTrophiesSummary.Text = 'None'
        $U.chooseTrophiesSummary.ForeColor = $C.Muted
    }
}

function Update-TrophiesScreen {
    $t = $State.Trophies
    $name = $U.name.Text.Trim()
    $U.trophiesGame.Text = if ($name) { $name } else { 'this game' }
    if ($t.Lua) {
        $U.trophiesStatus.Text = [IO.Path]::GetFileName($t.Lua)
        if ($t.Error) {
            $U.trophiesDetail.Text = $t.Error
            $U.trophiesDetail.ForeColor = $C.Danger
        } elseif ($t.Summary) {
            $U.trophiesDetail.Text = $t.Summary
            $U.trophiesDetail.ForeColor = $C.Muted
        } else {
            $U.trophiesDetail.Text = $t.Lua
            $U.trophiesDetail.ForeColor = $C.Muted
        }
    } else {
        $U.trophiesStatus.Text = 'No trophy script chosen.'
        $U.trophiesDetail.Text = ''
        $U.trophiesDetail.ForeColor = $C.Muted
    }
    $U.trophiesTrpPath.Text = if ($t.Trp) {
        $trpName = [IO.Path]::GetFileName($t.Trp)
        if ($t.TrpVersion) { "$trpName [$($t.TrpVersion)]" } else { $trpName }
    } else { 'None' }
    $U.trophiesMetaPath.Text = if ($t.Meta) { [IO.Path]::GetFileName($t.Meta) } else { 'None' }
    $canDone = (-not $t.Lua) -or ($t.Status -ne 'error')
    Set-ButtonEnabled $U.trophiesDone $canDone
    Update-ChooseTrophiesSummary
}

function Start-TrophiesInspect {
    $t = $State.Trophies
    if (-not $t.Lua -or -not $State.Image) { return }
    $t.Status = 'working'
    $t.Summary = 'Checking trophy script...'
    $t.Error = ''
    Update-TrophiesScreen
    if (-not (Test-AppPython)) {
        $t.Status = 'pending'
        $t.Summary = 'Pending verification during build'
        Update-TrophiesScreen
        return
    }
    $py = Join-Path $ToolsDir 'python\python.exe'
    $script = Join-Path $Root 'scripts\trophy_lua.py'
    $argsStr = '-I -X utf8 "{0}" inspect --json "{1}" "{2}"' -f $script, $t.Lua, $State.Image
    $run = Start-Child $py $argsStr $true
    if (-not $run) {
        $t.Status = 'pending'
        $t.Summary = 'Pending verification during build'
        Update-TrophiesScreen
        return
    }
    try { $run.WaitForExit(15000) | Out-Null } catch { }
    $out = ''
    try { $out = $run.StandardOutput.ReadToEnd() } catch { }
    try { $run.Dispose() } catch { }
    if ($out) {
        try {
            $json = $out | ConvertFrom-Json
            if ($json.ok) {
                $tCount = @($json.trophies).Count
                $hCount = @($json.hooks).Count
                $mCount = @($json.hooks | Where-Object { $_.match }).Count
                $t.Status = 'ok'
                $t.Summary = "$tCount trophies, $mCount/$hCount anchor words match (pre-patch)"
                $t.Error = ''
            } else {
                $errText = (@($json.errors) -join '; ')
                if ($errText -match 'compressed|pnach\.Problem|not an ISO|cannot read') {
                    $t.Status = 'pending'
                    $t.Summary = 'Pending verification during build'
                    $t.Error = ''
                } else {
                    $t.Status = 'error'
                    $t.Summary = ''
                    $t.Error = if ($errText) { $errText } else { 'Trophy script check failed.' }
                }
            }
        } catch {
            $t.Status = 'pending'
            $t.Summary = 'Pending verification during build'
        }
    } else {
        $t.Status = 'pending'
        $t.Summary = 'Pending verification during build'
    }
    Update-TrophiesScreen
}

function Get-TrpVersionLabel([string]$path) {
    if (-not $path -or -not (Test-Path -LiteralPath $path -PathType Leaf)) { return '' }
    try {
        $fs = [IO.File]::OpenRead($path)
        try {
            $hdr = New-Object byte[] 8
            $read = $fs.Read($hdr, 0, 8)
            if ($read -lt 8) { return '' }
            if ($hdr[0] -ne 0xDC -or $hdr[1] -ne 0xA2 -or $hdr[2] -ne 0x4D -or $hdr[3] -ne 0x00) { return 'Unknown TRP' }
            $ver = ([int]$hdr[4] -shl 24) -bor ([int]$hdr[5] -shl 16) -bor ([int]$hdr[6] -shl 8) -bor [int]$hdr[7]
            if ($ver -eq 1) { return 'PS3 (v1)' }
            if ($ver -eq 2) { return 'PS3/PSVita (v2)' }
            if ($ver -eq 3) { return 'PS4 (v3)' }
            return "TRP (v$ver)"
        } finally { $fs.Dispose() }
    } catch { return '' }
}

$U.chooseTrophiesButton.Add_Click({
    if (-not $State.Image) { return }
    $State.SubReturn = 'choose'
    Show-Screen 'trophies_source'
})
$U.tsLuaBtn.Add_Click({ Show-Screen 'trophies' })
$U.tsRaBtn.Add_Click({ Show-Screen 'ra_login' })
$U.tsBack.Add_Click({
    Update-ChooseTrophiesSummary
    Show-Screen $(if ($State.SubReturn) { $State.SubReturn } else { 'choose' })
})
$U.tsClear.Add_Click({
    Stop-RaRun
    $State.Trophies = New-TrophiesState
    Update-ChooseTrophiesSummary
    Show-Screen $(if ($State.SubReturn) { $State.SubReturn } else { 'choose' })
})

$script:RaAnimTick = 0
$script:RaTimer = New-Object Windows.Forms.Timer
$script:RaTimer.Interval = 400
function Stop-RaRun {
    $t = $State.Trophies
    if ($t -and $t.RaRun) {
        try { Stop-Child $t.RaRun } catch { }
        $t.RaRun = $null
    }
    if ($t) {
        $t.RaLoading = $false
        $t.RaMode = ''
        $t.RaExitSeen = $null
        $t.RaLines = $null
    }
    $script:RaTimer.Stop()
}
function Read-RaCredentials {
    $credPath = Join-Path (Join-Path $GamesDir '_ra_cache') 'ra_credentials.json'
    if (-not (Test-Path -LiteralPath $credPath -PathType Leaf)) { return $null }
    try {
        $raw = Get-Content -LiteralPath $credPath -Raw -Encoding UTF8
        $obj = $raw | ConvertFrom-Json
        $tok = if ($obj.token) { [string]$obj.token } elseif ($obj.key) { [string]$obj.key } else { '' }
        if ($obj -and ($obj.user -or $tok)) {
            return @{ user = [string]$obj.user; token = $tok }
        }
    } catch { }
    return $null
}
function Save-RaCredentials([string]$user, [string]$token) {
    try {
        $dir = Join-Path $GamesDir '_ra_cache'
        if (-not (Test-Path -LiteralPath $dir -PathType Container)) {
            New-Item -ItemType Directory -LiteralPath $dir -Force | Out-Null
        }
        $credPath = Join-Path $dir 'ra_credentials.json'
        $json = (@{ user = $user; token = $token } | ConvertTo-Json -Compress)
        $utf8NoBom = New-Object System.Text.UTF8Encoding($false)
        [System.IO.File]::WriteAllText($credPath, $json, $utf8NoBom)
    } catch { }
}
function Update-RaLoginScreen {
    $t = $State.Trophies
    $busy = [bool]$t.RaLoading
    if (-not $t.RaCachedToken) {
        $creds = Read-RaCredentials
        if ($creds) {
            if (-not $U.raUser.Text -and -not $U.raKey.Text) {
                $U.raUser.Text = $creds.user
                $U.raKey.Text = $creds.token
                $t.RaCachedToken = $creds.token
                $t.RaToken = $creds.token
            } elseif ($U.raKey.Text.Trim() -eq $creds.token) {
                $t.RaCachedToken = $creds.token
                $t.RaToken = $creds.token
            }
        }
    }
    $U.raLookup.Enabled = -not $busy
    $U.raConfirm.Enabled = (-not $busy) -and [bool]$t.RaGameId
    $U.raUser.Enabled = -not $busy
    $U.raKey.Enabled = -not $busy
    if ($t.RaGameId) {
        $U.raConfirmCard.Visible = $true
        $U.raMatchTitle.Text = "$($t.RaTitle) (ID: $($t.RaGameId))"
        $U.raMatchMeta.Text = "$($t.RaCount) achievements - $($t.RaPoints) points ($($t.RaRetroPoints) RetroPoints)"
    } else {
        $U.raConfirmCard.Visible = $false
    }
    if (-not $busy) {
        if ($t.RaError) {
            $U.raStatus.Text = $t.RaError
            $U.raStatus.ForeColor = $C.Danger
        } elseif ($t.RaStatus -eq 'downloaded') {
            $U.raStatus.Text = "Saved locally: $($t.RaTitle) ($($t.RaCount) achievements). Ready to build."
            $U.raStatus.ForeColor = $C.Ink
        } elseif ($t.RaStatus -eq 'found') {
            $U.raStatus.Text = 'Game matched. Review the details below and click Confirm & Download.'
            $U.raStatus.ForeColor = $C.Ink
        } else {
            $U.raStatus.Text = 'Enter your RetroAchievements username and password to look up this game.'
            $U.raStatus.ForeColor = $C.Muted
        }
    }
    Update-ChooseTrophiesSummary
}
$script:RaTimer.Add_Tick({
    $t = $State.Trophies
    if (-not $t.RaRun) {
        $script:RaTimer.Stop()
        $t.RaLoading = $false
        return
    }
    $script:RaAnimTick = ($script:RaAnimTick + 1) % 4
    $dots = '.' * $script:RaAnimTick
    if ($t.RaMode -eq 'lookup') {
        $U.raStatus.Text = "Looking up game on RetroAchievements$dots"
    } else {
        $U.raStatus.Text = "Downloading achievement data and badges$dots"
    }
    if (-not $t.RaLines) { $t.RaLines = New-Object 'Collections.Generic.List[string]' }
    foreach ($ln in @(Read-ChildOutput $t.RaRun)) { $t.RaLines.Add([string]$ln) }
    $U.raStatus.ForeColor = $C.Ink
    if ($t.RaRun.Process.HasExited) {
        if ($null -eq $t.RaExitSeen) { $t.RaExitSeen = [DateTime]::Now; return }
        if (([DateTime]::Now - $t.RaExitSeen).TotalSeconds -lt 0.6) { return }
    } else {
        return
    }
    $mode = $t.RaMode
    $allLines = @($t.RaLines)
    try { Stop-Child $t.RaRun } catch { }
    $t.RaRun = $null
    $t.RaLoading = $false
    $t.RaMode = ''
    $t.RaExitSeen = $null
    $t.RaLines = $null
    $script:RaTimer.Stop()
    $out = ''
    foreach ($ln in $allLines) {
        if ($ln.Trim().StartsWith('{')) { $out = $ln.Trim() }
    }
    $err = ($allLines -join "`r`n").Trim()
    if (-not $out) {
        $t.RaError = if ($err) { $err.Trim() } else { 'RetroAchievements request failed with no output.' }
        $t.RaStatus = 'error'
        Update-RaLoginScreen
        return
    }
    try {
        $json = $out | ConvertFrom-Json
        if (-not $json.ok) {
            $t.RaError = if ($json.error) { [string]$json.error } else { 'RetroAchievements returned an error.' }
            $t.RaStatus = 'error'
        } elseif ($mode -eq 'lookup') {
            if ($json.token) {
                $tok = [string]$json.token
                Save-RaCredentials ($U.raUser.Text.Trim()) $tok
                $t.RaToken = $tok
                $t.RaCachedToken = $tok
                $U.raKey.Text = $tok
            }
            $t.RaGameId = [string]$json.game_id
            $t.RaTitle = [string]$json.title
            $t.RaCount = [int]$json.num_achievements
            $t.RaPoints = [int]$json.points
            $t.RaRetroPoints = [int]$json.retro_points
            $t.RaError = ''
            $t.RaStatus = 'found'
        } elseif ($mode -eq 'fetch') {
            $cacheDir = Join-Path (Join-Path $GamesDir '_ra_cache') $t.RaGameId
            $raJson = Join-Path $cacheDir 'ra_set.json'
            $t.Ra = $raJson
            $t.Lua = ''
            $t.Trp = ''
            $t.Meta = ''
            $t.TrpVersion = ''
            $t.Error = ''
            $t.RaError = ''
            $t.RaStatus = 'downloaded'
            Update-ChooseTrophiesSummary
            Show-Screen $(if ($State.SubReturn) { $State.SubReturn } else { 'choose' })
            return
        }
    } catch {
        $t.RaError = "Failed to parse RetroAchievements response: $($_.Exception.Message)"
        $t.RaStatus = 'error'
    }
    Update-RaLoginScreen
})
$U.raApiLink.Add_LinkClicked({
    try { Start-Process 'https://retroachievements.org/settings?tab=applications' | Out-Null } catch { }
})
$U.raLookup.Add_Click({
    $user = $U.raUser.Text.Trim()
    $secret = $U.raKey.Text.Trim()
    if (-not $user -or -not $secret) {
        $State.Trophies.RaError = 'Please enter both your username and password (or cached token).'
        Update-RaLoginScreen
        return
    }
    if (-not $State.Image) {
        $State.Trophies.RaError = 'Choose a disc image first.'
        Update-RaLoginScreen
        return
    }
    if (-not (Test-AppPython)) {
        $State.Trophies.RaError = 'Portable Python is not available yet. Run a build once to install tools.'
        Update-RaLoginScreen
        return
    }
    Stop-RaRun
    $t = $State.Trophies
    $t.RaError = ''
    $t.RaGameId = ''
    $t.RaTitle = ''
    $t.RaCount = 0
    $t.RaPoints = 0
    $t.RaRetroPoints = 0
    $t.RaLoading = $true
    $t.RaMode = 'lookup'
    $t.RaExitSeen = $null
    $t.RaLines = New-Object 'Collections.Generic.List[string]'
    $script:RaAnimTick = 0
    $py = Join-Path $ToolsDir 'python\python.exe'
    $script = Join-Path $Root 'scripts\retroachievements.py'
    if ($t.RaCachedToken -and ($secret -eq $t.RaCachedToken)) {
        $argsStr = '-I -X utf8 "{0}" lookup --json --user "{1}" --token "{2}" "{3}"' -f $script, $user, $secret, $State.Image
    } else {
        $argsStr = '-I -X utf8 "{0}" lookup --json --user "{1}" --password "{2}" "{3}"' -f $script, $user, $secret, $State.Image
    }
    $t.RaRun = Start-Child $py $argsStr $true
    if (-not $t.RaRun) {
        $t.RaLoading = $false
        $t.RaMode = ''
        $t.RaError = 'Could not start RetroAchievements lookup.'
        Update-RaLoginScreen
        return
    }
    $U.raStatus.Text = 'Looking up game on RetroAchievements'
    $U.raStatus.ForeColor = $C.Ink
    Update-RaLoginScreen
    $script:RaTimer.Start()
})
$U.raConfirm.Add_Click({
    $t = $State.Trophies
    $user = $U.raUser.Text.Trim()
    $tok = if ($t.RaToken) { [string]$t.RaToken } else { $U.raKey.Text.Trim() }
    if (-not $t.RaGameId -or -not $user -or -not $tok) { return }
    $outDir = Join-Path (Join-Path $GamesDir '_ra_cache') $t.RaGameId
    New-Item -ItemType Directory -Force -Path $outDir | Out-Null
    Stop-RaRun
    $t.RaError = ''
    $t.RaLoading = $true
    $t.RaMode = 'fetch'
    $t.RaExitSeen = $null
    $t.RaLines = New-Object 'Collections.Generic.List[string]'
    $script:RaAnimTick = 0
    $py = Join-Path $ToolsDir 'python\python.exe'
    $script = Join-Path $Root 'scripts\retroachievements.py'
    $argsStr = '-I -X utf8 "{0}" fetch --json --user "{1}" --token "{2}" --game-id "{3}" --out-dir "{4}"' -f $script, $user, $tok, $t.RaGameId, $outDir
    $t.RaRun = Start-Child $py $argsStr $true
    if (-not $t.RaRun) {
        $t.RaLoading = $false
        $t.RaMode = ''
        $t.RaError = 'Could not start RetroAchievements download.'
        Update-RaLoginScreen
        return
    }
    $U.raStatus.Text = 'Downloading achievement data and badges'
    $U.raStatus.ForeColor = $C.Ink
    Update-RaLoginScreen
    $script:RaTimer.Start()
})
$U.raBack.Add_Click({
    Stop-RaRun
    Show-Screen 'trophies_source'
})
$U.raClear.Add_Click({
    Stop-RaRun
    $State.Trophies = New-TrophiesState
    Update-RaLoginScreen
})
$U.trophiesLuaChoose.Add_Click({
    $dlg = New-Object Windows.Forms.OpenFileDialog
    $dlg.Filter = 'PS4 Trophy Lua (*_trophies.lua;*.lua)|*_trophies.lua;*.lua'
    $dlg.Title = 'Choose PS4 Trophy Lua script'
    if ($dlg.ShowDialog($form) -eq 'OK') {
        $State.Trophies.Lua = $dlg.FileName
        $State.Trophies.Status = 'idle'
        $State.Trophies.Summary = ''
        $State.Trophies.Error = ''
        $dir = Split-Path -Parent $dlg.FileName
        if (-not $State.Trophies.Trp) {
            $trpCand = Join-Path $dir '..\sce_sys\trophy\trophy00.trp'
            if (Test-Path -LiteralPath $trpCand -PathType Leaf) {
                $State.Trophies.Trp = (Resolve-Path -LiteralPath $trpCand).Path
                $State.Trophies.TrpVersion = Get-TrpVersionLabel $State.Trophies.Trp
            }
        }
        if (-not $State.Trophies.Meta) {
            $metaCand = Join-Path $dir 'trophy_meta.json'
            if (Test-Path -LiteralPath $metaCand -PathType Leaf) { $State.Trophies.Meta = (Resolve-Path -LiteralPath $metaCand).Path }
        }
        Start-TrophiesInspect
    }
    $dlg.Dispose()
})
$U.trophiesLuaClear.Add_Click({
    $State.Trophies = New-TrophiesState
    Update-TrophiesScreen
})
$U.trophiesTrpChoose.Add_Click({
    $dlg = New-Object Windows.Forms.OpenFileDialog
    $dlg.Filter = 'Trophy Container (*.trp)|*.trp'
    $dlg.Title = 'Choose trophy00.trp'
    if ($dlg.ShowDialog($form) -eq 'OK') {
        $State.Trophies.Trp = $dlg.FileName
        $State.Trophies.TrpVersion = Get-TrpVersionLabel $dlg.FileName
        Update-TrophiesScreen
    }
    $dlg.Dispose()
})
$U.trophiesTrpClear.Add_Click({ $State.Trophies.Trp = ''; $State.Trophies.TrpVersion = ''; Update-TrophiesScreen })
$U.trophiesMetaChoose.Add_Click({
    $dlg = New-Object Windows.Forms.OpenFileDialog
    $dlg.Filter = 'Trophy Metadata (*.json)|*.json'
    $dlg.Title = 'Choose trophy_meta.json'
    if ($dlg.ShowDialog($form) -eq 'OK') { $State.Trophies.Meta = $dlg.FileName; Update-TrophiesScreen }
    $dlg.Dispose()
})
$U.trophiesMetaClear.Add_Click({ $State.Trophies.Meta = ''; Update-TrophiesScreen })
$U.trophiesDone.Add_Click({
    Update-ChooseTrophiesSummary
    Show-Screen $(if ($State.SubReturn) { $State.SubReturn } else { 'choose' })
})

function Open-TexPackScreen([string]$from, [string]$gameName) {
    $State.TexPackFrom = $from
    $State.TexPackGame = $gameName
    $State.TexPackScan = $null
    $State.TexPackCandidateScan = $null
    $State.TexPackCurrentValid = $true
    if ($from -ne 'choose') {
        $State.TexPack = Get-GameTexturePack $gameName
        $State.TexPackTouched = $false
    }
    Show-Screen 'texpack'
}

function Update-TexPackScreenCore {
    $name = if ($State.TexPackGame) { $State.TexPackGame } else { 'this game' }
    $U.texGame.Text = 'For "{0}". Uses a PCSX2 HD texture pack without rebuilding the game.' -f $name
    $current = $State.TexPack
    $cand = $State.TexPackCandidateScan
    Set-ButtonEnabled $U.texClear ([bool]$current -or ($null -ne $cand))
    Set-ButtonEnabled $U.texOpen ([bool]$current -and (Test-Path -LiteralPath $current -PathType Container))
    if ($null -ne $cand) {
        if ($current -and -not (Test-Path -LiteralPath $current -PathType Container)) { $State.TexPackCurrentValid = $false }
        Set-ButtonEnabled $U.texDone $State.TexPackCurrentValid
        $U.texStatus.ForeColor = $C.Warn
        $U.texStatus.Text = if ($cand.MultiGame) { 'That folder contains packs for multiple games.' } elseif ($cand.Truncated) { 'That folder is too large for a texture pack.' } else { 'No usable texture pack in that folder.' }
        $U.texPath.Text = $cand.Error + "`r`nChecked: $($cand.Path)"
        $U.texNote.Text = if (-not $State.TexPackCurrentValid -and $current) { "Saved pack is still unusable ($current). Choose a valid folder or press Clear." } elseif ($current) { "Previous pack kept: $current" } else { 'Nothing was changed. Choose another folder or press Done.' }
        return
    }
    if ($current) {
        if (-not (Test-Path -LiteralPath $current -PathType Container)) {
            $State.TexPackCurrentValid = $false
            Set-ButtonEnabled $U.texDone $false
            $U.texStatus.ForeColor = $C.Warn
            $U.texStatus.Text = 'Pack folder not found at its saved path.'
            $U.texPath.Text = $current
            $U.texNote.Text = 'Choose a valid folder or press Clear to continue.'
            return
        }
        $scan = $State.TexPackScan
        if ($null -eq $scan -or $scan.Path -ine $current) {
            $scan = Scan-TexturePack $current
            $State.TexPackScan = $scan
        }
        if ($scan.Ok) {
            $State.TexPackCurrentValid = $true
            Set-ButtonEnabled $U.texDone $true
            $U.texStatus.ForeColor = $C.Good
            $notes = @()
            if ($scan.Duplicates -gt 0) { $notes += "$($scan.Duplicates) shadowed duplicate(s)" }
            if ($scan.Oversized -gt 0) { $notes += "$($scan.Oversized) over $(Format-Size 67108864) limit" }
            $otherSkipped = $scan.Skipped - $scan.Oversized
            if ($otherSkipped -gt 0) { $notes += "$otherSkipped other file(s) skipped" }
            $extra = if ($notes.Count -gt 0) { ' (' + ($notes -join ', ') + ')' } else { '' }
            $U.texStatus.Text = "$($scan.Count) replacement texture(s) ready$extra."
            $prefix = if ($scan.AutoSub) { 'Using replacements subfolder: ' } else { 'Folder: ' }
            $U.texPath.Text = $prefix + $scan.Path
            $U.texNote.Text = if ($State.TexPackFrom -eq 'choose') { 'Saved to switches.txt when you press Build.' } else { 'Saved immediately. Press Play without rebuilding.' }
        } else {
            $State.TexPackCurrentValid = $false
            Set-ButtonEnabled $U.texDone $false
            $U.texStatus.ForeColor = $C.Warn
            $U.texStatus.Text = if ($scan.MultiGame) { 'Saved folder contains packs for multiple games.' } elseif ($scan.Truncated) { 'Pack exceeds the runtime size limit.' } else { 'Folder has no valid PCSX2 replacement textures.' }
            $U.texPath.Text = $scan.Error + "`r`nFolder: $current"
            $U.texNote.Text = "Choose a single game's replacements folder or press Clear to continue."
        }
    } else {
        $State.TexPackCurrentValid = $true
        Set-ButtonEnabled $U.texDone $true
        $U.texStatus.ForeColor = $C.Ink
        $U.texStatus.Text = 'No HD texture pack chosen.'
        if ($env:PS2_TEX_PACK -and $env:PS2_TEX_PACK -ne '0') {
            $U.texPath.Text = "Choose an unpacked PCSX2 replacements folder (or a game serial folder containing replacements).`r`nIgnored env PS2_TEX_PACK: $($env:PS2_TEX_PACK)"
            $U.texNote.Text = 'Env PS2_TEX_PACK is ignored by this launcher; choose a folder above to use it.'
        } else {
            $U.texPath.Text = 'Choose an unpacked PCSX2 replacements folder (or a game serial folder containing replacements).'
            $U.texNote.Text = 'Nothing is active. Optional: you can set or clear a pack any time.'
        }
    }
}

# The screen above the saved pack: when switches.txt cannot be read the pack stays on screen, and the warning says so.
function Update-TexPackScreen {
    Update-TexPackScreenCore
    if ($State.TexPackGame) {
        $st = Read-TexturePackSwitchState $State.TexPackGame
        if ($st.State -eq 'error') {
            $why = if ($st.Error) { $st.Error } else { Get-TexturePackErrorText }
            $U.texNote.Text = $U.texNote.Text + "`r`n" + "switches.txt cannot be read now ($why): the saved pack is shown, but the launch asks whether to run the game without HD textures until the file can be read."
        }
    }
}

$U.texChoose.Add_Click({
    $dialog = New-Object Windows.Forms.FolderBrowserDialog
    $dialog.Description = 'Choose the PCSX2 HD texture pack folder (for example SCUS-97142\replacements)'
    $dialog.ShowNewFolderButton = $false
    if ($State.TexPack -and (Test-Path -LiteralPath $State.TexPack -PathType Container)) { $dialog.SelectedPath = $State.TexPack }
    elseif (Test-Path -LiteralPath $Root -PathType Container) { $dialog.SelectedPath = $Root }
    $picked = ''
    if ($dialog.ShowDialog($form) -eq 'OK') { $picked = $dialog.SelectedPath }
    $dialog.Dispose()
    if (-not $picked) { return }
    $form.Cursor = [Windows.Forms.Cursors]::WaitCursor
    try { $scan = Scan-TexturePack $picked } finally { $form.Cursor = [Windows.Forms.Cursors]::Default }
    if ($scan.Ok) {
        $prevPack = $State.TexPack
        $State.TexPack = $scan.Path
        $State.TexPackScan = $scan
        $State.TexPackCandidateScan = $null
        $State.TexPackCurrentValid = $true
        $State.TexPackTouched = $true
        if ($State.TexPackFrom -ne 'choose' -and $State.TexPackGame) {
            $script:LastTexturePackError = ''
            try { $saved = Set-GameTexturePack $State.TexPackGame $scan.Path }
            catch { $saved = $false; $script:LastTexturePackError = $_.Exception.Message }
            if (-not $saved) {
                $State.TexPack = $prevPack   # the saved pack stays on screen; the new one is not
                $State.TexPackTouched = $false
                $why = if ($script:LastTexturePackError) { $script:LastTexturePackError } else { Get-TexturePackErrorText }
                [void][Windows.Forms.MessageBox]::Show("The texture pack could not be saved: switches.txt could not be read or written.`n$why`n`nThe previous pack is kept.", $AppTitle, 'OK', 'Error')
            }
        }
    } else {
        $State.TexPackCandidateScan = $scan
    }
    Update-TexPackScreen
})

$U.texClear.Add_Click({
    $State.TexPackScan = $null
    $State.TexPackCandidateScan = $null
    $State.TexPackCurrentValid = $true
    $prevPack = $State.TexPack
    $State.TexPack = ''
    $State.TexPackTouched = $true
    if ($State.TexPackFrom -ne 'choose' -and $State.TexPackGame) {
        try { $saved = Set-GameTexturePack $State.TexPackGame '' }
        catch { $saved = $false; $script:LastTexturePackError = $_.Exception.Message }
        if (-not $saved) {
            $State.TexPack = $prevPack
            $State.TexPackTouched = $false
            [void][Windows.Forms.MessageBox]::Show("The change could not be saved: switches.txt could not be read or written.`n$(Get-TexturePackErrorText)`n`nThe previous pack is kept.", $AppTitle, 'OK', 'Error')
        }
    }
    Update-TexPackScreen
})

$U.texOpen.Add_Click({
    if ($State.TexPack -and (Test-Path -LiteralPath $State.TexPack -PathType Container)) {
        [void][Diagnostics.Process]::Start('explorer.exe', ('"{0}"' -f $State.TexPack))
    }
})

$U.texDone.Add_Click({
    switch ($State.TexPackFrom) {
        'choose' { Show-Screen 'choose' }
        'done' { Show-Ready $State.Game "$($State.Game) is ready. Play opens the game in its own window; close that window to stop it." }
        default { Show-Screen 'welcome' }
    }
})

# Change the extras of a game that is built already: the choose screen with its disc image and name filled in, then the extras
# screen. Building again is what puts the new extras into the game.
function Open-ExtrasFor([string]$name) {
    $game = Read-Game $name
    $image = if ($game) { $game.source } else { '' }
    if (-not $image -or -not (Test-Path -LiteralPath $image)) {
        [void][Windows.Forms.MessageBox]::Show("The disc image of '$name' is not at its old place any more:`n$image`nPut it back, or add the game again from its disc image.", $AppTitle, 'OK', 'Information')
        return
    }
    Set-Image $image
    if (-not $State.Image) { Show-Screen 'choose'; return }
    $U.name.Text = $name
    Reset-Patches
    Restore-Patches $name $image
    $State.TexPack = Get-GameTexturePack $name
    $State.TexPackTouched = $false
    $U.chooseSub.Text = "Changing the extras of ${name}: choose them, then press Build. The game is built again with them."
    Show-Screen 'patches'
}

# ---------------------------------------------------------------------------------------------------------------------
# Patches (optional): the step between choosing the image and building. Only when the player presses "Look for patches" does the
# app ask PCSX2's public patch collection for the file of this game (scripts\pnach.py fetch --json, run with the app's own
# Python). The sections of that file become tick boxes; the ticked ones go to port.sh as --pnach / --pnach-section. Details:
# docs\pnach.md and docs\app.md

function Get-ChosenKeys {
    $p = $State.Patch
    if ($p.Items.Count -eq 0) { return @($p.Chosen) }   # remembered from the last build, the file has not been read yet
    @($p.Items | Where-Object { $p.Chosen.Contains($_.Key) } | ForEach-Object { $_.Key })
}

# What the next build gets: the patch file and the ticked sections (Chosen also keeps the "whole file" box, Sections does not).
function Get-BuildPatches {
    $keys = @(Get-ChosenKeys)
    if ($keys.Count -eq 0 -or -not $State.Patch.File) { return @{ File = ''; Sections = @(); Chosen = @() } }
    @{ File = $State.Patch.File; Sections = @($keys | Where-Object { $_ -ne $WholeFile }); Chosen = $keys }
}

function Get-PatchSummary {
    $keys = @(Get-ChosenKeys)
    if ($keys.Count -gt 0) {
        $names = @($keys | ForEach-Object { (Get-ExtraKind $_ '' $false).Short })
        $text = 'Chosen: ' + ($names -join ', ') + '.'
        if ($text.Length -gt 90) { $text = '{0} extras chosen.' -f $keys.Count }
        return $text + ' They are built into the game when you press Build.'
    }
    switch ($State.Patch.Status) {
        'none' { return 'The patch collection has nothing for this game. It will be built as it is.' }
        'found' { return 'Extras exist for this game, but none is chosen. It will be built as it is.' }
    }
    'Widescreen, 60 fps, community or local .pnach patches. Nothing is downloaded until you ask.'
}

function Reset-Patches {
    if ($State.Patch -and $State.Patch.Run) { Stop-PatchRun }
    $State.Patch = New-PatchState
function New-TrophiesState {
    @{ Lua = ''; Trp = ''; Meta = ''; Ra = ''; TrpVersion = ''; Status = 'idle'; Summary = ''; Detail = ''; Error = ''; Run = $null
       RaGameId = ''; RaTitle = ''; RaCount = 0; RaPoints = 0; RaRetroPoints = 0; RaStatus = 'idle'; RaError = ''; RaLoading = $false; RaRun = $null; RaMode = ''; RaToken = ''; RaCachedToken = '' }
}
$State.Trophies = New-TrophiesState
    Clear-PatchList
}

# The choice made at the last build of this very disc image, if the patch file is still there.
function Restore-Patches([string]$name, [string]$image) {
    $game = Read-Game $name
    if (-not $game -or $game.source -ine $image -or -not $game.pnach -or $game.sections.Count -eq 0) { return }
    $file = Resolve-AppPath $game.pnach
    if (-not (Test-Path -LiteralPath $file)) { return }
    $p = $State.Patch
    $p.File = $file
    $p.Remembered = $true
    foreach ($section in $game.sections) { $p.Chosen.Add($section) }
}

# The disc image the lookup reads. pnach.py needs a plain .iso; from an archive the game's own copy is used once a build made it.
function Get-PatchImage {
    if ($State.Image -match '\.iso$') { return $State.Image }
    $name = $U.name.Text.Trim()
    if (Test-GameName $name) {
        $copy = Get-GameFile $name 'disc.iso'
        if (Test-Path -LiteralPath $copy) { return $copy }
    }
    $null
}

function Set-PatchError([string]$message, [string]$detail) {
    $p = $State.Patch
    $p.Status = 'error'
    $p.Message = $message
    $p.Detail = $detail
}

function Start-PatchRun([string]$mode, [string]$then = '', [string]$file = '') {
    $p = $State.Patch
    $image = Get-PatchImage
    $script = Join-Path $Root 'scripts\pnach.py'
    $python = Join-Path $ToolsDir 'python\python.exe'
    $targetFile = if ($file) { $file } else { $p.File }
    try {
        switch ($mode) {
            'python' {
                $helper = Join-Path $Root 'app\get-python.ps1'
                $powershell = Join-Path $env:SystemRoot 'System32\WindowsPowerShell\v1.0\powershell.exe'
                $child = Start-Child $powershell "-NoProfile -ExecutionPolicy Bypass -File `"$helper`"" $false
                $p.Message = 'Downloading a small helper program (Python, 11 MB) ...'
            }
            'fetch' {
                $child = Start-Child $python ('-I -X utf8 "{0}" fetch --json "{1}"' -f $script, $image) $false
                $p.Message = 'Asking the patch collection about this game ...'
            }
            'sections' {
                $secArgs = if ($image) { '-I -X utf8 "{0}" sections --json "{1}" "{2}"' -f $script, $targetFile, $image } else { '-I -X utf8 "{0}" sections --json "{1}"' -f $script, $targetFile }
                $child = Start-Child $python $secArgs $false
                $p.Message = 'Reading the patch file ...'
            }
        }
    }
    catch {
        Write-AppLog $_.Exception.ToString()
        Set-PatchError 'The patch lookup could not be started.' $_.Exception.Message
        Show-PatchState
        return
    }
    $p.Status = 'working'
    $p.Detail = ''
    $p.Run = @{ Mode = $mode; Then = $then; File = $targetFile; Local = [bool]$file; Child = $child; Lines = (New-Object 'Collections.Generic.List[string]'); Clock = [Diagnostics.Stopwatch]::StartNew(); ExitSeen = $null; Error = '' }
    Show-PatchState
    $patchTimer.Start()
}

function Stop-PatchRun {
    $patchTimer.Stop()
    $p = $State.Patch
    if ($p.Run) {
        Stop-Child $p.Run.Child
        $p.Run = $null
        if ($p.Status -eq 'working') { $p.Status = if ($p.Items.Count -gt 0) { 'found' } else { 'idle' }; $p.Message = '' }
    }
}

function Start-PatchLookup {
    $p = $State.Patch
    if ($p.Run) { return }
    if (-not (Get-PatchImage)) {
        Set-PatchError 'This disc image is not a plain .iso file.' 'Looking for patches needs a plain .iso file. Unpack or convert the image to an .iso, or choose a local .pnach file instead.'
        Show-PatchState
        return
    }
    if (Test-AppPython) { Start-PatchRun 'fetch' } else { Start-PatchRun 'python' 'fetch' }
}

function Start-PatchFile([string]$path) {
    $p = $State.Patch
    if ($p.Run) { return }
    if (-not $path -or -not (Test-Path -LiteralPath $path -PathType Leaf)) {
        Set-PatchError 'The patch file could not be found.' $path
        Show-PatchState
        return
    }
    if (Test-AppPython) { Start-PatchRun 'sections' '' $path } else { Start-PatchRun 'python' 'sections' $path }
}

function Select-LocalPatchFile {
    if ($State.Patch.Run) { return }
    $dialog = New-Object Windows.Forms.OpenFileDialog
    $dialog.Title = 'Choose a PCSX2 patch file (.pnach)'
    $dialog.Filter = 'PCSX2 patch files (*.pnach)|*.pnach|All files (*.*)|*.*'
    $dialog.CheckFileExists = $true
    $initDir = ''
    if ($State.Patch.File -and (Test-Path -LiteralPath $State.Patch.File)) {
        $initDir = [IO.Path]::GetDirectoryName($State.Patch.File)
    } elseif (Test-Path -LiteralPath (Join-Path $Root 'isos\patches')) {
        $initDir = Join-Path $Root 'isos\patches'
    } elseif ($State.Image -and (Test-Path -LiteralPath $State.Image)) {
        $initDir = [IO.Path]::GetDirectoryName($State.Image)
    }
    if ($initDir -and (Test-Path -LiteralPath $initDir)) { $dialog.InitialDirectory = $initDir }
    if ($dialog.ShowDialog($form) -eq 'OK') { Start-PatchFile $dialog.FileName }
    $dialog.Dispose()
}

function Update-PatchRun {
    $p = $State.Patch
    $run = $p.Run
    if ($null -eq $run) { $patchTimer.Stop(); return }
    $lines = Read-ChildOutput $run.Child
    $before = $p.Message
    foreach ($line in $lines) {
        if ($run.Mode -eq 'python') {
            if ($line -match '^@app download (\d+) (\d+)$') { $p.Message = 'Downloading a small helper program (Python): {0:0} of {1:0} MB' -f ([double]$Matches[1] / 1MB), ([double]$Matches[2] / 1MB) }
            elseif ($line -match '^  (checksum ok|unpacking)') { $p.Message = 'Unpacking the helper program ...' }
            elseif ($line -match '^ERROR: (.*)$') { $run.Error = $Matches[1] }
        }
        $run.Lines.Add($line)
    }
    if ($run.Child.Process.HasExited) {
        if ($null -eq $run.ExitSeen) { $run.ExitSeen = [DateTime]::Now }
        elseif ($lines.Count -eq 0 -or ([DateTime]::Now - $run.ExitSeen).TotalSeconds -gt 3) { Complete-PatchRun; return }
    }
    elseif ($run.Clock.Elapsed.TotalSeconds -gt $(if ($run.Mode -eq 'python') { 900 } else { 120 })) {
        Stop-PatchRun
        Set-PatchError 'The lookup took too long.' 'Please check your internet connection and press the button again.'
        Show-PatchState
        return
    }
    if ($p.Message -ne $before) { Show-PatchState }
}

function Complete-PatchRun {
    $p = $State.Patch
    $run = $p.Run
    $code = $run.Child.Process.ExitCode
    Stop-Child $run.Child
    $p.Run = $null
    $patchTimer.Stop()
    if ($run.Mode -eq 'python') {
        if ($code -ne 0 -or -not (Test-AppPython)) {
            Set-PatchError 'The helper program could not be downloaded.' 'Please check your internet connection and press the button again.'
        } else {
            Start-PatchRun $run.Then '' $(if ($run.Local) { $run.File } else { '' })
            return
        }
        Show-PatchState
        return
    }
    $answer = $null
    foreach ($line in $run.Lines) {
        if ($line.TrimStart().StartsWith('{')) { try { $answer = $line | ConvertFrom-Json } catch { } }
    }
    if ($null -eq $answer) {
        $last = @($run.Lines | Where-Object { $_.Trim() } | Select-Object -Last 2) -join ' '
        Set-PatchError 'The lookup did not work.' "The log of the lookup says: $last"
    }
    elseif ($answer.status -eq 'ok') {
        if ($run.Mode -eq 'fetch') { $p.Remembered = $false; $p.Local = $false }   # a fresh answer from the collection, not the choice kept from the last build
        elseif ($run.Local) { $p.Remembered = $false; $p.Local = $true }
        Set-PatchInfo $answer
    }
    elseif ($answer.status -eq 'none') {
        $p.Status = 'none'
        if ([string]$answer.message -like 'PCSX2 has patches for*') {
            $p.Message = 'No patches for this version of the game.'
            $p.Detail = [string]$answer.message
        } else {
            $p.Message = 'No patches for this game.'
            $p.Detail = 'PCSX2''s collection has no patch file for this disc. That is normal: not every game has one. Press Done and build the game as it is.'
        }
    }
    else {
        $message = [string]$answer.message
        if ($message -like 'cannot reach*') {
            Set-PatchError 'The patch collection could not be reached.' 'Is this PC online? Connect to the internet and press the button again. (The game can be built without patches.)'
        } else {
            $errTitle = if ($run.Mode -eq 'sections') { 'The patch file could not be read.' } else { 'The patches could not be fetched.' }
            Set-PatchError $errTitle $message
        }
    }
    Show-PatchState
}

# pnach.py said ok: show the sections of the file as tick boxes. Ticks of an earlier choice stay when the section still exists.
function Set-PatchInfo($answer) {
    $p = $State.Patch
    $newFile = [string]$answer.file
    $changedFile = ($p.File -and $newFile -and ($p.File -ine $newFile))
    $p.File = $newFile
    $p.Title = ''
    $titleProp = $answer.PSObject.Properties['title']
    if ($titleProp -and $titleProp.Value) { $p.Title = ([string]$titleProp.Value) -replace '\s+\S+_[0-9A-Fa-f]{8}$', '' }
    $p.Warning = [string](Get-Prop $answer 'warning' '')
    $items = @()
    foreach ($section in @($answer.sections)) { $items += [pscustomobject]@{ Key = [string]$section.name; S = $section } }
    $p.Always = $null
    if ($items.Count -eq 0 -and $answer.always) { $items += [pscustomobject]@{ Key = $WholeFile; S = $answer.always } }
    elseif ($answer.always) { $p.Always = $answer.always }
    $p.Items = $items
    if ($changedFile -and -not $p.Remembered) { $p.Chosen.Clear() }
    $keys = @($items | ForEach-Object { $_.Key })
    foreach ($old in @($p.Chosen)) { if ($keys -notcontains $old) { [void]$p.Chosen.Remove($old) } }
    $p.Status = 'found'
    $p.Message = ''
    $p.Detail = ''
    Build-PatchList
}

function Format-PatchProblem($problem) {
    $n = [int]$problem.count
    $text = [string]$problem.text
    switch ([string]$problem.kind) {
        'conditional' {
            if ($n -eq 1) { return '1 change depends on a condition that cannot be checked here, so it is always switched on.' }
            return "$n changes depend on conditions that cannot be checked here, so they are always switched on."
        }
        'memory' {
            if ($n -eq 1) { return "1 change points outside the PS2's memory and is skipped." }
            return "$n changes point outside the PS2's memory and are skipped."
        }
        'extended' {
            if ($n -eq 1) { return '1 special code is not supported and is skipped.' }
            return "$n special codes are not supported and are skipped."
        }
        'malformed' {
            if ($n -eq 1) { return '1 line could not be read and is skipped.' }
            return "$n lines could not be read and are skipped."
        }
    }
    if ($text -like 'IOP*') {
        if ($n -eq 1) { return "1 change is for the PS2's second processor (IOP), which is not supported." }
        return "$n changes are for the PS2's second processor (IOP), which is not supported."
    }
    if ($n -eq 1) { return "1 change is of a kind that is not supported ($text)." }
    "$n changes are of a kind that is not supported ($text)."
}

function Get-Prop($obj, [string]$name, $default = '') {
    if ($null -eq $obj) { return $default }
    $prop = $obj.PSObject.Properties[$name]
    if ($prop -and $null -ne $prop.Value) { return $prop.Value }
    $default
}

# How well one extra fits this game, from what pnach.py reports (lines, usable, problems, writes): a chip and a sentence.
function Get-PatchFit($section) {
    $lines = [int](Get-Prop $section 'lines' 0)
    $usable = [int](Get-Prop $section 'usable' $lines)
    $problems = @(Get-Prop $section 'problems' @())
    $outside = [int](Get-Prop (Get-Prop $section 'writes' $null) 'outside' 0)
    if ($lines -eq 0) { return @{ Chip = 'Empty'; Tone = 2; Text = 'This part of the file has no changes in it, so it does nothing.' } }
    $chip = 'Works here'
    $tone = 1
    $parts = @()
    if ($problems.Count -gt 0) {
        $chip = if ($usable -le 0) { 'Cannot be used' } else { 'Partly works' }
        $tone = 2
        $parts += ('{0} of its {1} changes can be used here.' -f $usable, $lines)
        foreach ($problem in $problems) { $parts += (Format-PatchProblem $problem) }
    }
    if ($outside -gt 0) {
        if ($tone -eq 1) { $chip = 'May show no effect'; $tone = 2 }
        $parts += 'Part of it changes code or data that the game loads later from the disc, so it may show no effect.'
    }
    if ($parts.Count -eq 0) { $parts += $(if ($lines -eq 1) { 'Its one change can be used here.' } else { "All $lines of its changes can be used here." }) }
    @{ Chip = $chip; Tone = $tone; Text = ($parts -join ' ') }
}

function Clear-PatchList {
    foreach ($old in @($U.patchList.Controls)) { $U.patchList.Controls.Remove($old); $old.Dispose() }
    $U.patchList.Visible = $false
}

function Set-PatchTicked([string]$key, [bool]$on) {
    $chosen = $State.Patch.Chosen
    if ($on -and -not $chosen.Contains($key)) { $chosen.Add($key) }
    elseif (-not $on) { [void]$chosen.Remove($key) }
    $U.patchSummary.Text = Get-PatchSummary
    Update-PatchFooter
}

function Measure-Height([string]$text, $font, [int]$widthPx) {
    $flags = [Windows.Forms.TextFormatFlags]::WordBreak -bor [Windows.Forms.TextFormatFlags]::NoPrefix
    [Windows.Forms.TextRenderer]::MeasureText($text, $font, (New-Object Drawing.Size(($widthPx - (S 8)), 0)), $flags).Height + (S 4)
}

function Add-WrappedLabel($parent, [string]$name, [string]$text, [int]$x, [int]$y, [int]$widthPx, $font, $color) {
    $label = New-Object Windows.Forms.Label
    $label.Name = $name
    $label.AutoSize = $false
    $label.UseMnemonic = $false
    $label.Text = $text
    $label.Font = $font
    $label.ForeColor = $color
    $label.BackColor = [Drawing.Color]::Transparent
    $label.Location = New-Object Drawing.Point($x, $y)
    $label.Size = New-Object Drawing.Size($widthPx, (Measure-Height $text $font $widthPx))
    $parent.Controls.Add($label)
    $label
}

# One card per extra: a switch with its plain title, what it does, what to watch for, how well it fits this game, and the name the
# patch has in PCSX2's collection.
function Build-PatchList {
    Clear-PatchList
    $p = $State.Patch
    if ($p.Items.Count -eq 0) { return }
    $panel = $U.patchList
    $panel.SuspendLayout()
    $outer = $panel.ClientSize.Width - [Windows.Forms.SystemInformation]::VerticalScrollBarWidth
    $cardX = S 6
    $cardW = $outer - (S 12)
    $textX = S 75
    $textW = $cardW - $textX - (S 16)
    $y = S 6
    $index = 0
    foreach ($item in $p.Items) {
        $index++
        $section = $item.S
        $kind = Get-ExtraKind $item.Key ([string](Get-Prop $section 'description' '')) ([bool](Get-Prop $section 'widescreen' $false))
        $fit = Get-PatchFit $section
        $card = New-Object Ps2Ui.Glass
        $card.Name = "PatchCard-$index"
        $card.Location = New-Object Drawing.Point($cardX, $y)
        $chip = New-Object Ps2Ui.Chip
        $chip.Name = "PatchFit-$index"
        $chip.Text = $fit.Chip
        $chip.Tone = $fit.Tone
        $chip.Font = New-Font 9 $true
        $chip.Fit()
        $chip.Location = New-Object Drawing.Point(($cardW - $chip.Width - (S 14)), (S 13))
        $box = New-Object Ps2Ui.Toggle
        $box.Name = "Patch-$index"
        $box.Text = $kind.Title
        $box.AccessibleName = $kind.Title
        $box.Tag = $item.Key
        $box.Font = New-Font 12 $true
        $box.Location = New-Object Drawing.Point((S 14), (S 8))
        $box.Size = New-Object Drawing.Size(($cardW - (S 28) - $chip.Width - (S 8)), (S 34))
        $box.Checked = $p.Chosen.Contains($item.Key)
        $box.Add_CheckedChanged({ param($sender, $e) Set-PatchTicked ([string]$sender.Tag) $sender.Checked })
        $card.Controls.Add($box)
        $card.Controls.Add($chip)
        $cy = S 46
        $does = Add-WrappedLabel $card "PatchAbout-$index" $kind.Does $textX $cy $textW (New-Font 10.5) $C.Ink
        $does.Cursor = [Windows.Forms.Cursors]::Hand
        $does.Add_Click({ param($sender, $e) $sender.Parent.Controls | Where-Object { $_ -is [Ps2Ui.Toggle] } | ForEach-Object { $_.Checked = -not $_.Checked } })
        $cy += $does.Height
        if ($kind.Careful) {
            $label = Add-WrappedLabel $card "PatchCareful-$index" ('Good to know: ' + $kind.Careful) $textX $cy $textW (New-Font 10) $C.Warn
            $cy += $label.Height
        }
        $color = if ($fit.Tone -eq 1) { $C.Good } else { $C.Warn }
        $label = Add-WrappedLabel $card "PatchNote-$index" $fit.Text $textX $cy $textW (New-Font 10) $color
        $cy += $label.Height
        if ($item.Key -ne $WholeFile) {
            $meta = "Patch name: $($item.Key)."
            $author = [string](Get-Prop $section 'author' '')
            if ($author) { $meta += " By $author." }
            $description = [string](Get-Prop $section 'description' '')
            if (@('wide', 'fps', 'skip', 'cheat') -contains $kind.Kind -and $description) { $meta += " Its note: $description" }
            $label = Add-WrappedLabel $card "PatchMeta-$index" $meta $textX $cy $textW (New-Font 9) $C.Muted
            $cy += $label.Height
        }
        $card.Size = New-Object Drawing.Size($cardW, ($cy + (S 10)))
        $panel.Controls.Add($card)
        $y += $card.Height + (S 8)
    }
    $panel.ResumeLayout()
    $panel.Visible = $true
    try { [void][Ps2App.Theme]::SetWindowTheme($panel.Handle, 'DarkMode_Explorer', $null) } catch { }
}

function Update-PatchScreen {
    $U.patchGame.Text = 'For "{0}". This step is optional: you can skip it.' -f $U.name.Text.Trim()
    Show-PatchState
    $p = $State.Patch
    if ($p.Remembered -and $p.Items.Count -eq 0 -and -not $p.Run -and (Test-AppPython)) { Start-PatchRun 'sections' }
}

# The line under the list and the label of the big button: what is switched on right now.
function Update-PatchFooter {
    $p = $State.Patch
    $keys = @(Get-ChosenKeys)
    if ($p.Status -eq 'working') {
        $U.patchNote.Text = ''
        $U.patchesDone.Text = 'Stop and go back'
        return
    }
    if ($keys.Count -gt 0) {
        $names = @($keys | ForEach-Object { (Get-ExtraKind $_ '' $false).Short })
        $text = ($names -join ', ')
        if ($text.Length -gt 70) { $text = '{0} extras' -f $keys.Count }
        $U.patchNote.Text = "Switched on: $text. They are built into the game when you press Build on the previous screen."
        $U.patchesDone.Text = $(if ($keys.Count -eq 1) { 'Use this extra' } else { "Use $($keys.Count) extras" })
    } else {
        $U.patchNote.Text = 'Nothing is switched on. The game is built as it is.'
        $U.patchesDone.Text = 'Skip extras'
    }
}

function Show-PatchState {
    $p = $State.Patch
    $working = ($p.Status -eq 'working')
    $found = ($p.Status -eq 'found' -and $p.Items.Count -gt 0)
    Set-ButtonEnabled $U.lookup (-not $working)
    Set-ButtonEnabled $U.browsePatch (-not $working)
    $U.patchStatus.ForeColor = if ($p.Status -eq 'error') { $C.Danger } else { $C.Ink }
    $intro = "Extras are small patches from the PCSX2 community or your own local .pnach files. They change how a game looks or plays, for example:`r`n    Widescreen: a 16:9 picture for a wide monitor.`r`n    60 fps: smoother movement (some games then run too fast).`r`n    Skipping videos, camera and picture fixes, cheats.`r`n`r`nHow it works: look for patches online or choose a local .pnach file, switch on the extras you want, then press Build. Extras are built into the game, so changing them later means building it again.`r`n`r`nThe online button asks PCSX2's free patch collection on GitHub whether it has a file for your game. Only the game's ID number is sent; the game itself never leaves this PC. Nothing is sent before you press it."
    if (-not (Test-AppPython)) { $intro += ' The first time, a small helper program (Python, 11 MB) is downloaded too.' }
    $status = ''
    $detail = ''
    switch ($p.Status) {
        'working' { $status = $p.Message }
        'found' {
            if ($p.Items.Count -eq 0) {
                $status = 'The patch file has nothing to switch on.'
                $intro = if ($p.Local) { 'The chosen .pnach file has no parts that can be switched on.' } else { 'The patch collection has a file for this game, but it has no parts that can be switched on.' }
            }
            else {
                $count = $p.Items.Count
                $what = if ($count -eq 1) { '1 extra' } else { "$count extras" }
                $for = if ($p.Title) { " for $($p.Title)" } else { ' for this game' }
                $leaf = if ($p.File) { [IO.Path]::GetFileName($p.File) } else { '' }
                if ($p.Remembered) { $status = "Your $what from last time$for." }
                elseif ($p.Local -and $leaf) { $status = "Loaded $what from $leaf." }
                else { $status = "Found $what$for." }
                $detailParts = @()
                if ($p.Warning) { $detailParts += ($p.Warning -replace '^warning:\s*', 'Warning: ') + '.' }
                if ($p.Local) {
                    $detailParts += 'Switch on what you want. If the game acts up, build it again without them.'
                    if (-not (Get-PatchImage)) { $detailParts += 'Fit against the disc will be checked when you build.' }
                } else {
                    $detailParts += 'Switch on what you want. They come from the PCSX2 community: most work here, none is guaranteed. If the game acts up, build it again without them.'
                }
                if ($p.Always) {
                    $count = [int]$p.Always.lines
                    $detailParts += $(if ($count -eq 1) { 'The file also has 1 change that always applies when you use any of its extras.' } else { "The file also has $count changes that always apply when you use any of its extras." })
                }
                $detail = ($detailParts -join ' ')
            }
        }
        'none' { $status = $p.Message; $intro = $p.Detail }
        'error' { $status = $p.Message; $intro = $p.Detail }
    }
    $U.patchStatus.Text = $status
    $U.patchDetail.Text = $detail
    $U.patchDetail.ForeColor = if ($p.Warning) { $C.Warn } else { $C.Muted }
    $U.patchIntro.Text = $intro
    if ($found) {
        if ($U.patchMode -ne 'list') {
            $U.patchMode = 'list'
            $U.patchIntro.Visible = $false
            $U.patchDetail.Visible = $true
            $U.patchStatus.Visible = $true
            $U.patchStatus.Location = New-Point 16 8; $U.patchStatus.Size = New-Size 526 26
            $U.patchDetail.Location = New-Point 16 34; $U.patchDetail.Width = S 526
            $U.lookup.Kind = 0; $U.lookup.Text = 'Look online'; $U.lookup.AccessibleName = 'Look online'
            $U.lookup.Location = New-Point 554 10; $U.lookup.Size = New-Size 150 36
            $U.lookup.Font = New-Font 11 $false
            $U.lookup.Invalidate()
            $U.browsePatch.Kind = 0; $U.browsePatch.Text = 'Choose file...'; $U.browsePatch.AccessibleName = 'Choose .pnach file'
            $U.browsePatch.Location = New-Point 554 52; $U.browsePatch.Size = New-Size 150 36
            $U.browsePatch.Font = New-Font 11 $false
            $U.browsePatch.Invalidate()
        }
        $detailH = [Math]::Max((S 54), (Measure-Height $detail $U.patchDetail.Font $U.patchDetail.Width))
        $U.patchDetail.Height = $detailH
        $U.patchCard.Height = [Math]::Max((S 98), (S 34) + $detailH + (S 10))
    } else {
        # The intro grows with its text; the buttons and the answer sit under it.
        $U.patchMode = 'intro'
        $U.patchIntro.Visible = $true
        $U.patchDetail.Visible = $false
        $U.patchIntro.Height = Measure-Height $intro $U.patchIntro.Font $U.patchIntro.Width
        $below = $U.patchIntro.Bottom + (S 8)
        $U.lookup.Kind = 1; $U.lookup.Text = 'Look for extras for this game'; $U.lookup.AccessibleName = $U.lookup.Text
        $U.lookup.Location = New-Object Drawing.Point((S 16), $below); $U.lookup.Size = New-Size 330 46
        $U.lookup.Font = New-Font 13 $true
        $U.browsePatch.Kind = 0; $U.browsePatch.Text = 'Choose .pnach file...'; $U.browsePatch.AccessibleName = 'Choose a local .pnach file'
        $U.browsePatch.Location = New-Object Drawing.Point((S 358), $below); $U.browsePatch.Size = New-Size 220 46
        $U.browsePatch.Font = New-Font 13 $false
        if ($status) {
            $statusY = $below + (S 54)
            $U.patchStatus.Visible = $true
            $U.patchStatus.Location = New-Object Drawing.Point((S 16), $statusY)
            $U.patchStatus.Width = S 688
            $U.patchStatus.Height = Measure-Height $status $U.patchStatus.Font $U.patchStatus.Width
            $U.patchCard.Height = $U.patchStatus.Bottom + (S 14)
        } else {
            $U.patchStatus.Visible = $false
            $U.patchCard.Height = $below + (S 46) + (S 14)
        }
        $U.lookup.Invalidate()
        $U.browsePatch.Invalidate()
    }
    $U.patchList.Visible = $found
    if ($found) {
        $U.patchList.Top = $U.patchCard.Bottom + (S 10)
        $U.patchList.Height = (S 496) - $U.patchList.Top
    }
    $U.patchSummary.Text = Get-PatchSummary
    Update-PatchFooter
}

$patchTimer = New-Object Windows.Forms.Timer
$patchTimer.Interval = 200
$patchTimer.Add_Tick({ try { Update-PatchRun } catch { $patchTimer.Stop(); Write-AppLog $_.Exception.ToString(); Stop-PatchRun; Set-PatchError 'The app hit a problem.' $_.Exception.Message; Show-PatchState } })

$U.lookup.Add_Click({ Start-PatchLookup })
$U.browsePatch.Add_Click({ Select-LocalPatchFile })
$U.patchesDone.Add_Click({ Stop-PatchRun; Show-Screen $(if ($State.SubReturn) { $State.SubReturn } else { 'choose' }) })

# ---------------------------------------------------------------------------------------------------------------------
# Build

$StepText = @{
    1 = @('Reading the disc image', 'Checking that the file is a PS2 disc.')
    2 = @('Finding the game''s program', 'Reading which program starts the game.')
    3 = @('Translating the game', 'The game''s code is turned into code for this PC. Big games take a while.')
    4 = @('Testing the game to find missing parts', 'The game is started without a window to find code the first pass missed. Each round can take a minute or more.')
    5 = @('Preparing the game''s vector programs', 'Almost there.')
    6 = @('Building the game', 'Putting the pieces together into a program.')
}
# Where each port.sh step sits on the bar (percent of the port stage) and how fast it creeps toward its end (seconds).
$StepRange = @{ 1 = @(0, 2, 5); 2 = @(2, 4, 5); 3 = @(4, 18, 60); 4 = @(18, 76, 240); 5 = @(76, 78, 5); 6 = @(78, 100, 60) }
# The same when the disc came from a .chd file: step 1 is the unpack and gets a share of the bar that follows its percent.
$ChdStepRange = @{ 1 = @(0, 20, 5); 2 = @(20, 21, 5); 3 = @(21, 31, 60); 4 = @(31, 79, 240); 5 = @(79, 81, 5); 6 = @(81, 100, 60) }
# Make it faster runs port.sh with --no-explore: no testing round, so the bar and the words are different.
$FasterText = @{
    1 = @('Getting ready', 'Checking the disc image.')
    2 = @('Getting ready', 'Reading which program starts the game.')
    3 = @('Translating the game again', 'This is quick: the earlier work is reused.')
    4 = @('Translating the game again', 'This is quick: the earlier work is reused.')
    5 = @('Preparing the new vector programs', 'These are the parts of the game that you played for the first time.')
    6 = @('Building the game', 'Putting the pieces together into a program.')
}
$FasterRange = @{ 1 = @(0, 3, 3); 2 = @(3, 6, 3); 3 = @(6, 40, 10); 4 = @(40, 40, 1); 5 = @(40, 55, 4); 6 = @(55, 100, 15) }
function Get-StepText($b, [int]$step) { if ($b.Faster) { $FasterText[$step] } else { $StepText[$step] } }

function Set-Status([string]$status, [string]$detail) {
    if ($U.status.Text -ne $status) { $U.status.Text = $status }
    if ($U.detail.Text -ne $detail) { $U.detail.Text = $detail }
}

function Add-LogLine($b, [string]$line) { $b.Pending.Add($line) }

function Flush-Log($b) {
    if ($b.Pending.Count -eq 0) { return }
    $text = Hide-Home (($b.Pending -join "`r`n") + "`r`n")   # whole lines only, so a home folder is never cut in two
    $b.Pending.Clear()
    try { [IO.File]::AppendAllText($b.LogFile, $text, (New-Object Text.UTF8Encoding($false))) } catch { }
    if ($U.log.TextLength -gt 200000) { $U.log.Text = $U.log.Text.Substring($U.log.TextLength - 100000) }   # the file keeps everything
    $U.log.AppendText($text)
}

# $patch is given only for Make it faster: the patch choice the game was built with (Start-Faster reads it from app.json).
# $batch is given only for Build my games again after an update: @{ Index; Total; First } (First = also prepare the translator tools).
function Start-Build([string]$name, [string]$image, [bool]$faster = $false, $patch = $null, $batch = $null, [string]$texPack = '', $trophies = $null) {
    if (-not $faster) {
        $patch = Get-BuildPatches
        if (-not $texPack) { $texPack = $State.TexPack }
        if (-not $trophies) { $trophies = @{ Lua = $State.Trophies.Lua; Trp = $State.Trophies.Trp; Meta = $State.Trophies.Meta; Ra = $State.Trophies.Ra } }
    } elseif (-not $texPack) {
        $texPack = Get-GameTexturePack $name
    }
    if (-not $trophies) { $trophies = @{ Lua = ''; Trp = ''; Meta = ''; Ra = '' } }
    $tpTouched = (-not $faster) -and $State.TexPackTouched
    $b = @{ Name = $name; Image = $image; Plan = @(); Index = -1; Pending = (New-Object 'Collections.Generic.List[string]'); Clock = [Diagnostics.Stopwatch]::StartNew()
            LogFile = (Get-GameFile $name 'build.log'); Child = $null; Bar = 0.0; Tail = New-Object 'Collections.Generic.List[string]'; Error = ''; Failed = $false; Step = 0
            Patch = $patch; Wide = $false; Faster = $faster; Batch = $batch; Pack = $null; TexPack = $texPack; TexPackTouched = $tpTouched; Trophies = $trophies }
    New-Item -ItemType Directory -Force -Path (Join-Path $GamesDir $name) | Out-Null
    if ($b.Trophies -and $b.Trophies.Ra -and (Test-Path -LiteralPath $b.Trophies.Ra)) {
        $raSrcDir = Split-Path -Parent $b.Trophies.Ra
        $raDstDir = Join-Path (Join-Path $GamesDir $name) 'trophy-assets'
        if ([IO.Path]::GetFullPath($raSrcDir).TrimEnd('\') -ine [IO.Path]::GetFullPath($raDstDir).TrimEnd('\')) {
            New-Item -ItemType Directory -Force -Path $raDstDir | Out-Null
            Get-ChildItem -LiteralPath $raSrcDir | ForEach-Object { Copy-Item -LiteralPath $_.FullName -Destination $raDstDir -Recurse -Force }
            $b.Trophies.Ra = Join-Path $raDstDir 'ra_set.json'
        }
    }
    [IO.File]::WriteAllText($b.LogFile, '', (New-Object Text.UTF8Encoding($false)))
    $State.Build = $b
    $U.log.Clear()
    $U.buildTitle.Text = if ($batch) { "Building again ($($batch.Index) of $($batch.Total)): $name" } elseif ($faster) { "Making it faster: $name" } else { "Building: $name" }
    $U.cancel.Text = 'Cancel'
    $U.tip.Text = if ($faster) { 'This takes a short while. You can leave this window open and use your PC for other things.' } else { 'This can take a while. You can leave this window open and use your PC for other things. Please do not shut the PC down.' }
    $U.bar.Value = 0
    $U.percent.Text = '0 %'
    $U.elapsed.Text = ''
    $U.log.Visible = $false
    $U.tip.Visible = $true
    $U.details.Text = 'Show details'
    $U.bar.Visible = $true; $U.elapsed.Visible = $true; $U.percent.Visible = $true
    $U.status.ForeColor = $C.Ink
    $U.status.Height = S 58
    $U.detail.Top = S 74
    $U.detail.Height = S 44
    $U.buildCard.Height = S 206
    $U.buildExtras.Visible = $true
    $U.buildExtras.Text = Get-BuildExtrasText $b
    Set-LogPlace
    Set-Status 'Getting ready' ''
    $U.cancel.Visible = $true; $U.retry.Visible = $false; $U.buildBack.Visible = $false; $U.buildReport.Visible = $false
    Show-Screen 'build'

    $drive = [IO.Path]::GetPathRoot($Root)
    if (-not $faster -and $drive -and -not $drive.StartsWith('\\')) {
        $free = (New-Object IO.DriveInfo($drive)).AvailableFreeSpace
        $need = 3GB
        $unpackNote = ''
        # a .chd is unpacked into games\<name>\disc.iso, the full size of the disc, and that file stays
        if ($image -match '\.chd$' -and -not (Test-Path -LiteralPath (Get-GameFile $name 'disc.iso'))) {
            $ci = Get-ChdInfo $image
            if (-not $ci.Error) { $need += $ci.Size; $unpackNote = " (the build tools, and the unpacked disc image of $(Format-Size $ci.Size))" }
        }
        if ($free -lt $need) {
            Set-BuildFailed $b "There is not enough free disk space on drive $drive ($(Format-Size $free) free, about $(Format-Size $need) needed$unpackNote). Free some space and try again."
            return
        }
    }
    $tc = Get-ToolchainState
    $b.Tools = @{ Missing = @($tc.Missing); Total = [double]$tc.Bytes; Done = 0.0; Cur = 0.0; Current = $null; Short = '' }
    if ($tc.Missing.Count -gt 0 -or -not $tc.HasEnv) { $b.Plan += @{ Id = 'tools'; Weight = 30 } }
    if ((Test-SetupNeeded) -or $b.Plan.Count -gt 0 -or ($batch -and $batch.First)) { $b.Plan += @{ Id = 'setup'; Weight = 12 } }
    $b.Plan += @{ Id = 'port'; Weight = 58 }
    $sum = 0.0
    foreach ($s in $b.Plan) { $sum += $s.Weight }
    $base = 0.0
    foreach ($s in $b.Plan) { $s.Base = $base / $sum * 100; $s.Span = $s.Weight / $sum * 100; $base += $s.Weight }

    # Make it faster keeps app.json as it is until the new program is there, so a game stays playable if it fails.
    $tpRel = if ($b.TexPack) { Get-RootRelative $b.TexPack } else { '' }
    $tlRel = if ($b.Trophies -and $b.Trophies.Lua) { Get-RootRelative $b.Trophies.Lua } else { '' }
    $ttRel = if ($b.Trophies -and $b.Trophies.Trp) { Get-RootRelative $b.Trophies.Trp } else { '' }
    $tmRel = if ($b.Trophies -and $b.Trophies.Meta) { Get-RootRelative $b.Trophies.Meta } else { '' }
    $trRel = if ($b.Trophies -and $b.Trophies.Ra) { Get-RootRelative $b.Trophies.Ra } else { '' }
    if (-not $faster) { Write-Game @{ name = $name; source = $image; pnach = (Get-RootRelative $b.Patch.File); sections = @($b.Patch.Chosen); tex_pack = $tpRel; trophy_lua = $tlRel; trophy_trp = $ttRel; trophy_meta = $tmRel; trophy_ra = $trRel } }
    Start-Stage 0
    $timer.Start()
}

function Start-Stage([int]$index) {
    $b = $State.Build
    $b.Index = $index
    $stage = $b.Plan[$index]
    $b.Stage = $stage
    $b.StageClock = [Diagnostics.Stopwatch]::StartNew()
    $b.Chd = $false; $b.ChdPct = 0; $b.Step = 0; $b.Round = 0; $b.Testing = 0; $b.TestMax = 8; $b.TestSeen = $false; $b.TestClock = [Diagnostics.Stopwatch]::StartNew(); $b.LastLine = [DateTime]::Now; $b.F = 0.0; $b.ExitSeen = $null; $b.Error = ''; $b.Phase = 0; $b.Ninja = $null; $b.NinjaAt = [DateTime]::MinValue; $b.Copied = 0.0; $b.CopySizes = @{}
    $bash = Join-Path $ToolsDir 'mingit\usr\bin\bash.exe'
    switch ($stage.Id) {
        'tools' {
            Add-LogLine $b '--- Downloading the build tools ---'
            Set-Status 'Downloading build tools' "About $ToolsDownloadMb MB, once."
            $script = Join-Path $Root 'scripts\portable.ps1'
            $powershell = Join-Path $env:SystemRoot 'System32\WindowsPowerShell\v1.0\powershell.exe'
            $b.Child = Start-Child $powershell "-NoProfile -ExecutionPolicy Bypass -File `"$script`" -ForApp" $false
        }
        'setup' {
            Add-LogLine $b '--- Preparing the libraries and translator tools ---'
            Set-Status 'Preparing the translator tools' 'Fetching the graphics and window libraries and building the translator.'
            $b.Child = Start-Child $bash ('"{0}" --native-only' -f (ConvertTo-PosixPath (Join-Path $Root 'scripts\setup.sh'))) $true
        }
        'packrunner' {
            Add-LogLine $b '--- Making the portable program ---'
            Set-Status 'Preparing the portable program' 'The game program is made once more so that it needs no other file. This is done once for each game.'
            $b.Child = Start-Child $bash ('"{0}" {1}' -f (ConvertTo-PosixPath (Join-Path $Root 'scripts\pack_runner.sh')), $b.Name) $true
        }
        'packextract' {
            Add-LogLine $b '--- Copying the files off the disc image ---'
            Set-Status 'Copying the files off the disc image' 'They go into a temporary folder that is deleted again when the file is made.'
            Remove-PackFiles $b.Name
            $b.Child = Start-Child (Join-Path $ToolsDir 'python\python.exe') ('-X utf8 -I "{0}" extract "{1}" "{2}"' -f (Join-Path $Root 'scripts\extract_disc.py'), $b.Pack.Disc, (Get-GameFile $b.Name 'disc_files')) $true
        }
        'packbundle' {
            Add-LogLine $b '--- Packing the portable game ---'
            Set-Status 'Packing the portable game' ('The game and its disc go into ' + [IO.Path]::GetFileName($b.Pack.Out) + '.')
            $b.Pack.Writing = $true
            $bundleArgs = '-X utf8 -I "{0}" bundle --game {1} --os windows --binary "{2}" --out "{3}"' -f (Join-Path $Root 'scripts\extract_disc.py'), $b.Name, $b.Pack.Runner, $b.Pack.Out
            if ($b.Pack.TexPack) { $bundleArgs += ' --tex-pack ' + (ConvertTo-Arg $b.Pack.TexPack) }
            if ($b.Pack.Patches) { $bundleArgs += ' --patches ' + (ConvertTo-Arg $b.Pack.Patches) }
            if ($b.Pack.PatchedElf) { $bundleArgs += ' --patched-elf ' + (ConvertTo-Arg $b.Pack.PatchedElf) }
            if ($b.Pack.Widescreen) { $bundleArgs += ' --widescreen' }
            if ($b.Pack.TrophyAssets) { $bundleArgs += ' --trophy-assets ' + (ConvertTo-Arg $b.Pack.TrophyAssets) }
            $b.Child = Start-Child (Join-Path $ToolsDir 'python\python.exe') $bundleArgs $true
        }
        'port' {
            Add-LogLine $b $(if ($b.Faster) { '--- Making the game faster ---' } else { '--- Building the game ---' })
            Set-Status (Get-StepText $b 1)[0] 'Getting started.'
            $portArguments = '"{0}" "{1}" "{2}" --native-only' -f (ConvertTo-PosixPath (Join-Path $Root 'scripts\port.sh')), $b.Name, (ConvertTo-PosixPath $b.Image)
            # The patch file and every ticked section, exactly as docs\pnach.md describes them. ConvertTo-Arg quotes names with spaces,
            # quotes or other special characters so that they reach port.sh unchanged.
            if ($b.Patch.File) {
                $portArguments += ' --pnach ' + (ConvertTo-Arg (ConvertTo-PosixPath $b.Patch.File))
                foreach ($section in $b.Patch.Sections) { $portArguments += ' --pnach-section ' + (ConvertTo-Arg $section) }
            }
            if ($b.Trophies -and $b.Trophies.Ra) {
                $portArguments += ' --trophy-ra ' + (ConvertTo-Arg (ConvertTo-PosixPath $b.Trophies.Ra))
            } elseif ($b.Trophies -and $b.Trophies.Lua) {
                $portArguments += ' --trophy-lua ' + (ConvertTo-Arg (ConvertTo-PosixPath $b.Trophies.Lua))
                if ($b.Trophies.Trp) { $portArguments += ' --trophy-trp ' + (ConvertTo-Arg (ConvertTo-PosixPath $b.Trophies.Trp)) }
                if ($b.Trophies.Meta) { $portArguments += ' --trophy-meta ' + (ConvertTo-Arg (ConvertTo-PosixPath $b.Trophies.Meta)) }
            }
            # Make it faster: the same build without the testing rounds. Step 5 compiles every vector program that ps2run recorded in
            # games\<name>\vu1; the patch options above are the ones the game was built with, port.sh applies them again.
            if ($b.Faster) { $portArguments += ' --no-explore' }
            Add-LogLine $b ('command: bash ' + $portArguments)
            $b.Child = Start-Child $bash $portArguments $true
        }
    }
}

function Read-BuildLine($b, [string]$raw) {
    $line = $raw.TrimEnd()
    if ($line -eq '') { return }
    $b.LastLine = [DateTime]::Now   # the "last sign of life" under the bar
    switch ($b.Stage.Id) {
        'tools' {
            $t = $b.Tools
            if ($line -match '^@app download (\d+) (\d+)$') { $t.Cur = [double]$Matches[1]; return }
            if ($line -match '^\[(\d+)/(\d+)\] (.+) : (.+)$' -and $line -notmatch ': already there$') {
                $title = $Matches[3]
                $t.Current = $t.Missing | Where-Object { $_.Title -eq $title } | Select-Object -First 1
                $t.Cur = 0.0
                $t.Short = ($title -replace ' \(.*$', '' -replace ':.*$', '')
                Set-Status 'Downloading build tools' $t.Short
            }
            elseif ($line -match '^  checksum ok') { Set-Status 'Unpacking build tools' $t.Short }
            elseif ($line -match '^  (unpacking|setting up)') { Set-Status 'Unpacking build tools' $t.Short }
            elseif ($line -match '^  done in ') { if ($t.Current) { $t.Done += $t.Current.Size }; $t.Cur = 0.0; $t.Current = $null }
            elseif ($line -match '^Checking that every tool starts') { Set-Status 'Checking the build tools' '' }
            elseif ($line -match '^ERROR: (.*)$') { $b.Error = $Matches[1] }
        }
        'setup' {
            if ($line -match '^\s*(%\s+Total|Dload\s|\d+\s+[\d.]+[kMGT]?\s+\d+\s)') { return }   # curl's progress meter
            if ($line -match '^== fetching wgpu') { $b.Phase = 1; Set-Status 'Downloading the graphics library' 'wgpu-native, about 15 MB.' }
            elseif ($line -match '^== fetching SDL2') { $b.Phase = 2; Set-Status 'Downloading the window library' 'SDL2, about 14 MB.' }
            elseif ($line -match '^\[(\d+)/(\d+)\]') {
                $b.Phase = 3; $b.F = [Math]::Max($b.F, 0.4 + 0.58 * [double]$Matches[1] / [double]$Matches[2])
                Set-Status 'Building the translator tools' ("Step {0} of {1}." -f $Matches[1], $Matches[2])
            }
            elseif ($line -match '^== ready') { $b.F = 1.0 }
        }
        'packrunner' {
            if ($line -match '^== runner ready') { $b.F = 1.0 }
        }
        'packextract' {
            if ($line -match '^\[ps2-disc-toolkit\] (\d+)/(\d+) files') { $b.F = [Math]::Max($b.F, [double]$Matches[1] / [Math]::Max(1.0, [double]$Matches[2])) }
        }
        'packbundle' {
            # extract_disc.py bundle packs the disc's files smaller and says how far it is about every 2 %
            if ($line -match '^\[ps2-bundler\] packing the disc data: (\d+) %') {
                $b.F = [Math]::Max($b.F, 0.97 * [int]$Matches[1] / 100.0)
                Set-Status 'Packing the portable game' ('The game''s disc is packed smaller as it goes in: {0} % done. A big game takes a few minutes.' -f $Matches[1])
            }
            elseif ($line -match '^\[ps2-bundler\] the pack is 4 GiB or more') { Set-Status 'Packing the portable game' 'The game is bigger than 4 GB packed, so it becomes two files (.exe and .ps2pack).' }
        }
        'port' {
            if ($line -match '^== \[(\d)/6\]') {
                $b.Step = [int]$Matches[1]; $b.StepClock = [Diagnostics.Stopwatch]::StartNew()
                $text = Get-StepText $b $b.Step
                Set-Status $text[0] $text[1]
            }
            elseif ($line -match '^Unpacking the \.chd disc image: (\d+) %') {
                # the unpack of a .chd file: its own stretch of the bar (step 1 is longer then), in plain words
                $b.Chd = $true; $b.ChdPct = [int]$Matches[1]
                Set-Status 'Unpacking the disc image' ('The .chd file is turned into a normal disc image: {0} % done. A big disc takes several minutes.' -f $b.ChdPct)
            }
            elseif ($line -match '^Unpacking the \.chd disc image') { $b.Chd = $true; Set-Status 'Unpacking the disc image' 'The .chd file is turned into a normal disc image. A big disc takes several minutes.' }
            elseif ($line -match '^round (\d+):') { $b.Round = [int]$Matches[1]; $b.Testing = 0 }
            elseif ($line -match '^\[port\] testing round (\d+) of at most (\d+)') {
                $b.Testing = [int]$Matches[1]; $b.TestMax = [Math]::Max(1, [int]$Matches[2]); $b.TestSeen = $true; $b.TestClock = [Diagnostics.Stopwatch]::StartNew()
            }
            elseif ($line -match '^Play it natively:.* --widescreen( |$)') { $b.Wide = $true }   # a ticked section is made for a 16:9 screen
        }
    }
    Add-LogLine $b $line
    $b.Tail.Add($line)
    if ($b.Tail.Count -gt 40) { $b.Tail.RemoveAt(0) }
}

# Testing rounds on the bar (fraction of step 4): round 1 to 4 end at 1/2, 3/4, 7/8 and 15/16 as always; rounds 5 and on share the last
# stretch up to 99 %, so a long game does not look frozen. Never the end: step 5 and 6 still follow.
function Get-RoundCeiling([int]$round, [int]$max) {
    if ($round -le 0) { return 0.0 }
    if ($round -le 4) { return 1 - [Math]::Pow(0.5, $round) }
    0.9375 + 0.0525 * [Math]::Min(1.0, ($round - 4) / [Math]::Max(1.0, $max - 4))
}

# Step 4 while a round runs: from the end of the last round toward the end of this one, slower and slower (about 90 s). Without the
# "testing round" line (an older port.sh) it is the time-based creep of before.
function Get-ExploreFraction($b, [double]$timeG) {
    $floor = Get-RoundCeiling $b.Round $b.TestMax
    if (-not $b.TestSeen) { return [Math]::Max($timeG, $floor) }
    if ($b.Testing -le 0) { return $floor }
    $top = Get-RoundCeiling $b.Testing $b.TestMax
    $floor + ($top - $floor) * (1 - [Math]::Exp(-$b.TestClock.Elapsed.TotalSeconds / 90))
}

# Seconds since the build last showed a sign of life: a line on its output, and while a testing round runs (port.sh is silent then)
# also the game's own log and the folder of its pictures.
function Get-LastSign($b) {
    $t = $b.LastLine
    if ($b.Step -eq 4 -and $b.Testing -gt 0) {
        $dir = Join-Path $GamesDir $b.Name
        foreach ($path in @((Join-Path $dir 'explore.log'), (Join-Path $dir 'shots'))) {
            try { $i = Get-Item -LiteralPath $path -ErrorAction Stop; if ($i.LastWriteTime -gt $t) { $t = $i.LastWriteTime } } catch { }
        }
    }
    [Math]::Max(0.0, ([DateTime]::Now - $t).TotalSeconds)
}

function Format-Ago([double]$seconds) {
    if ($seconds -lt 60) { return '{0} s ago' -f [int]$seconds }
    '{0} min {1} s ago' -f [int][Math]::Floor($seconds / 60), [int]($seconds % 60)
}

# The bar: where we are on the whole plan, never going back.
function Update-Progress($b) {
    $stage = $b.Stage
    $f = 0.0
    $seconds = $b.StageClock.Elapsed.TotalSeconds
    switch ($stage.Id) {
        'tools' {
            $t = $b.Tools
            $f = if ($t.Total -gt 0) { ($t.Done + $t.Cur) / $t.Total } else { 0.3 }
            if ($t.Current) { $detail = '{0}: {1:0} of {2:0} MB' -f $t.Short, ($t.Cur / 1MB), ($t.Current.Size / 1MB); if ($U.status.Text -like 'Downloading*') { Set-Status 'Downloading build tools' $detail } }
        }
        'setup' {
            $creep = 0.4 * (1 - [Math]::Exp(-$seconds / 40))
            $f = [Math]::Max($b.F, [Math]::Max($creep, @(0, 0.05, 0.25, 0.4)[$b.Phase]))
        }
        'packrunner' {
            $f = [Math]::Max($b.F, 1 - [Math]::Exp(-$seconds / 120))
            if (([DateTime]::Now - $b.NinjaAt).TotalSeconds -ge 1) {
                $b.NinjaAt = [DateTime]::Now
                $b.Ninja = Get-NinjaProgress (Join-Path $Root "build\pack-$($b.Name)\ninja.log")
                if ($b.Ninja) { $b.LastLine = [DateTime]::Now }
            }
            if ($b.Ninja -and $b.Ninja.M -gt 0) {
                $f = [Math]::Max($f, [double]$b.Ninja.N / $b.Ninja.M)
                Set-Status 'Compiling the portable program' ('Compiling file {0} of {1}. This is done once for each game.' -f $b.Ninja.N, $b.Ninja.M)
            }
        }
        'packextract' {
            # the bytes copied so far against the disc's size (looked at once a second), so the bar moves with the copying and does not
            # jump at its end; the slow creep is only for the start, before the first big file grows
            $f = [Math]::Max($b.F, 0.9 * (1 - [Math]::Exp(-$seconds / 60)))
            if (([DateTime]::Now - $b.NinjaAt).TotalSeconds -ge 1) {
                $b.NinjaAt = [DateTime]::Now
                $copied = 0.0
                # A folder listing gives a file that is still being written an old size until it is closed (God of War II's bar stood
                # still for 18 s while its 4 GB file was copied). Asking the file itself gives its real size, so each
                # file is asked when it is new and while it grew in the last 5 s; a finished file keeps its last size.
                $now = [DateTime]::Now
                try {
                    foreach ($file in (New-Object IO.DirectoryInfo((Get-GameFile $b.Name 'disc_files'))).EnumerateFiles('*', 'AllDirectories')) {
                        $s = $b.CopySizes[$file.FullName]
                        if (-not $s -or ($now - $s.T).TotalSeconds -lt 5) {
                            $real = (New-Object IO.FileInfo($file.FullName)).Length
                            if (-not $s) { $s = @{ L = $real; T = $now }; $b.CopySizes[$file.FullName] = $s }
                            elseif ($real -ne $s.L) { $s.L = $real; $s.T = $now }
                        }
                        $copied += [Math]::Max($s.L, $file.Length)
                    }
                } catch { }
                $b.Copied = $copied
            }
            if ($b.Copied -gt 0) { $f = [Math]::Max($f, [Math]::Min(0.98, $b.Copied / [Math]::Max(1.0, [double]$b.Pack.Expect - 70MB))) }
        }
        'packbundle' {
            # the bundler's "packing ... %" lines (Add-ChildLine); before the first one a slow creep
            $f = [Math]::Max($b.F, [Math]::Min(0.03, $seconds / 600))
        }
        'port' {
            if ($b.Step -ge 1) {
                $r = if ($b.Faster) { $FasterRange[$b.Step] } elseif ($b.Chd) { $ChdStepRange[$b.Step] } else { $StepRange[$b.Step] }
                $stepSeconds = $b.StepClock.Elapsed.TotalSeconds
                $g = 1 - [Math]::Exp(-$stepSeconds / $r[2])
                if ($b.Chd -and $b.Step -eq 1) { $g = [Math]::Min(0.97, $b.ChdPct / 100.0) }
                if ($b.Step -eq 4) { $g = Get-ExploreFraction $b $g }
                if ($b.Step -eq 4 -or $b.Step -eq 6) {
                    if (([DateTime]::Now - $b.NinjaAt).TotalSeconds -ge 1) {
                        $b.NinjaAt = [DateTime]::Now
                        $game = Get-NinjaProgress (Join-Path $Root "build\native-$($b.Name)\ninja.log")
                        $kind = 'game'
                        $runtime = @(Get-ChildItem -LiteralPath (Join-Path $Root 'build') -Directory -Filter 'runtime-native-*' -ErrorAction SilentlyContinue |
                            ForEach-Object { Get-NinjaProgress (Join-Path $_.FullName 'ninja.log') } | Where-Object { $_ })
                        if ($runtime.Count -gt 0) { $b.Ninja = $runtime[0]; $kind = 'runtime' } elseif ($game) { $b.Ninja = $game } else { $b.Ninja = $null }
                        if ($b.Ninja) { $b.Ninja.Kind = $kind; $b.LastLine = [DateTime]::Now }   # the compiler's log moved: a sign of life, too
                    }
                    if ($b.Ninja -and $b.Ninja.N -gt 0 -and $b.Ninja.M -gt 0) {
                        if ($b.Step -eq 4) { $g = [Math]::Max($g, 0.45 * $b.Ninja.N / $b.Ninja.M) }
                        if ($b.Ninja.Kind -eq 'runtime') { Set-Status 'Building the PS2 runtime' ('Compiling file {0} of {1}. This is done once and reused by every game.' -f $b.Ninja.N, $b.Ninja.M) }
                        else { Set-Status 'Compiling the translated game' ('Compiling file {0} of {1}.' -f $b.Ninja.N, $b.Ninja.M) }
                    } elseif ($b.Step -eq 4 -and $b.Testing -gt 0) {
                        # which round runs, and whether the build is alive: a slow round is not a hang
                        Set-Status ('Testing the game: round {0} of at most {1}' -f $b.Testing, $b.TestMax) 'The game is started without a window to find code the first pass missed. Each round can take a minute or more, big games much longer.'
                    } elseif ($b.Step -eq 4 -and $b.Round -gt 0) {
                        Set-Status $StepText[4][0] ("Round $($b.Round) is done. Each round can take a minute or more.")
                    } elseif ($U.status.Text -like 'Compiling*' -or $U.status.Text -like 'Building the PS2*') {
                        $text = Get-StepText $b $b.Step
                        Set-Status $text[0] $text[1]
                    }
                }
                $inner = $r[0] + ($r[1] - $r[0]) * [Math]::Min($g, $(if ($b.Step -eq 4 -and $b.TestSeen) { 0.99 } else { 0.97 }))
                $f = $inner / 100
            }
        }
    }
    $value = $stage.Base + $stage.Span * [Math]::Min($f, 0.98)
    $b.Bar = [Math]::Max($b.Bar, $value)
    $U.bar.Value = [int][Math]::Min(1000, $b.Bar * 10)
    $U.percent.Text = '{0} %' -f [int]$b.Bar
    $U.elapsed.Text = 'Time so far: ' + (Format-Time $b.Clock.Elapsed.TotalSeconds)
    if ($stage.Id -eq 'port' -and $b.Step -ge 1) { $U.elapsed.Text += '     Last sign of life: ' + (Format-Ago (Get-LastSign $b)) }
}

function Update-Build {
    $b = $State.Build
    if ($null -eq $b -or $null -eq $b.Child) { return }
    $lines = Read-ChildOutput $b.Child
    foreach ($line in $lines) { Read-BuildLine $b $line }
    Flush-Log $b
    if ($b.Child.Process.HasExited) {
        if ($null -eq $b.ExitSeen) { $b.ExitSeen = [DateTime]::Now }
        elseif ($lines.Count -eq 0 -or ([DateTime]::Now - $b.ExitSeen).TotalSeconds -gt 3) { Complete-Stage $b; return }
    }
    Update-Progress $b
}

function Complete-Stage($b) {
    $code = $b.Child.Process.ExitCode
    Stop-Child $b.Child
    $b.Child = $null
    if ($code -ne 0) {
        Add-LogLine $b "[the step ended with exit code $code]"
        Flush-Log $b
        Set-BuildFailed $b (Get-FailureMessage $b)
        return
    }
    if ($b.Index + 1 -lt $b.Plan.Count) { Start-Stage ($b.Index + 1); return }
    Complete-Build $b
}

# A download that keeps failing (GitHub's servers are slow in some countries): the way out by hand, docs/fetch-retry.md.
# The scripts retry by themselves; the hint shows only when the log says a download failed.
function Get-DownloadHint($b) {
    if (-not $b.ContainsKey('Stage') -or @('tools', 'setup') -notcontains $b.Stage.Id) { return '' }
    if (($b.Tail -join "`n") -notmatch 'download failed|Could not reach|download of .* stopped') { return '' }
    'Still failing? Open the link from Show details in a browser, save the file into ' + (Join-Path $Root 'downloads') + ', then press Try again.' + "`n"
}

function Get-FailureMessage($b) {
    $tail = ($b.Tail -join "`n")
    if ($b.Pack) {
        switch ($b.Stage.Id) {
            'packrunner' { return 'The portable program could not be made. The log (Show details) has the details.' }
            'packextract' { return 'The files could not be copied off the disc image. Is there enough free disk space, and is the image still where it was?' }
            default { return 'The portable game could not be written. Is there enough free space in the folder you chose?' }
        }
    }
    switch ($b.Stage.Id) {
        'tools' {
            if ($b.Error -match 'SHA-256') { return 'A downloaded file failed its checksum test and was thrown away. Please try again. If it keeps failing, a proxy or virus scanner may be changing the download.' }
            if ($b.Error -match 'free disk space') { return 'There is not enough free disk space for the build tools. Free some space and try again.' }
            return 'The build tools could not be downloaded. Please check your internet connection and try again; the download continues where it stopped.'
        }
        'setup' { return 'The libraries or translator tools could not be prepared. If your internet connection was down, try again.' }
    }
    if ($tail -match 'No space left|Errno 28|WinError 112') { return 'There is not enough free disk space to unpack the .chd file. Free some space and try again.' }
    if ($tail -match 'chd\.py: ([^\r\n]+)') { return 'The .chd file could not be unpacked: ' + $Matches[1].Trim().TrimEnd('.') + '.' }
    if ($tail -match 'not an ISO 9660 image') { return 'This file is not a PS2 disc image. It has to be an .iso made from the DVD.' }
    if ($tail -match 'no \.iso, \.bin or \.img inside the archive') { return 'There is no disc image (.iso or .bin) inside that archive.' }
    if ($tail -match 'cue sheet names') { return 'The .cue file names a .bin file that is not in the same folder.' }
    if ($tail -match '7z not found') { return 'A .7z file needs the free program 7-Zip (7-zip.org). Install it, or unpack the .iso yourself.' }
    if ($tail -match 'This is a PlayStation 1 disc') { return 'This is a PlayStation 1 disc. Only PlayStation 2 games can be built.' }
    if ($tail -match 'the disc has no SYSTEM\.CNF') { return 'This is not a PS2 game disc (it has no SYSTEM.CNF file), or the disc image is damaged.' }
    if ($tail -match 'BOOT2') { return 'This disc has no PS2 game program that the app can start. Is it a PS2 game disc?' }
    if ($tail -match 'crashes the compiler even at its lowest setting') { return 'The build tools'' compiler crashed on one part of this game and could not get past it, even with less optimisation. Please send the build log (Show details has it) when you report it.' }
    switch ($b.Step) {
        1 { return 'The disc image could not be read. Is it a complete .iso file made from a PS2 DVD?' }
        2 { return 'The disc has no program the app can start. Is it a PS2 game disc?' }
        3 { return 'The game''s program could not be translated. It may not be supported yet, or the disc image is damaged.' }
        4 { return 'The game could not be tested. It may not be supported yet.' }
        5 { return 'The game''s vector programs could not be prepared. It may not be supported yet.' }
        6 { return 'The game could not be built. It may not be supported yet.' }
    }
    'The build stopped before it really started. The log has the details.'
}

function Set-BuildFailed($b, [string]$message) {
    $timer.Stop()
    if ($b.Child) { Stop-Child $b.Child; $b.Child = $null }
    if ($b.Pack) { Clear-PackLeftovers $b }
    # Build my games again: one game that does not build does not stop the others (a failure of the tools does).
    if ($b.Batch -and $b.ContainsKey('Stage') -and $b.Stage.Id -eq 'port') {
        $b.Failed = $true
        Flush-Log $b
        Complete-Rebuild $b 'failed' $message
        return
    }
    $State.Build = $b
    $b.Failed = $true
    $U.buildTitle.Text = if ($b.Pack) { 'Making the file stopped' } else { 'The build stopped' }
    $U.status.ForeColor = $C.Danger
    $U.status.Text = $message
    $U.status.Height = S 84
    $U.detail.Top = S 100
    $hint = Get-DownloadHint $b
    $more = if ($hint) { 36 } else { 0 }   # room for the extra lines
    $U.detail.Height = S (110 + $more)
    $U.buildCard.Height = S (232 + $more)
    $U.buildExtras.Visible = $false
    Set-LogPlace
    $extra = if ($b.Error) { "$($b.Error)`n" } else { '' }
    $advice = if ($b.Pack) { 'Press Try again, or Back to return to your game.' } elseif ($b.Batch) { 'Press Try again to go on with your games, or Back.' } else { 'Press Try again, or Back to choose another disc image or other extras.' }
    $U.detail.Text = "${extra}${hint}${advice}`nThe full log is saved here (Show details has it too):`n$($b.LogFile)"
    $U.bar.Visible = $false; $U.elapsed.Visible = $false; $U.percent.Visible = $false; $U.tip.Visible = $false
    $U.cancel.Visible = $false; $U.retry.Visible = $true; $U.buildBack.Visible = $true
    $U.buildReport.Visible = -not $b.Pack
    Flush-Log $b
    Show-Screen 'build'
}

function Complete-Build($b) {
    if ($b.Pack) { Complete-Pack $b; return }
    $timer.Stop()
    $name = $b.Name
    $exe = Join-Path $Root "build\native-$name\ps2run.exe"
    if (-not (Test-Path -LiteralPath $exe)) {
        Set-BuildFailed $b 'The build finished, but the game program was not made. The log has the details.'
        return
    }
    # The same program and disc as port.sh's closing "Play it natively" line.
    $program = ''
    $cnf = Get-GameFile $name 'disc\SYSTEM.CNF'
    if (Test-Path -LiteralPath $cnf) {
        foreach ($line in Get-Content -LiteralPath $cnf) { if ($line -match '^\s*BOOT2\s*=\s*.*\\([^\\;]+);') { $program = $Matches[1]; break } }
    }
    $elf = Get-GameFile $name 'core.elf'
    if (-not (Test-Path -LiteralPath $elf)) { $elf = Get-GameFile $name "disc\$program" }
    $iso = Get-GameFile $name 'disc.iso'
    if (-not (Test-Path -LiteralPath $iso)) { $iso = $b.Image }   # port.sh could not link it: it plays from where it was
    if (-not $program -or -not (Test-Path -LiteralPath $elf)) {
        Set-BuildFailed $b 'The build finished, but the game''s start file was not found. The log has the details.'
        return
    }
    # With patches port.sh translated a patched copy of the program (games\<name>\patched) and wrote the data patches the runner
    # applies while the game runs to games\<name>\patches.txt; the game has to be started with both (see Get-PlayCommand).
    $patchList = ''
    if ($b.Patch.File) {
        $patched = Get-GameFile $name ('patched\' + [IO.Path]::GetFileName($elf))
        $patchList = Get-GameFile $name 'patches.txt'
        if (-not (Test-Path -LiteralPath $patched) -or -not (Test-Path -LiteralPath $patchList)) {
            Set-BuildFailed $b 'The build finished, but the patched game program was not found. The log has the details.'
            return
        }
        $elf = $patched
    }
    # Make it faster may have been given the game's own disc.iso, not the image the player chose: app.json keeps the image they chose.
    $source = $b.Image
    $took = [string][int]$b.Clock.Elapsed.TotalSeconds
    $old = if ($b.Faster) { Read-Game $name } else { $null }
    if ($b.Faster) { if ($old -and $old.source) { $source = $old.source }; if ($old) { $took = $old.took } }
    $tpVal = $b.TexPack
    if ($b.Faster -and -not $tpVal -and $old -and $old.tex_pack) { $tpVal = $old.tex_pack }
    $tpRel = if ($tpVal) { Get-RootRelative (Resolve-AppPath $tpVal) } else { '' }
    $packSaved = $true
    if ($tpRel) { $packSaved = Sync-TexturePackSwitch $name (Resolve-AppPath $tpRel) }
    elseif ($b.TexPackTouched) { $packSaved = Sync-TexturePackSwitch $name '' }
    $packWarning = ''
    $tpStored = $tpRel
    if (-not $packSaved) {
        # the game is built, but the runtime setting is not: say so instead of leaving the launcher and the game to disagree
        $packWarning = " The HD texture setting was not saved: switches.txt could not be read or written."
        if (Get-Command Write-AppLog -ErrorAction SilentlyContinue) { Write-AppLog "switches.txt write failed for '$name': $(Get-TexturePackErrorText)" }
        # the record must not claim the pack either: keep the one that was saved before
        $tpStored = if ($old -and $old.tex_pack) { $old.tex_pack } else { '' }
        try { $prev = Read-Game $name -Strict; if ($prev -and $prev.tex_pack) { $tpStored = $prev.tex_pack } }
        catch { if (Get-Command Write-AppLog -ErrorAction SilentlyContinue) { Write-AppLog "app.json for '$name' cannot be read: $($_.Exception.Message)" } }
    }
    $tlVal = if ($b.Trophies -and $b.Trophies.Lua) { $b.Trophies.Lua } elseif ($b.Faster -and $old -and $old.trophy_lua) { $old.trophy_lua } else { '' }
    $ttVal = if ($b.Trophies -and $b.Trophies.Trp) { $b.Trophies.Trp } elseif ($b.Faster -and $old -and $old.trophy_trp) { $old.trophy_trp } else { '' }
    $tmVal = if ($b.Trophies -and $b.Trophies.Meta) { $b.Trophies.Meta } elseif ($b.Faster -and $old -and $old.trophy_meta) { $old.trophy_meta } else { '' }
    $trVal = if ($b.Trophies -and $b.Trophies.Ra) { $b.Trophies.Ra } elseif ($b.Faster -and $old -and $old.trophy_ra) { $old.trophy_ra } else { '' }
    $tlRel = if ($tlVal) { Get-RootRelative (Resolve-AppPath $tlVal) } else { '' }
    $ttRel = if ($ttVal) { Get-RootRelative (Resolve-AppPath $ttVal) } else { '' }
    $tmRel = if ($tmVal) { Get-RootRelative (Resolve-AppPath $tmVal) } else { '' }
    $trRel = if ($trVal) { Get-RootRelative (Resolve-AppPath $trVal) } else { '' }
    Write-Game @{ name = $name; source = $source; built = (Get-Date).ToString('s'); took = $took; elf = (Get-RootRelative $elf); iso = (Get-RootRelative $iso)
                  pnach = (Get-RootRelative $b.Patch.File); sections = @($b.Patch.Chosen); patches = (Get-RootRelative $patchList); widescreen = $(if ($b.Wide) { '1' } else { '' }); tex_pack = $tpStored; trophy_lua = $tlRel; trophy_trp = $ttRel; trophy_meta = $tmRel; trophy_ra = $trRel }
    if ($b.Batch) { Complete-Rebuild $b 'done' $packWarning; return }
    $State.Game = $name
    try { [Media.SystemSounds]::Asterisk.Play() } catch { }
    $lead = if ($b.Faster) { "$name is faster now." } else { "$name is built." }
    $lead += $packWarning
    Show-Ready $name "$lead Play opens the game in its own window; close that window to stop it."
}

# The Done screen of a built game, the screen with Play: after a build, after Make it faster, and back from a Make it faster that
# was cancelled or failed.
function Show-Ready([string]$name, [string]$text) {
    $State.Game = $name
    $game = Read-Game $name
    $U.doneName.Text = $name
    $U.doneText.Text = $text
    $U.doneResult.Text = ''
    foreach ($old in @($U.doneCard.Controls | Where-Object { $_.Name -like 'doneChip-*' -or $_.Name -eq 'doneNoExtras' })) { $U.doneCard.Controls.Remove($old); $old.Dispose() }
    $labels = @(Get-ExtraLabels $game)
    $took = if ($game) { Format-Took $game.took } else { '' }
    $again = if ($took) { " (the last build took $took)" } else { '' }
    if ($labels.Count -gt 0) {
        Add-ExtraChips $U.doneCard $labels (S 140) 99 700 'doneChip'
        $U.doneHint.Text = "To change the extras, the game is built again$again. Texture pack takes effect immediately with no rebuild."
    } else {
        [void](Add-Label $U.doneCard 'doneNoExtras' 'none (built as it is)' 140 98 400 26 (New-Font 10.5) $C.Muted 'MiddleLeft')
        $U.doneHint.Text = "For widescreen or 60 fps, press Change extras$again. For HD textures, press Texture pack (no rebuild)."
    }
    Show-Screen 'done'
}

$timer = New-Object Windows.Forms.Timer
$timer.Interval = 250
$timer.Add_Tick({ try { Update-Build } catch { $timer.Stop(); Write-AppLog $_.Exception.ToString(); if ($State.Build) { Set-BuildFailed $State.Build "The app hit a problem: $($_.Exception.Message)" } } })

$U.build.Add_Click({
    $name = $U.name.Text.Trim()
    if ($State.Image -and -not (Get-NameProblem $name $State.Image)) {
        if (@(Get-ChosenKeys).Count -gt 0 -and -not (Test-Path -LiteralPath $State.Patch.File)) {
            [void][Windows.Forms.MessageBox]::Show('The patch file chosen for this game is not there any more. Open Patches and look for it again, or build the game without patches.', $AppTitle, 'OK', 'Information')
            Reset-Patches
            Update-ChooseState
            return
        }
        $State.Name = $name
        Start-Build $name $State.Image
    }
})
# The log sits under the card, wherever the card ends (it is taller when a build has failed).
function Set-LogPlace {
    $U.log.Top = $U.buildCard.Bottom + (S 12)
    $U.log.Height = (S 498) - $U.log.Top
    $U.tip.Top = $U.buildCard.Bottom + (S 14)
}

function Get-BuildExtrasText($b) {
    $keys = @($b.Patch.Chosen)
    if ($keys.Count -eq 0) { return 'Extras: none. The game is built as it is.' }
    $names = @($keys | ForEach-Object { (Get-ExtraKind $_ '' $false).Short })
    'Extras built in: ' + ($names -join ', ')
}

$U.details.Add_Click({
    $show = -not $U.log.Visible
    $U.log.Visible = $show
    $U.tip.Visible = (-not $show) -and -not ($State.Build -and $State.Build.Failed)
    $U.details.Text = if ($show) { 'Hide details' } else { 'Show details' }
    if ($show) { $U.log.SelectionStart = $U.log.TextLength; $U.log.ScrollToCaret() }
})
$U.cancel.Add_Click({
    $isPack = [bool]($State.Build -and $State.Build.Pack)
    $question = if ($isPack) { 'Stop making the file? The game here is not changed.' } else { 'Stop the build? What was already done is kept, so the next build continues from there.' }
    $answer = [Windows.Forms.MessageBox]::Show($question, $AppTitle, 'YesNo', 'Question')
    if ($answer -eq 'Yes' -and $State.Build) {
        $timer.Stop()
        Stop-Child $State.Build.Child
        if ($isPack) {
            $packed = $State.Build
            $State.Build = $null
            Clear-PackLeftovers $packed
            Show-Ready $packed.Name "$($packed.Name) is as it was before. Play opens the game in its own window; close that window to stop it."
            return
        }
        $faster = $State.Build.Faster
        $name = $State.Build.Name
        $wasBatch = [bool]$State.Build.Batch
        $State.Build = $null
        if ($wasBatch) { $State.Batch = $null; Show-Screen 'welcome' }
        elseif ($faster) { Show-Ready $name "$name is as it was before. Play opens the game in its own window; close that window to stop it." }
        else { Show-Screen 'choose' }
    }
})
$U.retry.Add_Click({
    if ($State.Build -and $State.Build.Pack) { Start-PackRun $State.Build.Pack.Name $State.Build.Pack.Folder }
    elseif ($State.Build -and $State.Build.Batch) { Start-RebuildAll }
    elseif ($State.Build -and $State.Build.Faster) { Start-Faster $State.Build.Name }
    elseif ($State.Name -and $State.Image) { Start-Build $State.Name $State.Image }
})
$U.buildBack.Add_Click({
    $b = $State.Build
    $State.Build = $null
    if ($b -and $b.Pack) { Show-Ready $b.Name "$($b.Name) is as it was before. Play opens the game in its own window; close that window to stop it." }
    elseif ($b -and $b.Batch) { $State.Batch = $null; Show-Screen 'welcome' }
    elseif ($b -and $b.Faster) { Show-Ready $b.Name "$($b.Name) is as it was before. Play opens the game in its own window; close that window to stop it." }
    else { Show-Screen 'choose' }
})

# ---------------------------------------------------------------------------------------------------------------------
# Send a report. The report is built from the game's folder (app\report.ps1), shown in full, and sent to the
# project's report inbox only when the player presses Send (app\report-send.ps1). Nothing opens a browser or a mail program.

# The games a report can be about: game folders with something to report (app.json, a build log or a game log), the newest first.
function Get-ReportGames {
    $found = @()
    if (Test-Path -LiteralPath $GamesDir) {
        foreach ($dir in Get-ChildItem -LiteralPath $GamesDir -Directory -ErrorAction SilentlyContinue) {
            if (-not (Test-GameName $dir.Name)) { continue }
            $times = @()
            foreach ($file in 'app.json', 'build.log') {
                $path = Join-Path $dir.FullName $file
                if (Test-Path -LiteralPath $path) { $times += (Get-Item -LiteralPath $path).LastWriteTime }
            }
            $logs = Join-Path $dir.FullName 'logs'
            if (Test-Path -LiteralPath $logs) {
                $newest = Get-ChildItem -LiteralPath $logs -Filter 'ps2run_*.log' -File -ErrorAction SilentlyContinue | Sort-Object LastWriteTime -Descending | Select-Object -First 1
                if ($newest) { $times += $newest.LastWriteTime }
            }
            if ($times.Count) { $found += [pscustomobject]@{ Name = $dir.Name; Last = ($times | Sort-Object -Descending | Select-Object -First 1) } }
        }
    }
    @($found | Sort-Object Last -Descending | ForEach-Object { $_.Name })
}

function Show-ReportScreen([string]$name) {
    $games = @(Get-ReportGames)
    if ($games.Count -eq 0) {
        [void][Windows.Forms.MessageBox]::Show('There is nothing to report yet: no game was built or played with this app.', $AppTitle, 'OK', 'Information')
        return
    }
    if (-not $name -or $games -notcontains $name) { $name = $games[0] }
    $State.ReportFrom = if ($P['build'].Visible) { 'build' } elseif ($P['done'].Visible) { 'done' } else { 'welcome' }
    $State.ReportFilling = $true
    $U.reportGame.Items.Clear()
    foreach ($g in $games) { [void]$U.reportGame.Items.Add($g) }
    $U.reportGame.SelectedItem = $name
    $U.reportGame.Enabled = $games.Count -gt 1
    $State.ReportFilling = $false
    $U.reportNote.Text = ''
    $U.reportNote.ReadOnly = $false
    $U.reportHint.Visible = $true
    Update-ReportText
    Show-Screen 'report'
}

# A short fingerprint of a report's text: the same report (same game, same logs) is sent only once per app start.
function Get-ReportKey([string]$text) {
    $sha = [Security.Cryptography.SHA1]::Create()
    try { [BitConverter]::ToString($sha.ComputeHash([Text.Encoding]::UTF8.GetBytes($text))) } finally { $sha.Dispose() }
}

function Update-ReportText {
    $name = [string]$U.reportGame.SelectedItem
    $U.reportResult.Text = ''
    $State.Report = $null
    $form.Cursor = [Windows.Forms.Cursors]::WaitCursor
    try {
        if (-not $State.ReportSystem) { $State.ReportSystem = Get-ReportSystem }   # Windows, processor, graphics card: read once
        $State.Report = New-ProblemReport (Join-Path $GamesDir $name) $Root ($State.ReportSystem.Clone())
        $U.reportBox.Text = [Text.RegularExpressions.Regex]::Replace($State.Report.Text, '(?<!\r)\n', "`r`n")
        $U.reportBox.SelectionStart = 0
        $U.reportBox.ScrollToCaret()
        Write-AppLog "report shown for the game $name ($($State.Report.Text.Length) characters)"
    } catch {
        $U.reportBox.Text = "The report could not be made: $($_.Exception.Message)"
        Write-AppLog $_.Exception.ToString()
    } finally { $form.Cursor = [Windows.Forms.Cursors]::Default }
    $U.reportSend.Text = 'Send'
    $ok = [bool]$State.Report
    if ($ok) {
        $sent = $State.ReportSent[(Get-ReportKey $State.Report.Text)]
        if ($sent) {
            $ok = $false
            $U.reportSend.Text = 'Sent'
            Set-ReportResult "This report was sent already. Your report number is $sent." $C.Good
        }
    }
    Set-ButtonEnabled $U.reportSend ($ok -and -not $State.ReportJob)
}

function Set-ReportResult([string]$text, $color) {
    $U.reportResult.ForeColor = $color
    $U.reportResult.Text = $text
}

# Send: the report as the box shows it, plus the note, to the report inbox in the background. reportTimer picks up the answer, so the
# window never freezes. Everything that could change the report waits until the answer is there.
function Start-ReportSend {
    if (-not $State.Report -or $State.ReportJob) { return }
    if ($State.ReportSent[(Get-ReportKey $State.Report.Text)]) { return }
    Set-ButtonEnabled $U.reportSend $false
    Set-ButtonEnabled $U.reportBack $false
    $U.reportGame.Enabled = $false
    $U.reportNote.ReadOnly = $true
    $U.reportSend.Text = 'Sending ...'
    Set-ReportResult 'Sending the report ...' $C.Muted
    $State.ReportJob = @{ Job = (Start-ReportOnline $State.Report $U.reportNote.Text ''); Key = (Get-ReportKey $State.Report.Text); Name = $State.Report.Name }
    Write-AppLog "report sending for the game $($State.Report.Name)"
    $reportTimer.Start()
}

function Receive-ReportSend {
    $s = $State.ReportJob
    if (-not $s) { $reportTimer.Stop(); return }
    $answer = Receive-ReportOnline $s.Job
    if ($null -eq $answer) { return }   # still sending
    $reportTimer.Stop()
    $State.ReportJob = $null
    Set-ButtonEnabled $U.reportBack $true
    $U.reportGame.Enabled = $U.reportGame.Items.Count -gt 1
    if ($answer.Id) {
        $State.ReportSent[$s.Key] = $answer.Id
        $U.reportSend.Text = 'Sent'
        Set-ReportResult "Sent. Your report number is $($answer.Id)." $C.Good
        Write-AppLog "report sent for the game $($s.Name), number $($answer.Id)"
    } else {
        $U.reportNote.ReadOnly = $false
        $U.reportSend.Text = 'Try again'
        Set-ButtonEnabled $U.reportSend $true
        Set-ReportResult $answer.Error $C.Danger
        Write-AppLog "report for the game $($s.Name) not sent: $($answer.Error)"
    }
}

$reportTimer = New-Object Windows.Forms.Timer
$reportTimer.Interval = 200
$reportTimer.Add_Tick({ try { Receive-ReportSend } catch { $reportTimer.Stop(); $State.ReportJob = $null; Write-AppLog $_.Exception.ToString(); Set-ButtonEnabled $U.reportBack $true; $U.reportSend.Text = 'Try again'; Set-ButtonEnabled $U.reportSend $true; Set-ReportResult 'The report was not sent: the app had a problem while sending it.' $C.Danger } })

$U.sendReport.Add_Click({ Show-ReportScreen '' })
$U.buildReport.Add_Click({ if ($State.Build) { Show-ReportScreen $State.Build.Name } else { Show-ReportScreen '' } })
$U.reportGame.Add_SelectedIndexChanged({ if (-not $State.ReportFilling) { Update-ReportText } })
$U.reportSend.Add_Click({ Start-ReportSend })
$U.reportNote.Add_TextChanged({ if (-not $U.reportNote.Focused) { $U.reportHint.Visible = -not $U.reportNote.Text } })
$U.reportBack.Add_Click({ if (-not $State.ReportJob) { $State.Report = $null; Show-Screen $(if ($State.ReportFrom) { $State.ReportFrom } else { 'welcome' }) } })
# a multi-line box of .NET Framework has no Ctrl+A of its own
$U.reportBox.Add_KeyDown({ param($sender, $e) if ($e.Control -and $e.KeyCode -eq 'A') { $sender.SelectAll(); $e.SuppressKeyPress = $true } })
$U.reportNote.Add_KeyDown({ param($sender, $e) if ($e.Control -and $e.KeyCode -eq 'A') { $sender.SelectAll(); $e.SuppressKeyPress = $true } })

# ---------------------------------------------------------------------------------------------------------------------
# Make it faster: compile the vector programs that were recorded while the game was played. The same port.sh as the build, with
# --no-explore (about 10 seconds for God of War II instead of minutes) and the patch options the game was built with, which
# app.json keeps. Shown on the Done screen and under the Play buttons of the welcome screen; the build screen is the usual one.

# What a rebuild of an already built game needs, or why it cannot start: @{ Error = <plain sentence> } or @{ Image; Patch }.
function Get-FasterPlan([string]$name) {
    $game = Read-Game $name
    $exe = Join-Path $Root "build\native-$name\ps2run.exe"
    if (-not $game -or -not $game.built -or -not (Test-Path -LiteralPath $exe)) {
        return @{ Error = "The game '$name' is not built yet (or its files are gone). Please build it again." }
    }
    if (Test-GameRunning $exe) {
        return @{ Error = "The game '$name' is still open. Close its window first, then try again." }
    }
    # port.sh needs the disc image only when games\<name>\disc.iso is gone; offer it the place the build used, else where the game plays from.
    $image = $game.source
    if (-not $image -or -not (Test-Path -LiteralPath $image)) { $image = Resolve-AppPath $game.iso }
    if (-not (Test-Path -LiteralPath $image)) {
        return @{ Error = "The disc image of '$name' is not at its old place any more:`n$image`nPut it back, or build the game again." }
    }
    $patch = @{ File = ''; Sections = @(); Chosen = @() }
    if ($game.pnach) {
        $file = Resolve-AppPath $game.pnach
        if (-not (Test-Path -LiteralPath $file)) {
            return @{ Error = "The patch file the game was built with is not there any more:`n$file`nBuild the game again (Patches, then Build), so that it keeps its patches." }
        }
        $patch = @{ File = $file; Sections = @($game.sections | Where-Object { $_ -ne $WholeFile }); Chosen = @($game.sections) }
    }
    $trophies = @{ Lua = ''; Trp = ''; Meta = ''; Ra = '' }
    if ($game.trophy_ra) {
        $tr = Resolve-AppPath $game.trophy_ra
        if (-not (Test-Path -LiteralPath $tr)) {
            return @{ Error = "The RetroAchievements set file the game was built with is not there any more:`n$tr`nBuild the game again so that it keeps its trophies." }
        }
        $trophies.Ra = $tr
    }
    if ($game.trophy_lua) {
        $tl = Resolve-AppPath $game.trophy_lua
        if (-not (Test-Path -LiteralPath $tl)) {
            return @{ Error = "The trophy script the game was built with is not there any more:`n$tl`nBuild the game again so that it keeps its trophies." }
        }
        $trophies.Lua = $tl
    }
    if ($game.trophy_trp) {
        $tt = Resolve-AppPath $game.trophy_trp
        if (-not (Test-Path -LiteralPath $tt)) {
            return @{ Error = "The trophy container the game was built with is not there any more:`n$tt`nBuild the game again so that it keeps its trophies." }
        }
        $trophies.Trp = $tt
    }
    if ($game.trophy_meta) {
        $tm = Resolve-AppPath $game.trophy_meta
        if (-not (Test-Path -LiteralPath $tm)) {
            return @{ Error = "The trophy metadata file the game was built with is not there any more:`n$tm`nBuild the game again so that it keeps its trophies." }
        }
        $trophies.Meta = $tm
    }
    @{ Image = $image; Patch = $patch; Trophies = $trophies }
}

function Start-Faster([string]$name) {
    $plan = Get-FasterPlan $name
    if ($plan.ContainsKey('Error')) {
        [void][Windows.Forms.MessageBox]::Show($plan.Error, $AppTitle, 'OK', 'Information')
        return
    }
    Start-Build $name $plan.Image $true $plan.Patch $null '' $plan.Trophies
}

# ---------------------------------------------------------------------------------------------------------------------
# Make portable: a built game packed into a portable copy (.exe, plus .ps2pack for large games) that runs on another PC.
# Three steps through the same build screen: (1) scripts\pack_runner.sh makes the game's program once more, linked so that it needs
# no other file (build\pack-<name>, a folder of its own: the normal build and Play are not touched); (2) extract_disc.py extract
# copies the files off the disc image into games\<name>\disc_files, (3) extract_disc.py bundle packs them smaller (compressed blocks)
# into <folder>\<name>.ps2pack.part and renames that to <folder>\<name>.exe at the end. The
# copied disc files are deleted again afterwards (they are as big as the disc, only the pack needs them, and step 2 makes them
# again in under a minute). The player's own disc image, built game and saves are never changed.

$PackHint = 'Packs the game into a portable copy you can run on another PC (.exe, plus a .ps2pack file for large games). Only for your own copy.'

# Windows does not start a program file of 4 GB or more ("This app can't run on your PC", issue #200). A game still that big
# after packing comes as two files: <name>.exe and its data, <name>.ps2pack, which has to stay beside it (extract_disc.py bundle
# decides from the packed size).
$PackLimit = 4GB - 1
function Get-PackDataFile([string]$out) { [IO.Path]::ChangeExtension($out, '.ps2pack') }

# What a pack of this game needs, or why it cannot start: @{ Error = <plain sentence> } or @{ Iso; Size; Extras }.
function Get-PackPlan([string]$name) {
    $game = Read-Game $name
    $exe = Join-Path $Root "build\native-$name\ps2run.exe"
    if (-not $game -or -not $game.built -or -not (Test-Path -LiteralPath $exe) -or -not (Test-Path -LiteralPath (Join-Path $Root "generated\$name") -PathType Container)) {
        return @{ Error = "The game '$name' is not built yet (or its files are gone). Please build it again." }
    }
    if ((Test-SetupNeeded) -or -not (Test-Path -LiteralPath (Join-Path $ToolsDir 'python\python.exe')) -or -not (Test-Path -LiteralPath (Join-Path $ToolsDir 'mingit\usr\bin\bash.exe'))) {
        return @{ Error = 'Some of the build tools are missing. Build a game again (Add a game) and the app downloads them.' }
    }
    $iso = Resolve-AppPath $game.iso
    if (-not (Test-Path -LiteralPath $iso)) { $iso = $game.source }
    if (-not $iso -or -not (Test-Path -LiteralPath $iso)) {
        return @{ Error = "The disc image of '$name' is not at its old place any more:`n$iso`nPut it back, or build the game again." }
    }
    $texPack = Get-GameTexturePack $name
    $texPackSize = [int64]0
    if ($texPack -and (Test-Path -LiteralPath $texPack -PathType Container)) {
        $scan = Scan-TexturePack $texPack
        if (-not $scan.Ok) {
            return @{ Error = "The selected HD texture pack cannot be included:`n$($scan.Error)`n`nFix the pack selection with Texture pack... and try again." }
        }
        $texPack = $scan.Path
        $texPackSize = $scan.Bytes
    } else {
        $texPack = ''
    }
    $patchesPath = if ($game.patches) { $p = Resolve-AppPath $game.patches; if (Test-Path -LiteralPath $p -PathType Leaf) { $p } else { '' } } else { '' }
    $patchedElf = ''
    if ($game.elf) {
        $elfPath = Resolve-AppPath $game.elf
        if ((Test-Path -LiteralPath $elfPath -PathType Leaf) -and ((Split-Path -Parent $elfPath) -match '[\\/]patched$')) { $patchedElf = $elfPath }
    }
    $widescreen = [bool]$game.widescreen
    $trophyAssets = ''
    $trophyAssetsSize = [int64]0
    $taDir = Get-GameFile $name 'trophy-assets'
    if (Test-Path -LiteralPath $taDir -PathType Container) {
        $taFiles = @(Get-ChildItem -LiteralPath $taDir -Recurse -File -ErrorAction SilentlyContinue | Where-Object { $_.Extension -match '^\.(png|json)$' })
        if ($taFiles.Count -gt 0) {
            $trophyAssets = $taDir
            foreach ($f in $taFiles) { $trophyAssetsSize += [int64]$f.Length }
        }
    }
    @{ Iso = $iso; Size = ([int64](Get-Item -LiteralPath $iso).Length + $texPackSize + $trophyAssetsSize); Extras = (@(Get-ExtraLabels $game).Count -gt 0); TexPack = $texPack; TexPackSize = $texPackSize
       Patches = $patchesPath; PatchedElf = $patchedElf; Widescreen = $widescreen; TrophyAssets = $trophyAssets; TrophyAssetsSize = $trophyAssetsSize }
}

# The copied disc files of a pack (deleted after every pack, made or not).
function Remove-PackFiles([string]$name) {
    $dir = Get-GameFile $name 'disc_files'
    if (-not (Test-Path -LiteralPath $dir)) { return }
    try { Remove-Item -LiteralPath $dir -Recurse -Force -ErrorAction Stop } catch { Write-AppLog ("could not delete ${dir}: " + $_.Exception.Message) }
}

# After a pack that stopped (failed or cancelled): no copied disc files and no half-written file.
function Clear-PackLeftovers($b) {
    Remove-PackFiles $b.Name
    if ($b.Pack.Writing -and -not $b.Pack.Done) {
        foreach ($f in @($b.Pack.Out, (Get-PackDataFile $b.Pack.Out), ((Get-PackDataFile $b.Pack.Out) + '.part'))) { try { Remove-Item -LiteralPath $f -Force -ErrorAction Stop } catch { } }
    }
}

# The button "Make portable": say what it does, ask where to put it, then run.
function Start-PackAsk([string]$name) {
    if ($State.Build -and $State.Build.Child) {
        [void][Windows.Forms.MessageBox]::Show('A build is still running. Wait until it is done.', $AppTitle, 'OK', 'Information')
        return
    }
    $form.UseWaitCursor = $true
    try { $plan = Get-PackPlan $name } finally { $form.UseWaitCursor = $false }
    if ($plan.ContainsKey('Error')) { [void][Windows.Forms.MessageBox]::Show($plan.Error, $AppTitle, 'OK', 'Information'); return }
    $size = Format-Size ($plan.Size + 70MB)
    $text = "Make a portable copy of '$name'?`n`nThis packs the game into a portable copy you can run on another PC. The disc is packed smaller on the way, so it is a little smaller than the disc (at most about $size). Only for your own copy."
    if ($plan.Size -ge $PackLimit) {
        # the disc alone is over 4 GB: packed it may still fit, so
        # the bundler decides from the packed size and Complete-Pack says which it was
        $text += "`n`nThis game is bigger than 4 GB, more than Windows can start as one program. If it is still that big packed, it becomes two files: $name.exe and $name.ps2pack. Then keep both together in the same folder."
    } elseif ($plan.Size + 70MB -ge $PackLimit) {
        $text += "`n`nThis game is close to 4 GB, more than Windows can start as one program: if the file would still reach that packed, it becomes two files instead, $name.exe and $name.ps2pack. Then keep both together in the same folder."
    }
    if ($plan.TexPack) { $text += "`n`nThe selected HD texture pack ($(Format-Size $plan.TexPackSize)) will be included in the portable copy and enabled automatically." }
    if ($plan.Patches -or $plan.Widescreen -or $plan.TrophyAssets) {
        $inc = @()
        if ($plan.Widescreen) { $inc += 'widescreen' }
        if ($plan.Patches) { $inc += 'memory patches' }
        if ($plan.TrophyAssets) { $inc += "trophy assets ($(Format-Size $plan.TrophyAssetsSize))" }
        $text += "`n`nIncluded in the portable copy: " + ($inc -join ', ') + '.'
    }
    # the portable program is made once per game (Start-PackRun); when it is there already, the first-time note would be wrong
    if (-not (Test-Path -LiteralPath (Join-Path $Root "build\pack-$name\ps2run.exe"))) { $text += "`n`nThe first time takes a few minutes more, because the game's program is made once more for it." }
    $text += "`n`nNext you choose the folder to save the file in."
    if ([Windows.Forms.MessageBox]::Show($text, $AppTitle, 'OKCancel', 'Question') -ne 'OK') { return }
    $dialog = New-Object Windows.Forms.FolderBrowserDialog
    $dialog.Description = "Choose the folder for $name.exe (about $size)"
    $dialog.SelectedPath = [Environment]::GetFolderPath('Desktop')
    $dialog.ShowNewFolderButton = $true
    $folder = ''
    if ($dialog.ShowDialog($form) -eq 'OK') { $folder = $dialog.SelectedPath }
    $dialog.Dispose()
    if (-not $folder) { return }
    $out = Join-Path $folder "$name.exe"
    if (((Test-Path -LiteralPath $out) -or (Test-Path -LiteralPath (Get-PackDataFile $out))) -and ([Windows.Forms.MessageBox]::Show("There is a file '$name.exe' (or '$name.ps2pack') in that folder already. Replace it?", $AppTitle, 'YesNo', 'Question') -ne 'Yes')) { return }
    # room for the copied disc files here, and for the file where it goes
    foreach ($check in @(@{ Path = $Root; Need = ($plan.Size + 1GB); Where = 'the app''s folder' }, @{ Path = $folder; Need = ($plan.Size + 200MB); Where = 'the folder you chose' })) {
        $drive = [IO.Path]::GetPathRoot($check.Path)
        if (-not $drive -or $drive.StartsWith('\\')) { continue }
        $free = (New-Object IO.DriveInfo($drive)).AvailableFreeSpace
        if ($free -lt $check.Need) {
            [void][Windows.Forms.MessageBox]::Show("There is not enough free disk space in $($check.Where) (drive $drive has $(Format-Size $free) free, about $(Format-Size $check.Need) are needed). Free some space and try again.", $AppTitle, 'OK', 'Information')
            return
        }
    }
    Start-PackRun $name $folder
}

function Start-PackRun([string]$name, [string]$folder) {
    $plan = Get-PackPlan $name
    if ($plan.ContainsKey('Error')) { [void][Windows.Forms.MessageBox]::Show($plan.Error, $AppTitle, 'OK', 'Information'); Show-Ready $name "$name is as it was before."; return }
    $out = Join-Path $folder "$name.exe"
    $runner = Join-Path $Root "build\pack-$name\ps2run.exe"
    $b = @{ Name = $name; Image = ''; Plan = @(); Index = -1; Pending = (New-Object 'Collections.Generic.List[string]'); Clock = [Diagnostics.Stopwatch]::StartNew()
            LogFile = (Get-GameFile $name 'pack.log'); Child = $null; Bar = 0.0; Tail = New-Object 'Collections.Generic.List[string]'; Error = ''; Failed = $false; Step = 0
            Patch = @{ File = ''; Sections = @(); Chosen = @() }; Wide = $false; Faster = $false; Batch = $null
            Pack = @{ Name = $name; Folder = $folder; Out = $out; Runner = $runner; Disc = $plan.Iso; TexPack = $plan.TexPack; Patches = $plan.Patches; PatchedElf = $plan.PatchedElf; Widescreen = $plan.Widescreen; TrophyAssets = $plan.TrophyAssets; Expect = ($plan.Size + 70MB); Writing = $false; Done = $false } }
    New-Item -ItemType Directory -Force -Path (Join-Path $GamesDir $name) | Out-Null
    if ($b.Trophies -and $b.Trophies.Ra -and (Test-Path -LiteralPath $b.Trophies.Ra)) {
        $raSrcDir = Split-Path -Parent $b.Trophies.Ra
        $raDstDir = Join-Path (Join-Path $GamesDir $name) 'trophy-assets'
        if ([IO.Path]::GetFullPath($raSrcDir).TrimEnd('\') -ine [IO.Path]::GetFullPath($raDstDir).TrimEnd('\')) {
            New-Item -ItemType Directory -Force -Path $raDstDir | Out-Null
            Get-ChildItem -LiteralPath $raSrcDir | ForEach-Object { Copy-Item -LiteralPath $_.FullName -Destination $raDstDir -Recurse -Force }
            $b.Trophies.Ra = Join-Path $raDstDir 'ra_set.json'
        }
    }
    [IO.File]::WriteAllText($b.LogFile, '', (New-Object Text.UTF8Encoding($false)))
    $State.Build = $b
    $U.log.Clear()
    $U.buildTitle.Text = "Making portable copy: $name"
    $U.cancel.Text = 'Cancel'
    $U.tip.Text = 'This takes a while for a big game. You can leave this window open and use your PC for other things.'
    $U.bar.Value = 0
    $U.percent.Text = '0 %'
    $U.elapsed.Text = ''
    $U.log.Visible = $false
    $U.tip.Visible = $true
    $U.details.Text = 'Show details'
    $U.bar.Visible = $true; $U.elapsed.Visible = $true; $U.percent.Visible = $true
    $U.status.ForeColor = $C.Ink
    $U.status.Height = S 58
    $U.detail.Top = S 74
    $U.detail.Height = S 44
    $U.buildCard.Height = S 206
    $U.buildExtras.Visible = $true
    $U.buildExtras.Text = "The file will be saved as: $out"
    Set-LogPlace
    Set-Status 'Getting ready' ''
    $U.cancel.Visible = $true; $U.retry.Visible = $false; $U.buildBack.Visible = $false; $U.buildReport.Visible = $false
    $first = if (Test-Path -LiteralPath $runner) { 4 } else { 50 }   # the program is made once per game; later only a check
    $b.Plan = @(@{ Id = 'packrunner'; Weight = $first }, @{ Id = 'packextract'; Weight = 18 }, @{ Id = 'packbundle'; Weight = 36 })
    $sum = 0.0
    foreach ($s in $b.Plan) { $sum += $s.Weight }
    $base = 0.0
    foreach ($s in $b.Plan) { $s.Base = $base / $sum * 100; $s.Span = $s.Weight / $sum * 100; $base += $s.Weight }
    Show-Screen 'build'
    Start-Stage 0
    $timer.Start()
}

# The last step is done: the file is there. The screen with "Done: <path>" and the button that opens its folder.
function Complete-Pack($b) {
    $timer.Stop()
    $out = $b.Pack.Out
    if (-not (Test-Path -LiteralPath $out)) { Set-BuildFailed $b 'The file was not made. The log has the details.'; return }
    $b.Pack.Done = $true
    $size = (Get-Item -LiteralPath $out).Length
    $data = Get-PackDataFile $out
    $two = Test-Path -LiteralPath $data   # the bundler writes it only for a game of 4 GB or more
    if ($two) { $size += (Get-Item -LiteralPath $data).Length }
    Remove-PackFiles $b.Name
    $State.Game = $b.Name
    $State.PackOut = $out
    $U.packStatus.Text = "Done: $out"
    $U.packTitle.Text = 'Your portable game is ready'
    $how = if ($two) {
        "Size: {0}. This game is bigger than 4 GB, more than Windows can start as one program, so it is two files: {1} and {2}. Copy both together into the same folder on the other PC and double-click {1}: nothing else is needed.`n`n" -f (Format-Size $size), [IO.Path]::GetFileName($out), [IO.Path]::GetFileName($data)
    } else {
        "Size: {0}. Copy this file to another PC and double-click it: nothing else is needed.`n`n" -f (Format-Size $size)
    }
    $firstStart = if ($b.Pack.TexPack) {
        "The first start extracts the included texture pack into saves/cache and can take longer for a large pack. Keep enough free disk for another copy of it."
    } else {
        "The first start can take up to ten seconds."
    }
    $U.packDetail.Text = $how +
        "Its saves and settings are kept in a folder called 'saves' next to the file. $firstStart`n`n" +
        "This is only for your own copy of the game: please do not share it.`n`n" +
        "The temporary copy of the disc files was deleted again; $($b.Name) here in the app is as it was."
    try { [Media.SystemSounds]::Asterisk.Play() } catch { }
    Show-Screen 'pack'
}

$U.packOpen.Add_Click({
    if ($State.PackOut -and (Test-Path -LiteralPath $State.PackOut)) { [void][Diagnostics.Process]::Start('explorer.exe', ('/select,"{0}"' -f $State.PackOut)) }
    elseif ($State.PackOut) { [void][Diagnostics.Process]::Start('explorer.exe', ('"{0}"' -f (Split-Path -Parent $State.PackOut))) }
})
$U.packBack.Add_Click({ $State.Build = $null; Show-Ready $State.Game "$($State.Game) is as it was before. Play opens the game in its own window; close that window to stop it." })
$U.onefile.Add_Click({ if ($State.Game) { Start-PackAsk $State.Game } })

# ---------------------------------------------------------------------------------------------------------------------
# Update, and Build my games again

# The notice on the welcome screen, in the place of the three cards. Priority: games waiting to be built again (right after an
# update), else a newer version. Only texts and visibility change, so a click that is just landing is never lost.
function Update-Banner {
    $mode = ''
    $pending = @(Get-PendingRebuild)
    if (-not $InstallProblem) {
        if ($pending.Count -gt 0) { $mode = 'rebuild' }
        elseif ($State.Newest -and $State.Newest -ne (Get-InstalledVersion)) { $mode = 'update' }
    }
    if ($mode -eq '' -and (Test-Path -LiteralPath (Join-Path $UpdateDir 'rebuild.txt')) -and -not $State.Batch) { Set-PendingRebuild @() }
    $U.noteCard.Visible = [bool]$mode
    foreach ($card in $U.stepCards) { $card.Visible = -not $mode }
    if ($mode -ne $U.noteMode) {
        $U.noteMode = $mode
        switch ($mode) {
            'update' {
                $U.noteTitle.Text = 'A newer version is out'
                $U.noteText.Text = 'The update brings the newest fixes. Your games, saves, quick saves and the downloaded build tools all stay. Afterwards the app starts again and offers to build your games again.'
                $U.noteSmall.Text = "Version $($State.Newest.Substring(0, 7)). About 1 MB from GitHub; nothing is uploaded."
                $U.noteButton.Text = 'Update'
                $U.noteButton.Font = New-Font 18 $true
                $U.noteLater.Visible = $false
            }
            'rebuild' {
                $U.noteTitle.Text = 'The app was updated'
                $U.noteText.Text = 'To get the fixes into your games, they are built once more. Extras, saves, quick saves and your progress stay.'
                $U.noteButton.Font = New-Font 13.5 $true
                $U.noteLater.Visible = $true
            }
        }
        $U.noteButton.AccessibleName = $U.noteButton.Text
    }
    if ($mode -eq 'rebuild') {
        $n = $pending.Count
        $U.noteButton.Text = 'Build my games again'
        $U.noteButton.AccessibleName = $U.noteButton.Text
        $U.noteSmall.Text = $(if ($n -eq 1) { '1 game is waiting. If its disc image is gone, it is skipped.' } else { "$n games are waiting. A game with no disc image is skipped." })
    }
}

# --- Looking for a newer version (once, when the app starts; quietly)
$updTimer = New-Object Windows.Forms.Timer
$updTimer.Interval = 250

function Close-UpdateJob {
    $job = $State.UpdateJob
    $State.UpdateJob = $null
    if ($job) { Stop-UpdateWorker $job }
}

function Update-UpdateJob {
    $job = $State.UpdateJob
    if ($null -eq $job) { $updTimer.Stop(); return }
    $sh = $job.Sh
    if ($job.Mode -eq 'download') {
        if ($sh.Phase -eq 'download' -and $sh.Total -gt 0) {
            $U.updBar.Value = [int][Math]::Min(1000, $sh.Done / $sh.Total * 1000)
        }
        if ($sh.Phase -eq 'check' -and $U.updStatus.Text -ne 'Checking and unpacking the download') {
            $U.updStatus.Text = 'Checking and unpacking the download'
            $U.updBar.Value = 1000
            $U.updCancel.Visible = $false
        }
    }
    # The look for a newer version must never hold the app up: no answer in time counts as "could not check".
    if ($job.Mode -eq 'check' -and $sh.Result -eq '') {
        $limit = if ($sh.Phase -eq 'compare') { $CheckCompareLimitSec } else { $CheckLimitSec }
        if (((Get-Date) - $State.CheckStarted).TotalSeconds -gt $limit) { $sh.Result = 'timeout'; $sh.Error = "no answer within $limit s" }
    }
    if ($sh.Result -eq '') {
        # The worker ended without an answer: treat it as a failure.
        if ($job.Handle.IsCompleted) { $sh.Result = 'failed'; $sh.Error = 'the worker ended' } else { return }
    }
    $result = [string]$sh.Result
    $error_ = [string]$sh.Error
    Close-UpdateJob
    $updTimer.Stop()
    if ($job.Mode -eq 'check') {
        switch ($result) {
            'newer' {
                $State.Newest = [string]$sh.Sha
                # Update by itself only when nothing else is going on; otherwise the card with the Update button waits on the welcome screen.
                if (Test-AutoUpdateNow) { Start-UpdateDownload -Auto }
                else {
                    Write-AppLog "A newer version is out ($($State.Newest.Substring(0, 7))); not updating now."
                    Set-UpdateLine 'A newer version is out. It is installed at the next start.'
                    if ($P['welcome'].Visible) { Update-Banner }
                }
            }
            'current' { Set-UpdateLine '' }
            default {
                Write-AppLog "Could not look for a newer version ($result): $error_"
                Set-UpdateLine 'Could not check for updates. Using this version.'
            }
        }
        return
    }
    switch ($result) {
        'ready' {
            try {
                Install-Update ([string]$sh.Sha)
            } catch {
                Write-AppLog $_.Exception.ToString()
                Show-UpdateFailed 'The update could not be put in place, so nothing was changed.' "A file may be in use. Close other windows that show this folder, then try again.`n$($_.Exception.Message)"
                return
            }
            if ($State.AutoUpdate) { try { Set-Content -LiteralPath (Join-Path $UpdateDir 'auto.txt') -Value ([string]$sh.Sha) -Encoding ASCII } catch { } }
            Restart-App
        }
        'cancelled' { $State.AutoUpdate = $false; Show-Screen 'welcome' }
        'invalid' {
            Write-AppLog "Update refused: $error_"
            Show-UpdateFailed 'The downloaded file is not a version of this app, so it was not used.' 'Nothing was changed. If this happens again, download the zip from the project page by hand.'
        }
        'unpack' {
            Write-AppLog "Update could not be unpacked: $error_"
            Show-UpdateFailed 'The new version was downloaded, but it could not be prepared.' "Nothing was changed. Close other windows that show this folder, then try again.`n$error_"
        }
        default {
            Write-AppLog "Update download failed: $error_"
            Show-UpdateFailed 'The new version could not be downloaded.' 'Nothing was changed. Please check your internet connection and try again.'
        }
    }
}
$updTimer.Add_Tick({ try { Update-UpdateJob } catch {
    $updTimer.Stop(); Write-AppLog $_.Exception.ToString(); Close-UpdateJob
    if ($P['update'].Visible) { Show-UpdateFailed 'The update hit a problem, so nothing was changed.' $_.Exception.Message }
    else { Set-UpdateLine 'Could not check for updates. Using this version.' }   # the quiet look never opens a screen
} })

function Start-UpdateCheck {
    if (-not (Test-UpdateAllowed) -or $InstallProblem) { return }
    try {
        $State.CheckStarted = Get-Date
        Set-UpdateLine 'Looking for a newer version...'
        $State.UpdateJob = Start-UpdateWorker 'check' ''
        $updTimer.Start()
    } catch { Write-AppLog $_.Exception.ToString(); Set-UpdateLine '' }
}

# The line on the welcome screen about the quiet look (and the automatic update): one plain sentence, or nothing.
function Set-UpdateLine([string]$text) { $U.updLine.Text = $text }

# The file auto.txt in tools\update names the version an automatic update installed last. If the newest version is still that one after
# the restart (something made the app think it is out of date although it was just installed), no second automatic update starts: no loop.
function Get-AutoTried {
    try { $t = (Get-Content -LiteralPath (Join-Path $UpdateDir 'auto.txt') -Raw).Trim(); if ($t -match '^[0-9a-f]{40}$') { return $t } } catch { }
    ''
}

# Is it a good moment? Only on the welcome screen with the window free: no build, rebuild, patch run or game started from the app,
# and no message box open (a window with a message box on top cannot take the focus).
function Test-AutoUpdateNow {
    if (-not $P['welcome'].Visible -or -not $form.CanFocus) { return $false }
    if ($State.Build -or $State.Batch -or $State.Playing -or $State.Patch.Run) { return $false }
    if ($State.Newest -and (Get-AutoTried) -eq $State.Newest) { return $false }
    $true
}

# --- The update itself
function Show-UpdateScreen([string]$title, [string]$status, [string]$detail) {
    $U.updTitle.Text = $title
    $U.updStatus.Text = $status
    $U.updStatus.ForeColor = $C.Ink
    $U.updDetail.Text = $detail
    $U.updList.Text = ''
    $U.updBar.Value = 0
    $U.updBar.Visible = $true
    $U.updCard.Height = S 170
    $U.updCancel.Visible = $false; $U.updRetry.Visible = $false; $U.updBack.Visible = $false; $U.updDone.Visible = $false
    Show-Screen 'update'
}

function Start-UpdateDownload([switch]$Auto) {
    if (-not $State.Newest) { return }
    Close-UpdateJob
    $State.AutoUpdate = [bool]$Auto
    Set-UpdateLine ''
    $detail = 'Only the app''s own files are replaced. Your games, saves, quick saves and the build tools stay where they are.'
    if ($Auto) { Write-AppLog "Updating by itself to $($State.Newest)"; $detail = 'A newer version was found, so the app updates itself. ' + $detail }
    Show-UpdateScreen 'Updating the app' 'Downloading the newest version' $detail
    $U.updCancel.Visible = $true
    try {
        $State.UpdateJob = Start-UpdateWorker 'download' $State.Newest
        $updTimer.Start()
    } catch {
        Write-AppLog $_.Exception.ToString()
        Show-UpdateFailed 'The update could not be started, so nothing was changed.' $_.Exception.Message
    }
}

function Show-UpdateFailed([string]$message, [string]$detail) {
    $updTimer.Stop()
    if ($State.AutoUpdate) {
        # An update the player did not ask for never stops them: back to the welcome screen with the version they have.
        $State.AutoUpdate = $false
        Write-AppLog "Automatic update stopped: $message $detail"
        Set-UpdateLine 'The update did not work. Using this version for now.'
        Show-Screen 'welcome'
        return
    }
    Show-UpdateScreen 'The update stopped' $message $detail
    $U.updStatus.ForeColor = $C.Danger
    $U.updBar.Visible = $false
    $U.updRetry.Visible = $true; $U.updBack.Visible = $true
}

# The new files are in place: start the app again, so the new code runs, and close this window. The mutex goes first, so the
# new window is not turned away as "already open".
function Restart-App {
    $State.Restarting = $true
    try { $Mutex.ReleaseMutex(); $Mutex.Dispose() } catch { }
    $psi = New-Object Diagnostics.ProcessStartInfo
    $psi.FileName = Join-Path $env:SystemRoot 'System32\cmd.exe'
    $psi.Arguments = '/c ""' + (Join-Path $Root 'Start.cmd') + '""'
    $psi.WorkingDirectory = $Root
    $psi.UseShellExecute = $false
    $psi.CreateNoWindow = $true
    [void][Diagnostics.Process]::Start($psi)
    $form.Close()
}

$U.noteButton.Add_Click({
    if ($U.noteMode -eq 'update') { Start-UpdateDownload }
    elseif ($U.noteMode -eq 'rebuild') { Start-RebuildAll }
})
$U.noteLater.Add_Click({
    $answer = [Windows.Forms.MessageBox]::Show('Your games keep working as they are; only the new fixes are missing in them. Skip building them again?', $AppTitle, 'YesNo', 'Question')
    if ($answer -eq 'Yes') { Set-PendingRebuild @(); Update-Banner }
})
$U.updCancel.Add_Click({
    Close-UpdateJob; $updTimer.Stop()
    if ($State.AutoUpdate) { $State.AutoUpdate = $false; Write-AppLog 'Automatic update cancelled.'; Set-UpdateLine 'Update cancelled. Using this version.' }
    Show-Screen 'welcome'
})
$U.updRetry.Add_Click({ if ($State.Newest) { Start-UpdateDownload } else { Show-Screen 'welcome' } })
$U.updBack.Add_Click({ Show-Screen 'welcome' })
$U.updDone.Add_Click({ Show-Screen 'welcome' })

# --- Build my games again: every game, one after the other, with the usual build screen. The same as Make it faster for each
# game (port.sh --no-explore keeps its extras, recorded vector programs and saves), and the translator tools are prepared once
# first, because the new version may have changed them. rebuild.txt is shortened after each game, so a stopped run goes on
# with the rest.
function Start-RebuildAll {
    $names = @(Get-PendingRebuild)
    if ($names.Count -eq 0) { Set-PendingRebuild @(); Show-Screen 'welcome'; return }
    $open = @($names | Where-Object { Test-GameRunning (Join-Path $Root "build\native-$_\ps2run.exe") })
    if ($open.Count -gt 0) {
        [void][Windows.Forms.MessageBox]::Show("A game is still open: $($open -join ', ').`nClose its window first, then press the button again.", $AppTitle, 'OK', 'Information')
        return
    }
    $State.Batch = @{ Queue = (New-Object 'Collections.Generic.List[string]'); Total = $names.Count; Count = 0; First = $true; Results = (New-Object 'Collections.Generic.List[object]') }
    foreach ($n in $names) { $State.Batch.Queue.Add($n) }
    Start-NextRebuild
}

function Start-NextRebuild {
    $batch = $State.Batch
    while ($batch.Queue.Count -gt 0) {
        $name = $batch.Queue[0]
        $batch.Queue.RemoveAt(0)
        $batch.Count++
        $plan = Get-FasterPlan $name
        if ($plan.ContainsKey('Error')) {
            $batch.Results.Add(@{ Name = $name; Status = 'skipped'; Text = $plan.Error })
            Set-PendingRebuild @(Get-PendingRebuild | Where-Object { $_ -ne $name })
            continue
        }
        $info = @{ Index = $batch.Count; Total = $batch.Total; First = $batch.First }
        $batch.First = $false
        Start-Build $name $plan.Image $true $plan.Patch $info '' $plan.Trophies
        return
    }
    Show-RebuildResult
}

function Complete-Rebuild($b, [string]$status, [string]$text) {
    $batch = $State.Batch
    $batch.Results.Add(@{ Name = $b.Name; Status = $status; Text = $text })
    Set-PendingRebuild @(Get-PendingRebuild | Where-Object { $_ -ne $b.Name })
    $State.Build = $null
    Start-NextRebuild
}

function Show-RebuildResult {
    $batch = $State.Batch
    $State.Batch = $null
    $results = $batch.Results.ToArray()   # not @(...): PowerShell 5.1 cannot turn a List of hashtables into an array that way
    $ok = @($results | Where-Object { $_.Status -eq 'done' }).Count
    $bad = $results.Count - $ok
    $title = if ($bad -eq 0) { 'Your games are up to date' } else { 'Your games were built again' }
    $status = if ($ok -eq 1) { '1 game was built again.' } else { "$ok games were built again." }
    $detail = if ($bad -eq 0) { 'Play opens each game as before. Its saves, quick saves and extras are still there.' } else { 'Some games were left as they were. You can see why below. They still work as before.' }
    Show-UpdateScreen $title $status $detail
    $U.updBar.Visible = $false
    $U.updCard.Height = S 130
    $U.updList.Top = $U.updCard.Bottom + (S 16)
    $lines = New-Object 'Collections.Generic.List[string]'
    foreach ($r in $results | Select-Object -First 8) {
        $one = ([string]$r.Text -replace '\s+', ' ').Trim()
        if ($one.Length -gt 150) { $one = $one.Substring(0, 147) + '...' }
        $word = switch ($r.Status) { 'done' { 'built again' } 'skipped' { 'skipped' } default { 'did not build' } }
        $lines.Add($(if ($one) { "$($r.Name): $word. $one" } else { "$($r.Name): $word." }))
    }
    if ($results.Count -gt 8) { $lines.Add("... and $($results.Count - 8) more.") }
    $U.updList.Text = ($lines -join "`n")
    $U.updDone.Visible = $true
    try { [Media.SystemSounds]::Asterisk.Play() } catch { }
}

# ---------------------------------------------------------------------------------------------------------------------
# Done

$U.play.Add_Click({
    if (Start-Game $State.Game) { $U.doneResult.Text = 'The game was started. If no window shows up, give it a few seconds.' }
})
$U.faster.Add_Click({ if ($State.Game) { Start-Faster $State.Game } })
function Open-CustomizeScreen([string]$returnTo, [string]$gameName) {
    $game = Read-Game $gameName
    if (-not $game) { return }
    $State.Customize = @{ Return = $returnTo; Game = $gameName; NeedsRebuild = $false }
    $State.Game = $gameName
    $State.Name = $gameName
    $img = if ($game.source -and (Test-Path -LiteralPath $game.source)) { $game.source } else { Resolve-AppPath $game.iso }
    $State.Image = $img
    $U.name.Text = $gameName
    Show-Screen 'customize'
}

function Update-CustomizeScreen {
    $c = $State.Customize
    if (-not $c -or -not $c.Game) { return }
    $game = Read-Game $c.Game
    $U.custTitle.Text = "Customize: $($c.Game)"
    $extrasLabels = @()
    if ($game) { $extrasLabels = @(Get-ExtraLabels $game | Where-Object { $_ -ne 'HD textures' -and $_ -ne 'Trophies' }) }
    $U.custExtrasSum.Text = if ($extrasLabels.Count -gt 0) { $extrasLabels -join ', ' } else { 'None' }
    $tp = Get-GameTexturePack $c.Game
    $U.custTexSum.Text = if ($tp) { Split-Path -Leaf $tp } else { 'None' }
    $achvSum = 'None'
    if ($game) {
        if ($game.trophy_ra) { $achvSum = 'RetroAchievements (local offline)' }
        elseif ($game.trophy_lua) { $achvSum = 'PS2 Classic: ' + (Split-Path -Leaf $game.trophy_lua) }
    }
    $U.custAchvSum.Text = $achvSum
    $U.custNote.Text = if ($c.NeedsRebuild) { 'Changes require a rebuild. Click Rebuild to apply them.' } else { 'Texture replacements take effect immediately without rebuilding.' }
    $U.custRebuild.Enabled = $true
}

$U.custExtrasBtn.Add_Click({
    if ($State.Customize -and $State.Customize.Game) {
        $State.SubReturn = 'customize'
        $State.Customize.NeedsRebuild = $true
        Open-ExtrasFor $State.Customize.Game
    }
})
$U.custTexBtn.Add_Click({
    if ($State.Customize -and $State.Customize.Game) {
        Open-TexPackScreen 'customize' $State.Customize.Game
    }
})
$U.custAchvBtn.Add_Click({
    if ($State.Customize -and $State.Customize.Game) {
        $State.SubReturn = 'customize'
        $State.Customize.NeedsRebuild = $true
        Show-Screen 'trophies_source'
    }
})
$U.custBack.Add_Click({
    $ret = if ($State.Customize -and $State.Customize.Return) { $State.Customize.Return } else { 'welcome' }
    Show-Screen $ret
})
$U.custRebuild.Add_Click({
    if ($State.Customize -and $State.Customize.Game) {
        $gn = $State.Customize.Game
        $plan = Get-FasterPlan $gn
        if ($plan.ContainsKey('Error')) {
            [void][Windows.Forms.MessageBox]::Show($plan.Error, $AppTitle, 'OK', 'Information')
            return
        }
        $tp = Get-GameTexturePack $gn
        $trophies = if ($State.Trophies -and ($State.Trophies.Ra -or $State.Trophies.Lua)) {
            @{ Lua = $State.Trophies.Lua; Trp = $State.Trophies.Trp; Meta = $State.Trophies.Meta; Ra = $State.Trophies.Ra }
        } else {
            $plan.Trophies
        }
        Start-Build $gn $plan.Image $true $plan.Patch $null $tp $trophies
    }
})

$U.customize.Add_Click({ if ($State.Game) { Open-CustomizeScreen 'done' $State.Game } })
$U.shortcut.Add_Click({
    $play = Get-PlayCommand $State.Game
    if (-not $play) { return }
    $desktop = [Environment]::GetFolderPath('Desktop')
    $path = Join-Path $desktop "$($State.Game).lnk"
    try {
        New-Shortcut $path $play.Exe $play.Arguments $play.Dir $play.Exe "Play $($State.Game)"
        $U.doneResult.ForeColor = $C.Muted
        $U.doneResult.Text = "The shortcut `"$($State.Game)`" is on your desktop."
    } catch {
        Write-AppLog $_.Exception.ToString()
        $U.doneResult.ForeColor = $C.Danger
        $U.doneResult.Text = "The shortcut could not be made: $($_.Exception.Message)"
    }
})
$U.another.Add_Click({
    Reset-Patches; $State.Image = ''; $State.TexPack = ''; $State.TexPackTouched = $false
    $U.fileName.Text = 'No disc image chosen yet.'; $U.fileName.ForeColor = $C.Muted
    $U.filePath.Text = 'An .iso from a PS2 disc you own (or .bin + .cue, or .chd), or a .zip or .7z file that holds one.'
    $U.imageError.Text = ''; $U.name.Text = ''
    $U.chooseSub.Text = 'Pick your disc, choose extras if you like, then press Build.'
    Show-Screen 'choose'
})
# My games goes back to the list of games on the first screen (the window's own X still closes the app).
$U.myGames.Add_Click({ Show-Screen 'welcome' })

$form.Add_FormClosing({
    param($sender, $e)
    if ($State.Patch.Run) { Stop-PatchRun }
    if ($State.UpdateJob -and $State.UpdateJob.Mode -eq 'download' -and -not $State.Restarting) { Close-UpdateJob }
    if ($State.Build -and $State.Build.Child) {
        $answer = [Windows.Forms.MessageBox]::Show('A build is still running. Stop it and close the app?', $AppTitle, 'YesNo', 'Question')
        if ($answer -ne 'Yes') { $e.Cancel = $true; return }
        $timer.Stop()
        Stop-Child $State.Build.Child
    }
})
# Esc goes back one screen (a CancelButton would close the whole window, so it is done by hand).
$form.KeyPreview = $true
$form.Add_KeyDown({
    param($sender, $e)
    if ($e.KeyCode -ne 'Escape') { return }
    if ($P['choose'].Visible) { $e.Handled = $true; $U.chooseBack.PerformClick() }
    elseif ($P['patches'].Visible) { $e.Handled = $true; $U.patchesDone.PerformClick() }
    elseif ($P['texpack'].Visible) { $e.Handled = $true; $U.texDone.PerformClick() }
    elseif ($P['report'].Visible) { $e.Handled = $true; $U.reportBack.PerformClick() }
    elseif ($P['done'].Visible) { $e.Handled = $true; $U.myGames.PerformClick() }
})
$form.Add_Shown({ $form.Activate() })
# The game window was in front while it recorded vector programs: look again when this window comes back.
$form.Add_Activated({ try { Update-FasterOffers } catch { Write-AppLog $_.Exception.ToString() } })

# Leftovers of an update that was stopped half way (nothing of them is used), then the quiet look for a newer version.
foreach ($leftover in 'new', 'old') { try { Remove-Item -LiteralPath (Join-Path $UpdateDir $leftover) -Recurse -Force -ErrorAction Stop } catch { } }
try { Get-ChildItem -LiteralPath $UpdateDir -File -ErrorAction Stop | Where-Object { $_.Name -like 'download*' } | Remove-Item -Force } catch { }
Start-UpdateCheck
Show-Screen 'welcome'
[void]$form.ShowDialog()
Close-UpdateJob
$timer.Dispose()

}
catch {
    Show-Fatal $_.Exception.ToString()
    exit 1
}
