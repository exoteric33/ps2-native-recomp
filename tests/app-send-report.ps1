# Tests the app's problem report (app\report.ps1): what it keeps of a log, and that nothing in it can name the player.
# No window, no game, no network. Run:  powershell -NoProfile -File tests\app-send-report.ps1        (prints "app send-report: 0 failed")
#
# With real logs (kept out of git): -Log <ps2run_*.log> [-Info <info.txt>] [-Out <file>]. The log is copied into a scratch game folder, the
# report is built from it, and every account name the raw log names in a user folder (C:\Users\<name>, /home/<name>) must be gone, as must
# this PC's account and computer name. -Out writes the report, to look at.
param([string[]]$Log = @(), [string]$Info = '', [string]$Out = '')
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version 2
$app = Get-Content -LiteralPath (Join-Path $PSScriptRoot '..\app\app.ps1') -Raw
foreach ($name in 'New-HomePattern', 'Hide-Home', 'Get-GameFile', 'New-GameRecord', 'Read-Game', 'Write-Game') {
    $fn = [regex]::Match($app, '(?ms)^function ' + $name + '\b.*?^}\r?$')
    if (-not $fn.Success) { throw "$name not found in app.ps1" }
    . ([scriptblock]::Create($fn.Value))
}
. (Join-Path $PSScriptRoot '..\app\report.ps1')
. (Join-Path $PSScriptRoot '..\app\report-send.ps1')

$failed = 0
function Check([string]$label, [bool]$ok, [string]$detail = '') {
    if (-not $ok) { $script:failed++; "FAIL: $label $detail" }
}
function Same([string]$label, [string]$got, [string]$want) {
    if ($got -cne $want) { $script:failed++; "FAIL: $label`n  got:  $got`n  want: $want" }
}
$fakeSystem = @{ Os = 'Windows 11 Home 10.0.26200'; OsShort = 'Windows 11'; Cpu = 'Some CPU 8 cores'; Gpu = 'Some GPU (driver 32.0.101.6874)'; Ram = '16 GB' }
$scratch = Join-Path ([IO.Path]::GetTempPath()) ('ps2-send-report-' + [guid]::NewGuid().ToString('N').Substring(0, 8))

if ($Log.Count -gt 0) {
    # ---- real logs ----
    $HomePattern = New-HomePattern
    try {
        foreach ($file in $Log) {
            $raw = [IO.File]::ReadAllText($file)
            $names = @([regex]::Matches($raw, '(?i)(?:[a-z]:[\\/](?:users|documents and settings)[\\/]|/(?:home|users)/)([^\\/\r\n"'']+)') | ForEach-Object { $_.Groups[1].Value } | Sort-Object -Unique)
            $gameDir = Join-Path $scratch 'games\SAMPLE'
            New-Item -ItemType Directory -Force -Path (Join-Path $gameDir 'logs') | Out-Null
            Copy-Item -LiteralPath $file -Destination (Join-Path $gameDir 'logs\ps2run_2026-01-01_00-00-00.log')
            if ($Info) {
                $rep = Join-Path $gameDir 'reports\2026-01-01_00-00-10_f000100'
                New-Item -ItemType Directory -Force -Path $rep | Out-Null
                Copy-Item -LiteralPath $Info -Destination (Join-Path $rep 'info.txt')
            }
            $r = New-ProblemReport $gameDir $scratch $fakeSystem
            $leaks = @($names + @($env:USERNAME, $env:COMPUTERNAME) | Where-Object { $_ -and $_.Length -ge 3 -and $_ -ne 'Public' -and $r.Text.IndexOf($_, [StringComparison]::OrdinalIgnoreCase) -ge 0 })
            Check "no account or computer name in the report of $([IO.Path]::GetFileName($file))" ($leaks.Count -eq 0) ('(' + $leaks.Count + ' found)')
            Check 'no user folder left' ($r.Text -notmatch '(?i)[a-z]:[\\/]users[\\/][^\\/~]') ''
            Check 'size cap' ($r.Text.Length -le $ReportMaxChars) "($($r.Text.Length) characters)"
            "$([IO.Path]::GetFileName($file)): $(($raw -split "`n").Count) lines in, $(($r.Text -split "`n").Count) lines / $($r.Text.Length) characters out, $($names.Count) account name(s) in the raw log, code $($r.Code) $($r.Region)"
            if ($Out) { [IO.File]::WriteAllText($Out, $r.Text, (New-Object Text.UTF8Encoding($false))) }
            Remove-Item -LiteralPath $scratch -Recurse -Force
        }
    } finally { if (Test-Path -LiteralPath $scratch) { Remove-Item -LiteralPath $scratch -Recurse -Force } }
    "app send-report: $failed failed"
    exit $(if ($failed) { 1 } else { 0 })
}

