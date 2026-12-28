# The problem report of the app's "Send a report" button. Dot-sourced by app.ps1; functions only, nothing runs here.
#
# What it does: builds one plain text from a game's folder (the game and its disc code, the app version, Windows, processor, graphics card,
# switches.txt, how the last build ended, the important lines of the game's newest log, the newest F9 report's info.txt) and takes out what
# could name the player (Hide-Private). The app shows that text in a box, and only when the player presses Send does app\report-send.ps1
# send it to the project's report inbox. Nothing here sends or opens anything, and nothing here reads files outside
# the game's folder except the app's own version file, games\app.log and the runner's fallback log folder in %TEMP%.
#
# Needs from app.ps1 (optional, for tests): Hide-Home (log-names). Everything else is passed in.

$ReportMaxChars = 40000      # the whole report; the report inbox takes about 60,000 bytes of it (app\report-send.ps1)
$ReportLogMaxChars = 26000   # the log part of it
$ReportLineMaxChars = 400    # one log line
$ReportHeadLines = 45        # the start of the log: how the game was started, the PC, the graphics card
$ReportTailLines = 80        # the end of the log: what happened last (a crash report, the thread list of a hang)
$ReportCrashLines = 12       # the lines right after a stop: the main thread, who called it (ra, its stack) and the other threads

# Lines worth keeping wherever they stand in the log: problems, and the summary lines that tell what the game did.
$ReportImportant = New-Object Text.RegularExpressions.Regex(
    '(?i)unhandled|missing|unknown|unsupported|not supported|not implemented|unimplemented|error|fail|crash|stuck|\bhang|exception|assert|' +
    'warning|unmapped|invalid|illegal|timed? ?out|gave up|no answer|abort|overflow|cannot|could not|can''t|not found|stopped|dropped|' +
    'ran dry|too slow|^\[(sys|mem|ee|interp|crash|switches|env|run|wait-stats|batch|spin|pace|stats|vif[01]|xgkick)\]|^\[dma\] stall',
    [Text.RegularExpressions.RegexOptions]'CultureInvariant')

# The lines a stop begins with. What follows them is always kept: a game with many IOP threads pushes it out of the last 80 lines.
$ReportStop = New-Object Text.RegularExpressions.Regex('^\[ee\] (halted:|stopped at |no translated code at )',
    [Text.RegularExpressions.RegexOptions]'CultureInvariant')

# Disc code -> region, from the code's prefix (the second letter pair of SLUS, SCES, ...).
function Get-ReportRegion([string]$code) {
    if ($code -notmatch '^(S[CL]|PB|PA)([A-Z]{2})') { return '' }
    switch ($Matches[2]) {
        { $_ -in 'US' } { 'USA' }
        { $_ -in 'ES', 'ED' } { 'Europe' }
        { $_ -in 'PS', 'PM', 'AJ', 'CJ', 'PH' } { 'Japan or Asia' }
        { $_ -in 'KA', 'KH' } { 'Korea' }
        default { '' }
    }
}