# ---- the report screen opens nothing: no browser, no mail program, no folder window ----
foreach ($gone in 'Get-ReportIssueUrl', 'Get-ReportMailUrl', 'Open-ReportPlace') {
    Check "$gone is gone" (-not (Get-Command $gone -ErrorAction SilentlyContinue))
}
$appText = Get-Content -LiteralPath (Join-Path $PSScriptRoot '..\app\app.ps1') -Raw
foreach ($f in 'report.ps1', 'report-send.ps1') {
    $code = Get-Content -LiteralPath (Join-Path $PSScriptRoot "..\app\$f") -Raw
    Check "$f opens nothing" ($code -notmatch '(?i)Process\]::Start|Start-Process|\bmailto:|Clipboard|github\.com|Invoke-Item|explorer')
}
# the test switch PS2APP_REPORT_TEST takes only an address on this PC; anything else keeps the real inbox
$sendFile = Join-Path $PSScriptRoot '..\app\report-send.ps1'
$realInbox = $ReportInboxUrl
$savedTest = $env:PS2APP_REPORT_TEST
try {
    foreach ($try in @(@{ U = 'http://127.0.0.1:9/report'; Local = $true }, @{ U = 'http://localhost:8765/report'; Local = $true },
                       @{ U = 'https://example.com/report'; Local = $false }, @{ U = 'http://127.0.0.1.example.com:80/report'; Local = $false },
                       @{ U = 'http://127.0.0.1:80@example.com/report'; Local = $false })) {
        $env:PS2APP_REPORT_TEST = $try.U
        $got = & { . $sendFile; $ReportInboxUrl }
        $want = if ($try.Local) { $try.U } else { $realInbox }
        Check "PS2APP_REPORT_TEST=$($try.U) -> $(if ($try.Local) { 'used' } else { 'ignored' })" ($got -eq $want) "(got $got)"
    }
} finally { $env:PS2APP_REPORT_TEST = $savedTest }
Check 'app.ps1 has no mailto or issue address' ($appText -notmatch '(?i)mailto:|/issues/new|ReportMail\b|ReportRepo\b|Open-ReportPlace|Get-ReportIssueUrl|Get-ReportMailUrl')
# every process the app starts (the game, the build steps, the pack's folder, the restart): none of them is an address
foreach ($m in [regex]::Matches($appText, '(?m)^.*(Process\]::Start|Start-Process).*$')) {
    Check 'no process start with an address' ($m.Value -notmatch '(?i)https?:|mailto:|\$url\b') $m.Value.Trim()
}
# the report screen's own code (its controls, and Get-ReportGames to the Ctrl+A of its boxes) starts no process at all
$screen = [regex]::Match($appText, '(?ms)^\$w = \$P\[''report''\].*?^function Show-Screen').Value + [regex]::Match($appText, '(?ms)^function Get-ReportGames.*?reportNote\.Add_KeyDown').Value
Check 'the report screen code was found' ($screen.Length -gt 3000) "($($screen.Length))"
Check 'the report screen starts no process' ($screen -notmatch '(?i)Process\]::Start|Start-Process|Invoke-Item|Clipboard')
Check 'the report screen sends with Start-ReportOnline' ($screen -match 'Start-ReportOnline \$State\.Report \$U\.reportNote\.Text' -and $screen -match 'Receive-ReportOnline')
Check 'the privacy line is on the screen' ($screen.Contains("'Sends this report to the developer. No private information is in it, and nothing is sent until you press Send.'"))

$saved = @{}
foreach ($v in 'USERPROFILE', 'USERNAME', 'COMPUTERNAME', 'USERDOMAIN', 'PS2_LOG_FULL_PATHS') { $saved[$v] = [Environment]::GetEnvironmentVariable($v) }
try {
    $env:PS2_LOG_FULL_PATHS = $null
    $env:USERPROFILE = 'C:\Users\alname'
    $env:USERNAME = 'alname'
    $env:COMPUTERNAME = 'DESKTOP-QX7Z'
    $env:USERDOMAIN = 'DESKTOP-QX7Z'
    $HomePattern = New-HomePattern

    # ---- the redaction, one rule at a time ----
    Same 'own home' (Hide-Private 'C:\Users\alname\Desktop\app\games\x\logs\a.log') '~\Desktop\app\games\x\logs\a.log'
    Same 'own home, forward slashes' (Hide-Private 'with C:/Users/alname/Desktop/app/tools/clang++.exe, into') 'with ~/Desktop/app/tools/clang++.exe, into'
    Same 'another account' (Hide-Private '[disc] C:\Users\lsx\Desktop\a b\games\M\disc.iso: 736 files') '[disc] ~\Desktop\a b\games\M\disc.iso: 736 files'
    Same 'another account with a blank' (Hide-Private 'C:\Users\Max Mustermann\Desktop\x') '~\Desktop\x'
    Same 'Linux and macOS homes' (Hide-Private '/home/bob/ps2/x and /Users/carol/y') '~/ps2/x and ~/y'
    Same 'git bash home' (Hide-Private 'cd /c/Users/dave/Desktop') 'cd ~/Desktop'
    Same 'old Windows home' (Hide-Private 'D:\Documents and Settings\erin\x') '~\x'
    Same 'work OneDrive' (Hide-Private '~\OneDrive - Contoso Ltd\Desktop\x') '~\OneDrive - <org>\Desktop\x'
    Same 'folders outside the home' (Hide-Private '--disc "D:\Private Stuff\PS2\God of War II.iso" --x') '--disc "D:\...\God of War II.iso" --x'
    Same 'network share' (Hide-Private 'from \\NAS-ROOM\games\gow.iso') 'from \\<server>\<share>\gow.iso'
    Same 'PS2 paths stay' (Hide-Private 'cdrom0:\IRX\IOPRP271.IMG mc0:/BASLUS-20946/x host:foo rom0:UDNL') 'cdrom0:\IRX\IOPRP271.IMG mc0:/BASLUS-20946/x host:foo rom0:UDNL'
    Same 'account name as a word' (Hide-Private 'logged in as alname, alnames stays') 'logged in as <user>, alnames stays'
    Same 'computer name' (Hide-Private 'host desktop-qx7z here') 'host <pc> here'
    Same 'e-mail' (Hide-Private 'mail zed.q+ps2@example.co.uk now') 'mail <e-mail> now'
    Same 'SID' (Hide-Private 'owner S-1-5-21-3623811015-3361044348-30300820-1013 x') 'owner <sid> x'
    Same 'IPv4' (Hide-Private 'peer 192.168.1.20 port') 'peer <ip> port'
    Same 'versions are not addresses' (Hide-Private 'driver 32.0.101.6874, Windows 10.0.26200, 1.2.3') 'driver 32.0.101.6874, Windows 10.0.26200, 1.2.3'
    Same 'MAC' (Hide-Private 'mac 3C-52-82-AB-CD-EF.') 'mac <mac>.'
    Same 'ordinary log lines stay' (Hide-Private '[gpu] NVIDIA GeForce RTX 5050 () on Direct3D 12') '[gpu] NVIDIA GeForce RTX 5050 () on Direct3D 12'

    # ---- regions ----
    Same 'USA' (Get-ReportRegion 'SLUS_209.46') 'USA'
    Same 'Europe' (Get-ReportRegion 'SCES_524.60') 'Europe'
    Same 'Japan' (Get-ReportRegion 'SLPM_660.01') 'Japan or Asia'
    Same 'none' (Get-ReportRegion '') ''

    # ---- a whole report from a made-up game folder ----
    $games = Join-Path $scratch 'games'
    $gameDir = Join-Path $games 'MyGame'
    New-Item -ItemType Directory -Force -Path (Join-Path $gameDir 'logs') | Out-Null
    $home1 = 'C:\Users\alname\Desktop\ps2-native-recomp-main'
    '{"name":"MyGame","built":"2026-12-01T10:00:00","took":"900","elf":"games/MyGame/disc/SLES_530.08","widescreen":"1","sections":["16:9"]}' |
        Set-Content -LiteralPath (Join-Path $gameDir 'app.json') -Encoding UTF8
    "# my switches`r`nPS2_WAIT_STATS=1`r`nPS2_NOTE=C:\Users\alname\notes.txt" | Set-Content -LiteralPath (Join-Path $gameDir 'switches.txt') -Encoding UTF8
    $lines = New-Object 'Collections.Generic.List[string]'
    $lines.Add("[log] this log is also written to $home1\games\MyGame\logs\ps2run_x.log")
    $lines.Add('[run] started with: ps2run.exe SLES_530.08 --disc disc.iso --window --memcard MyGame.ps2')
    $lines.Add('[cpu] Fast CPU: 24 cores')
    $lines.Add("[keys] $home1\games\MyGame\keys.ini: read, 0 problems")
    for ($i = 0; $i -lt 60; $i++) { $lines.Add("[loadfile] cdrom0:\IRX\MOD$i.IRX") }
    for ($i = 0; $i -lt 900; $i++) { $lines.Add(('[dma] gif tag id 3 qwc {0} addr 0x{1:X8}' -f $i, ($i * 16))) }
    $lines.Add('[sys] unhandled syscall 0x6F from 0x0044F9B4')
    $lines.Add('[iop-tty] mail me at zed@example.com, PC DESKTOP-QX7Z, owner S-1-5-21-1-2-3-1001')
    $lines.Add('[fileio] could not open D:\Secret Folder\x.iso')   # unquoted, with text after it, the rule may take more than the folders: never less
    $lines.Add('[fileio] failed to read \\NAS\share\y')
    for ($i = 0; $i -lt 500; $i++) { $lines.Add("[batch] frame $i`: $($i * 3) runs, 1 shapes") }
    for ($i = 0; $i -lt 300; $i++) { $lines.Add("[iop-io] read 0x1F80$i = 0x0") }
    for ($i = 0; $i -lt 70; $i++) { $lines.Add("[thread] $i status 4 prio 10") }
    $lines.Add('[ee] stopped after 1988 frames: quit from the quick menu')
    [IO.File]::WriteAllLines((Join-Path $gameDir 'logs\ps2run_2026-12-01_00-48-50.log'), $lines)
    $rep = Join-Path $gameDir 'reports\2026-12-01_00-50-00_f001000'
    New-Item -ItemType Directory -Force -Path $rep | Out-Null
    "Problem report of ps2run`r`nprogram:          $home1\games\MyGame\disc\SLES_530.08`r`nmemory card:      C:/Users/alname/Desktop/x/MyGame.ps2" | Set-Content -LiteralPath (Join-Path $rep 'info.txt') -Encoding UTF8
    [IO.File]::WriteAllBytes((Join-Path $rep 'picture.png'), [byte[]](137, 80, 78, 71))
    "2026-12-01T00:50:00 the game 'MyGame' ended with code C0000005; log: $home1\games\MyGame\logs\ps2run_x.log`r`n2026-12-01T00:51:00 the game 'Other' ended" |
        Set-Content -LiteralPath (Join-Path $games 'app.log') -Encoding UTF8

    $r = New-ProblemReport $gameDir $scratch $fakeSystem
    $t = $r.Text
    foreach ($bad in 'alname', 'DESKTOP-QX7Z', 'C:\Users', 'C:/Users', 'zed@example.com', 'S-1-5-21', 'Secret Folder', 'NAS\share') {
        Check "nothing of '$bad' in the report" ($t.IndexOf($bad, [StringComparison]::OrdinalIgnoreCase) -lt 0)
    }
    foreach ($good in 'Game:         MyGame, SLES_530.08 (Europe)', 'Extras:       widescreen, 1 PCSX2 patch section(s)', 'PS2_WAIT_STATS=1',
                      '[log] this log is also written to ~\Desktop', '[sys] unhandled syscall 0x6F', '[ee] stopped after 1988 frames',
                      'more lines like the next one were left out', "the game 'MyGame' ended with code C0000005", 'D:\...\x.iso', '\\<server>\<share>\y',
                      '--- The F9 report of that run', 'memory card:      ~/Desktop/x/MyGame.ps2', '[thread] 69 status 4') {
        Check "the report has '$good'" ($t.Contains($good))
    }
    Check "the other game's app.log line is not in it" (-not $t.Contains("'Other'"))
    Check 'the [dma] spam is cut down' (([regex]::Matches($t, '\[dma\] gif tag')).Count -le 3) "($(([regex]::Matches($t, '\[dma\] gif tag')).Count))"
    Check 'the [iop-io] lines in the middle are left out' (-not $t.Contains('[iop-io] read 0x1F80150 ')) ''

    # A crash in a game with many IOP threads (the shape of a player's report): the thread list is longer than the last 80 lines, and
    # the main thread with its caller fell into the gap right after "[ee] halted".
    $crash = @(1..60 | ForEach-Object { "[loadfile] cdrom0:\MODULES\M$_.IRX;1" }) +
        '[ee-live +52.6s f1463] 0x00000000 lies outside the program, its 0 windows and loaded code: no library queued',
        '[ee] stopped at 0x00000024: Invalid', '[ee] halted: Invalid',
        '[thread] 1 status 1 prio 64 wait 0/0 pc 0x00000024 ra 0x00123450 (running)', '[thread]   stack: 00123450 00111110',
        '[thread] 2 status 4 prio 0 wait 2/2 pc 0x00321368 ra 0x00300000 (waits on semaphore 2 (count 0, 1 waiting))', '[thread]   stack:',
        '[thread] 3 status 4 prio 1 wait 2/16 pc 0x00321368 ra 0x00300010 (waits on semaphore 16 (count 0, 1 waiting))', '[thread]   stack: 00312220' +
        @(1..77 | ForEach-Object { "[iop] thread $_ status 4 prio 20 wait 8/147072 pc 0x00001020 (the RPC server loop waits for a call)" })
    $c = Select-LogLines $crash
    foreach ($line in $crash[60..68]) { Check "crash: the report has '$line'" ($c.Contains($line)) }
    # the same behind thousands of different warnings: the size limit cuts those, not the crash
    $long = Select-LogLines (@(1..3000 | ForEach-Object { '[mem] unmapped ' + ('abcdefghij'[$_ % 10]) + ('x' * ($_ % 290)) + ('y' * [int]($_ / 290)) }) + $crash)
    Check 'crash in a long log: size cap' ($long.Length -le $ReportLogMaxChars + 200) "($($long.Length))"
    Check 'crash in a long log: the caller is there' ($long.Contains($crash[63]) -and $long.Contains($crash[64]))

    Check 'size cap' ($t.Length -le $ReportMaxChars) "($($t.Length))"
    Same 'code' $r.Code 'SLES_530.08'
    Check 'picture found' ($r.Picture -like '*picture.png')

    # Send: the report and the player's note reach the inbox, sent in the background. A small local server stands
    # in for the inbox and records what arrives; no network, nothing leaves the PC.
    $port = Get-Random -Minimum 20000 -Maximum 40000
    $listener = New-Object Net.HttpListener
    $listener.Prefixes.Add("http://localhost:$port/")
    $listener.Start()
    try {
        $note = "It froze in the second level.`r`nGitHub: some-tester " + (-join ([char[]](0xE4, 0x65E5)))
        $job = Start-ReportOnline $r $note '' "http://localhost:$port/report"
        $wait = $listener.BeginGetContext($null, $null)
        Check 'the send arrives at the inbox' ($wait.AsyncWaitHandle.WaitOne(20000))
        $ctx = $listener.EndGetContext($wait)
        $reader = New-Object IO.StreamReader($ctx.Request.InputStream, (New-Object Text.UTF8Encoding($false)))
        $body = $reader.ReadToEnd()
        $reader.Dispose()
        Same 'the junk-filter header' $ctx.Request.Headers['X-PS2-App'] 'ps2-native-recomp-report-1'
        $answer = [Text.Encoding]::UTF8.GetBytes('{"id":"K7M2QX9D"}')
        $ctx.Response.ContentType = 'application/json'
        $ctx.Response.OutputStream.Write($answer, 0, $answer.Length)
        $ctx.Response.Close()
        $got = $body | ConvertFrom-Json
        Same 'the note reaches the payload' $got.note $note.Trim()
        Same 'the report reaches the payload' $got.report $r.Text
        Same 'the game reaches the payload' $got.game 'MyGame'
        Same 'the disc code reaches the payload' $got.serial 'SLES_530.08'
        Check 'no contact field of its own' ([string]$got.contact -eq '')
        $back = $null
        for ($i = 0; $i -lt 100 -and $null -eq $back; $i++) { Start-Sleep -Milliseconds 100; $back = Receive-ReportOnline $job }
        Same 'the answer comes back as the report number' ([string]$back.Id) 'K7M2QX9D'
        # an inbox that cannot be reached: a plain sentence, no number
        $bad = Send-ReportOnline $r 'x' '' 'http://localhost:1/report'
        Check 'no inbox: a sentence, no number' ((-not $bad.Id) -and $bad.Error -like 'The report was not sent:*') $bad.Error
    } finally { $listener.Stop(); $listener.Close() }

    # a log far over the cap is still capped
    $big = @(1..20000 | ForEach-Object { "[iop-tty] error number $_ " + ('x' * 300) + " unique$([guid]::NewGuid())" })
    [IO.File]::WriteAllLines((Join-Path $gameDir 'logs\ps2run_2026-12-02_00-00-00.log'), $big)
    $r2 = New-ProblemReport $gameDir $scratch $fakeSystem
    Check 'a huge log stays under the cap' ($r2.Text.Length -le $ReportMaxChars) "($($r2.Text.Length))"

    # a game that still runs: its log is open for writing (the runner opens it with fopen, which lets others read and write)
    $open = Join-Path $games 'StillOpen'
    New-Item -ItemType Directory -Force -Path (Join-Path $open 'logs') | Out-Null
    $writer = New-Object IO.FileStream((Join-Path $open 'logs\ps2run_2026-12-03_00-00-00.log'), [IO.FileMode]::Append, [IO.FileAccess]::Write, [IO.FileShare]::ReadWrite)
    try {
        $bytes = [Text.Encoding]::UTF8.GetBytes("[run] the first line`r`n[gs] a second line`n`n[cpu] the last line`n")
        $writer.Write($bytes, 0, $bytes.Length); $writer.Flush()
        $r6 = New-ProblemReport $open $scratch $fakeSystem
    } finally { $writer.Dispose() }
    Check 'the log of a running game is read' ($r6.Text.Contains('(4 lines;') -and $r6.Text.Contains('[run] the first line') -and $r6.Text.Contains('[cpu] the last line'))
    Check 'it is not called empty' (-not $r6.Text.Contains('the log is empty'))

    # a game that never wrote a log
    $empty = Join-Path $games 'NoLog'
    New-Item -ItemType Directory -Force -Path $empty | Out-Null
    $r3 = New-ProblemReport $empty $scratch $fakeSystem
    Check 'no log: says so' ($r3.Text.Contains('No log of the game was found'))

    # a first build that failed within a minute: the app wrote app.json (no "built" time) when it started, build.log just after
    $quick = Join-Path $games 'QuickFail'
    New-Item -ItemType Directory -Force -Path $quick | Out-Null
    '{"name":"QuickFail","source":"","built":"","took":"","elf":"","iso":"","pnach":"","sections":[],"patches":"","widescreen":""}' | Set-Content -LiteralPath (Join-Path $quick 'app.json') -Encoding UTF8
    "--- Building the game ---`r`n== [1/6] disc`r`nnot an ISO 9660 image: no primary volume descriptor at sector 16`r`n[the step ended with exit code 1]" |
        Set-Content -LiteralPath (Join-Path $quick 'build.log') -Encoding UTF8
    (Get-Item -LiteralPath (Join-Path $quick 'build.log')).LastWriteTime = (Get-Item -LiteralPath (Join-Path $quick 'app.json')).LastWriteTime.AddSeconds(20)
    $r4 = New-ProblemReport $quick $scratch $fakeSystem
    Check 'a quickly failed first build: its log is in the report' ($r4.Text.Contains('The last build did not finish') -and $r4.Text.Contains('not an ISO 9660 image'))
    # a finished build whose log was written a few seconds after app.json: no build log in the report
    $done = Join-Path $games 'DoneGame'
    New-Item -ItemType Directory -Force -Path $done | Out-Null
    '{"name":"DoneGame","source":"","built":"2026-12-01T10:00:00","took":"900","elf":"","iso":"","pnach":"","sections":[],"patches":"","widescreen":""}' | Set-Content -LiteralPath (Join-Path $done 'app.json') -Encoding UTF8
    "--- Building the game ---`r`nall good" | Set-Content -LiteralPath (Join-Path $done 'build.log') -Encoding UTF8
    (Get-Item -LiteralPath (Join-Path $done 'build.log')).LastWriteTime = (Get-Item -LiteralPath (Join-Path $done 'app.json')).LastWriteTime.AddSeconds(5)
    $r5 = New-ProblemReport $done $scratch $fakeSystem
    Check 'a finished build: no build log in the report' (-not $r5.Text.Contains('The last build did not finish'))

    # ---- the version the game was built with, beside the app's: an update changes the app, not the games ----
    function Built-With([string]$text) { [regex]::Match($text, '(?m)^Built with: +(.*?)\r?$').Groups[1].Value }
    $GamesDir = $games
    $hint = "NOT the app's version (8e7b63b14a). 'Build my games again' gives the game the app's fixes."
    New-Item -ItemType Directory -Force -Path (Join-Path $scratch 'tools\update') | Out-Null
    Set-Content -LiteralPath (Join-Path $scratch 'tools\update\installed.txt') -Value '8e7b63b14a0123456789012345678901234567ab' -Encoding ASCII
    Write-Game @{ name = 'Stamped'; built = '2026-12-26T10:00:00'; version = (Get-ReportVersion $scratch); took = '900' }
    $r7 = (New-ProblemReport (Join-Path $games 'Stamped') $scratch $fakeSystem).Text
    Same 'version: the same' (Built-With $r7) '8e7b63b14a (the same as the app)'
    Check 'version: the app line' ($r7 -match '(?m)^App version:  8e7b63b14a\r?$')
    Write-Game (Read-Game 'Stamped')   # what choosing a texture pack does
    Same 'version: kept when app.json is written again' (Read-Game 'Stamped').version '8e7b63b14a'
    Write-Game @{ name = 'Stamped'; built = '2026-12-26T10:00:00'; version = '1234567890'; took = '900' }
    Same 'version: another one' (Built-With (New-ProblemReport (Join-Path $games 'Stamped') $scratch $fakeSystem).Text) "1234567890, $hint"
    $unknown = 'unknown (a copy from the zip that was never updated)'
    Write-Game @{ name = 'Stamped'; built = '2026-12-26T10:00:00'; version = $unknown; took = '900' }
    Same 'version: built from a zip nobody updated' (Built-With (New-ProblemReport (Join-Path $games 'Stamped') $scratch $fakeSystem).Text) "$unknown, $hint"
    Same 'version: an old app.json' (Built-With (New-ProblemReport $done $scratch $fakeSystem).Text) "an older version (not noted), $hint"
    Same 'version: an old app.json is still read' (Read-Game 'DoneGame').built '2026-12-01T10:00:00'
    Same 'version: nothing about a game that was never built' (Built-With (New-ProblemReport $quick $scratch $fakeSystem).Text) ''
    Same 'version: nothing without app.json' (Built-With (New-ProblemReport $empty $scratch $fakeSystem).Text) ''
} finally {
    foreach ($v in $saved.Keys) { [Environment]::SetEnvironmentVariable($v, $saved[$v]) }
    if (Test-Path -LiteralPath $scratch) { Remove-Item -LiteralPath $scratch -Recurse -Force }
}
"app send-report: $failed failed"
exit $(if ($failed) { 1 } else { 0 })