# The redaction pass. On top of Hide-Home (this PC's home folder as ~), and for logs written on another PC too:
# any user folder (C:\Users\<name>, /home/<name>, /Users/<name>, /c/Users/<name>), the company of a work OneDrive, other folders outside the
# home (only the drive and the file name stay), network shares, the account and computer name as words, e-mail addresses, Windows user
# SIDs, IPv4 and MAC addresses. PS2 paths (cdrom0:\..., mc0:/..., host:...) are not touched: a letter or digit stands before their colon.
function Hide-Private([string]$text) {
    if ([string]::IsNullOrEmpty($text)) { return $text }
    $o = [Text.RegularExpressions.RegexOptions]'IgnoreCase, CultureInvariant'
    $R = [Text.RegularExpressions.Regex]
    if (Get-Command Hide-Home -ErrorAction SilentlyContinue) { $text = Hide-Home $text }
    # user folders of any account (also a log made on another PC, or under another account)
    $text = $R::Replace($text, '(?<![\w.~$\\/-])[a-z]:[\\/](?:users|documents and settings)[\\/][^\\/\r\n"''<>|:*?]+', '~', $o)
    $text = $R::Replace($text, '(?<![\w.~$\\/-])/(?:[a-z]/users|home|users)/[^/\s"''<>|:*?]+', '~', $o)
    # a work OneDrive is named after the company ("OneDrive - Contoso")
    $text = $R::Replace($text, 'OneDrive - [^\\/\r\n"''<>|:*?]+', 'OneDrive - <org>', $o)
    # network shares: \\server\share
    $text = $R::Replace($text, '(?<![\w\\])\\\\[\w.$-]+\\[^\\\s"''<>|]+', '\\<server>\<share>', $o)
    # any other folder path with a drive letter: keep the drive and the last part (a disc image's file name), drop the folders
    $text = $R::Replace($text, '(?<![\w~$])([a-z]):[\\/](?:[^\\/\r\n"''<>|:*?]+[\\/])+', '$1:\...\', $o)
    # the account, its domain and the computer name, as whole words (3 letters or more, so short words of the log stay)
    foreach ($pair in @(@($env:USERNAME, '<user>'), @($env:USERDOMAIN, '<pc>'), @($env:COMPUTERNAME, '<pc>'))) {
        $word = [string]$pair[0]
        if ($word.Length -ge 3) { $text = $R::Replace($text, '(?<![\w])' + $R::Escape($word) + '(?![\w])', $pair[1], $o) }
    }
    $text = $R::Replace($text, '[\w.+-]+@[\w-]+(?:\.[\w-]+)+', '<e-mail>', $o)
    $text = $R::Replace($text, '\bS-1-\d{1,2}(?:-\d+){1,14}\b', '<sid>', $o)
    $text = $R::Replace($text, '(?<![\w.])(?:(?:25[0-5]|2[0-4]\d|1?\d?\d)\.){3}(?:25[0-5]|2[0-4]\d|1?\d?\d)(?![\w.])', '<ip>', $o)
    $text = $R::Replace($text, '(?<![\w:-])(?:[0-9a-f]{2}[:-]){5}[0-9a-f]{2}(?![\w:-])', '<mac>', $o)
    $text
}

# The important lines of a log: the start, the end, and in between the lines that say something went wrong or sum something up. A line that
# repeats with other numbers (a [dma] trace, a [batch] line per frame) is kept only the first time and the last two times, with a count.
function Select-LogLines([string[]]$lines, [int]$head = $ReportHeadLines, [int]$tail = $ReportTailLines, [int]$maxChars = $ReportLogMaxChars) {
    $n = $lines.Count
    if ($n -eq 0) { return '(the log is empty)' }
    $keep = New-Object 'bool[]' $n
    for ($i = 0; $i -lt [Math]::Min($head, $n); $i++) { $keep[$i] = $true }
    for ($i = [Math]::Max(0, $n - $tail); $i -lt $n; $i++) { $keep[$i] = $true }
    # in between: important lines, grouped by their shape (numbers and hex replaced)
    $groups = @{}
    $order = New-Object 'Collections.Generic.List[string]'
    for ($i = $head; $i -lt $n - $tail; $i++) {
        if (-not $ReportImportant.IsMatch($lines[$i])) { continue }
        $shape = [Text.RegularExpressions.Regex]::Replace($lines[$i], '0x[0-9a-fA-F]+|[0-9a-fA-F]{8,}|\d+(\.\d+)?', '#')
        if (-not $groups.ContainsKey($shape)) { $groups[$shape] = New-Object 'Collections.Generic.List[int]'; $order.Add($shape) }
        $groups[$shape].Add($i)
    }
    $more = @{}   # line index -> how many lines like it were left out before it
    foreach ($shape in $order) {
        $at = $groups[$shape]
        $keep[$at[0]] = $true
        if ($at.Count -ge 2) { $keep[$at[$at.Count - 1]] = $true }
        if ($at.Count -ge 3) { $keep[$at[$at.Count - 2]] = $true }
        if ($at.Count -gt 3) { $more[$at[$at.Count - 2]] = $at.Count - 3 }
    }
    # what follows a stop, and the line before it (where the game jumped to), for the first three such lines (a crash writes one to three)
    $stops = 0
    for ($i = 0; $i -lt $n -and $stops -lt 3; $i++) {
        if (-not $ReportStop.IsMatch($lines[$i])) { continue }
        $stops++
        for ($k = [Math]::Max(0, $i - 1); $k -le [Math]::Min($n - 1, $i + $ReportCrashLines); $k++) { $keep[$k] = $true }
    }
    # a single line between two kept ones is shown: its marker would be longer than the line
    for ($i = 1; $i -lt $n - 1; $i++) { if (-not $keep[$i] -and $keep[$i - 1] -and $keep[$i + 1] -and -not $more.ContainsKey($i + 1)) { $keep[$i] = $true } }
    $out = New-Object Text.StringBuilder
    $gap = 0
    for ($i = 0; $i -lt $n; $i++) {
        if (-not $keep[$i]) { $gap++; continue }
        if ($gap -gt 0) { [void]$out.AppendLine("    [... $gap line$(if ($gap -ne 1) { 's' }) left out ...]"); $gap = 0 }
        if ($more.ContainsKey($i)) { [void]$out.AppendLine("    [... $($more[$i]) more lines like the next one were left out ...]") }
        $line = $lines[$i]
        if ($line.Length -gt $ReportLineMaxChars) { $line = $line.Substring(0, $ReportLineMaxChars) + ' [...]' }
        [void]$out.AppendLine($line)
    }
    if ($gap -gt 0) { [void]$out.AppendLine("    [... $gap line$(if ($gap -ne 1) { 's' }) left out ...]") }
    $text = $out.ToString()
    if ($text.Length -gt $maxChars) {
        # too long even so: keep the start and the end of the selection, they matter most
        $half = [int]($maxChars / 2) - 60
        $text = $text.Substring(0, $half) + "`r`n    [... the middle is left out: the report has a size limit ...]`r`n" + $text.Substring($text.Length - $half)
    }
    $text
}

# Windows, processor, graphics card (with driver) and memory, read from Windows itself. Only the names of the parts: no serial numbers,
# no computer name.
function Get-ReportSystem {
    $s = @{ Os = ''; OsShort = ''; Cpu = ''; Gpu = ''; Ram = '' }
    try {
        $os = Get-CimInstance Win32_OperatingSystem -ErrorAction Stop
        $s.Os = ('{0} {1}' -f ($os.Caption -replace '^Microsoft\s+', ''), $os.Version).Trim()
        if ($os.Caption -match 'Windows (1[01])') { $s.OsShort = "Windows $($Matches[1])" }
        $s.Ram = '{0} GB' -f [Math]::Round($os.TotalVisibleMemorySize / 1MB)
    } catch { }
    # The processor's name from the registry (the same text Win32_Processor shows, which alone took 2.7 s of the 3 s on a laptop)
    try { $s.Cpu = ([string](Get-ItemProperty -LiteralPath 'HKLM:\HARDWARE\DESCRIPTION\System\CentralProcessor\0' -ErrorAction Stop).ProcessorNameString -replace '\s+', ' ').Trim() } catch { }
    if (-not $s.Cpu) { try { $s.Cpu = ((Get-CimInstance Win32_Processor -ErrorAction Stop | Select-Object -First 1).Name -replace '\s+', ' ').Trim() } catch { } }
    try {
        $s.Gpu = (@(Get-CimInstance Win32_VideoController -ErrorAction Stop | Where-Object { $_.Name } | ForEach-Object {
            if ($_.DriverVersion) { "$($_.Name) (driver $($_.DriverVersion))" } else { $_.Name }
        }) -join '; ')
    } catch { }
    $s
}

# The app's version: the commit an update installed (tools\update\installed.txt), or the commit of a git clone. scripts/port.sh finds the
# same text for the game's program (project_version there): change both together, tests/build_stamp.py compares them.
function Get-ReportVersion([string]$root) {
    try {
        $file = Join-Path $root 'tools\update\installed.txt'
        if (Test-Path -LiteralPath $file) { $t = ([string](Get-Content -LiteralPath $file -Raw)).Trim(); if ($t -match '^[0-9a-f]{40}$') { return $t.Substring(0, 10) } }
    } catch { }
    $git = Join-Path $root '.git'
    if (-not (Test-Path -LiteralPath $git)) { return 'unknown (a copy from the zip that was never updated)' }
    try {
        if (Test-Path -LiteralPath $git -PathType Leaf) {   # a git worktree: the file names the folder
            $git = (Get-Content -LiteralPath $git -Raw).Trim() -replace '^gitdir: ', ''
            if (-not [IO.Path]::IsPathRooted($git)) { $git = Join-Path $root $git }
        }
        $common = $git
        $file = Join-Path $git 'commondir'
        if (Test-Path -LiteralPath $file) {
            $common = (Get-Content -LiteralPath $file -Raw).Trim()
            if (-not [IO.Path]::IsPathRooted($common)) { $common = Join-Path $git $common }
        }
        $t = (Get-Content -LiteralPath (Join-Path $git 'HEAD') -Raw -ErrorAction Stop).Trim()
        if ($t -match '^ref: (refs/.+)$') {
            $ref = $Matches[1]
            $t = ''
            $file = Join-Path $common $ref
            $packed = Join-Path $common 'packed-refs'
            if (Test-Path -LiteralPath $file) { $t = (Get-Content -LiteralPath $file -Raw).Trim() }
            elseif (Test-Path -LiteralPath $packed) {
                foreach ($line in Get-Content -LiteralPath $packed) { if ($line -ceq ($line.Split(' ')[0] + " $ref")) { $t = $line.Split(' ')[0]; break } }
            }
        }
        if ($t -match '^[0-9a-f]{40}$') { return "git $($t.Substring(0, 10))" }
    } catch { }
    'git (commit unknown)'
}

# The version a built game's program comes from (app.json, written when its build ended), and a hint when that is not the app's: an update
# changes the app, a game keeps its program until it is built again. An app.json without it was written before the app kept the version.
function Get-ReportBuiltWith([string]$built, [string]$app) {
    if ($built -and $built -ceq $app) { return "$built (the same as the app)" }
    $hint = "NOT the app's version ($app). 'Build my games again' gives the game the app's fixes."
    if ($built) { "$built, $hint" } else { "an older version (not noted), $hint" }
}

# The lines of a file that a running game may still be writing to (its log): ReadAllLines lets no other program write and so fails on such
# a file, and a report sent while the game runs said "the log is empty".
function Read-ReportLines([string]$file) {
    $stream = $null
    try {
        $stream = New-Object IO.FileStream($file, [IO.FileMode]::Open, [IO.FileAccess]::Read, ([IO.FileShare]::ReadWrite -bor [IO.FileShare]::Delete))
        $text = (New-Object IO.StreamReader($stream, (New-Object Text.UTF8Encoding($false)))).ReadToEnd()
        if (-not $text) { return @() }
        return ($text -replace '\r\n?', "`n" -replace '\n\z', '').Split("`n")
    } catch { return @() } finally { if ($stream) { $stream.Dispose() } }
}

# The report of one game. $gameDir is games\<name>, $root the app folder. Returns a table: Text (the report), and Name, Code, Region, Os,
# Pc, Picture (the path of the newest F9 picture, if any; never sent). Send-ReportOnline sends only Name, Code and Text.
function New-ProblemReport([string]$gameDir, [string]$root, $system = $null) {
    $name = Split-Path -Leaf $gameDir
    if ($null -eq $system) { $system = Get-ReportSystem }
    $r = @{ Name = $name; Code = ''; Region = ''; Os = $system.OsShort; Pc = ''; Picture = ''; LogFile = ''; Text = '' }
    $game = $null
    try { $game = Get-Content -LiteralPath (Join-Path $gameDir 'app.json') -Raw -Encoding UTF8 | ConvertFrom-Json } catch { }

    # the newest log of the game (or of the runner's fallback folder, when the game could not write into its own)
    $logs = @()
    $own = Join-Path $gameDir 'logs'
    if (Test-Path -LiteralPath $own -PathType Container) { $logs += @(Get-ChildItem -LiteralPath $own -Filter 'ps2run_*.log' -File -ErrorAction SilentlyContinue) }
    $fallback = Join-Path ([IO.Path]::GetTempPath()) 'ps2run-logs'
    if (Test-Path -LiteralPath $fallback -PathType Container) {
        # every game writes there, so only a log whose command line names this game's memory card
        $card = '--memcard "?(?:[^"]*[\\/])?' + [Text.RegularExpressions.Regex]::Escape($name) + '\.ps2'
        $logs += @(Get-ChildItem -LiteralPath $fallback -Filter 'ps2run_*.log' -File -ErrorAction SilentlyContinue | Where-Object {
            (@(Get-Content -LiteralPath $_.FullName -TotalCount 5 -ErrorAction SilentlyContinue) -join "`n") -match $card })
    }
    $log = $logs | Sort-Object LastWriteTime -Descending | Select-Object -First 1
    $lines = @()
    if ($log) { $lines = @(Read-ReportLines $log.FullName); $r.LogFile = $log.FullName }

    # disc code: the [run] line of the log names the program first; else the program the app built
    foreach ($line in $lines | Select-Object -First 10) {
        if ($line -match '^\[run\] started with: \S+\s+([A-Z]{4}_\d{3}\.\d{2})') { $r.Code = $Matches[1]; break }
    }
    if (-not $r.Code -and $game -and $game.elf) { if ((Split-Path -Leaf ([string]$game.elf)) -match '([A-Z]{4}_\d{3}\.\d{2})') { $r.Code = $Matches[1] } }
    $r.Region = Get-ReportRegion $r.Code
    foreach ($line in $lines | Select-Object -First 60) {
        if (-not $system.Cpu -and $line -match '^\[cpu\] ([^:]+)') { $system.Cpu = $Matches[1] }
        if (-not $system.Gpu -and $line -match '^\[gpu\] (.+ on .+)$') { $system.Gpu = $Matches[1] }
    }
    $r.Pc = (@($system.Cpu, (($system.Gpu -split ';')[0] -replace '\s*\(driver [^)]*\)', '')) | Where-Object { $_ }) -join ', '

    $t = New-Object Text.StringBuilder
    $add = { param([string]$label, [string]$value) [void]$t.AppendLine(('{0,-14}{1}' -f $label, $value)) }
    [void]$t.AppendLine('Problem report from the PS2 Native Recomp app (the player read this text before sending it)')
    [void]$t.AppendLine('')
    & $add 'Game:' ("$name" + $(if ($r.Code) { ", $($r.Code)" }) + $(if ($r.Region) { " ($($r.Region))" }))
    $appVersion = Get-ReportVersion $root
    & $add 'App version:' $appVersion
    & $add 'Windows:' $system.Os
    & $add 'Processor:' $system.Cpu
    & $add 'Graphics:' $system.Gpu
    & $add 'Memory:' $system.Ram
    if ($game) {
        $extras = @()
        if ([string]$game.widescreen) { $extras += 'widescreen' }
        if ($game.sections) { $extras += "$(@($game.sections).Count) PCSX2 patch section(s)" }
        & $add 'Built:' ($(if ($game.built) { [string]$game.built } else { 'not finished' }) + $(if ($game.took) { ", took $($game.took) s" }))
        if ($game.built) {
            $noted = $game.PSObject.Properties['version']
            & $add 'Built with:' (Get-ReportBuiltWith $(if ($noted) { [string]$noted.Value } else { '' }) $appVersion)
        }
        & $add 'Extras:' $(if ($extras.Count) { $extras -join ', ' } else { 'none' })
    } else {
        & $add 'Built:' 'never finished (no app.json)'
    }

    # switches.txt (and switches.txt.txt, what Notepad makes of it)
    foreach ($file in 'switches.txt', 'switches.txt.txt') {
        $path = Join-Path $gameDir $file
        if (-not (Test-Path -LiteralPath $path)) { continue }
        $set = @(Read-ReportLines $path | ForEach-Object { $_.Trim() } | Where-Object { $_ -and -not $_.StartsWith('#') } | Select-Object -First 30 |
                 ForEach-Object { if ($_.Length -gt 200) { $_.Substring(0, 200) + ' [...]' } else { $_ } })
        & $add 'Switches:' $(if ($set.Count) { "$file`: " + ($set -join '  ') } else { "$file is empty" })
    }

    # the last build: build.log written after app.json means it did not finish (failed or cancelled). A first build that fails has no
    # "built" time at all: the app writes app.json when it starts, so a build that stops within two minutes would otherwise count as done.
    $buildLog = Join-Path $gameDir 'build.log'
    $appJson = Join-Path $gameDir 'app.json'
    if (Test-Path -LiteralPath $buildLog) {
        $finished = $game -and $game.built -and (Test-Path -LiteralPath $appJson) -and
                    ((Get-Item -LiteralPath $appJson).LastWriteTime -ge (Get-Item -LiteralPath $buildLog).LastWriteTime.AddSeconds(-120))
        if (-not $finished) {
            $b = @(Read-ReportLines $buildLog)
            [void]$t.AppendLine('')
            [void]$t.AppendLine("--- The last build did not finish: its log ($($b.Count) lines, the important ones) ---")
            [void]$t.AppendLine((Select-LogLines $b 15 40 8000))
        }
    }

    # what the app noted about this game (a crash code, a game that stopped before it wrote a log)
    $appLog = Join-Path (Split-Path -Parent $gameDir) 'app.log'
    if (Test-Path -LiteralPath $appLog) {
        $mine = @(Read-ReportLines $appLog | Where-Object { $_ -like "*'$name'*" } | Select-Object -Last 8)
        if ($mine.Count) {
            [void]$t.AppendLine('')
            [void]$t.AppendLine('--- What the app noted about this game (games\app.log) ---')
            foreach ($line in $mine) { [void]$t.AppendLine($line) }
        }
    }

    [void]$t.AppendLine('')
    if ($log) {
        [void]$t.AppendLine("--- The game's newest log, $($log.Name) ($($lines.Count) lines; the start, the end, and the lines in between that matter) ---")
        [void]$t.AppendLine((Select-LogLines $lines))
    } else {
        [void]$t.AppendLine("--- No log of the game was found (the game may have stopped before it could write one) ---")
    }

    # the newest F9 report, if it was made after the newest log began (the same run): its info.txt has the threads and the sound summary
    $reports = Join-Path $gameDir 'reports'
    if (Test-Path -LiteralPath $reports -PathType Container) {
        $dir = Get-ChildItem -LiteralPath $reports -Directory -ErrorAction SilentlyContinue | Sort-Object LastWriteTime -Descending | Select-Object -First 1
        if ($dir -and (-not $log -or $dir.LastWriteTime -ge $log.CreationTime.AddSeconds(-5))) {
            $info = Join-Path $dir.FullName 'info.txt'
            if (Test-Path -LiteralPath $info) {
                $il = @(Read-ReportLines $info)
                [void]$t.AppendLine('')
                [void]$t.AppendLine("--- The F9 report of that run, info.txt ($($il.Count) lines) ---")
                [void]$t.AppendLine((Select-LogLines $il 160 0 9000))
            }
            $pic = Join-Path $dir.FullName 'picture.png'
            if (Test-Path -LiteralPath $pic) { $r.Picture = $pic }
        }
    }

    $text = Hide-Private $t.ToString()
    if ($text.Length -gt $ReportMaxChars) { $text = $text.Substring(0, $ReportMaxChars - 80) + "`r`n[... the rest is left out: the report has a size limit ...]`r`n" }
    $r.Text = $text
    $r
}
