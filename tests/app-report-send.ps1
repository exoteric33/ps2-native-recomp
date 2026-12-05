# Tests the app's online report sending (app\report-send.ps1) against the live report inbox.
# Run:  powershell -NoProfile -File tests\app-report-send.ps1 -Live  (prints "app report-send: 0 failed")
# Without -Live it sends nothing and only says so: its reports land in the real inbox, and only a PC logged in to the inbox's
# account can read them back and delete them again.
#
# Needs the internet, and `npx wrangler` logged in to the inbox's Cloudflare account (only our PCs): the test reads its reports back from
# the database and deletes them at the end. It sends 2 test reports; it then clears today's per-sender counts, so that running it again
# does not run into the limit of 5 reports a day (that only loosens the limit for today, for everyone).
param([switch]$Live)
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version 2
if (-not $Live) { 'app report-send: skipped (it sends to the live report inbox; run it with -Live to do that)'; exit 0 }
. (Join-Path $PSScriptRoot '..\app\report-send.ps1')
$server = Join-Path $PSScriptRoot '..\server\report-inbox'

$failed = 0
function Check([string]$label, [bool]$ok, [string]$detail = '') {
    if (-not $ok) { $script:failed++; "FAIL: $label $detail" }
}
function Invoke-Inbox([string]$sql) {
    $ErrorActionPreference = 'Continue'   # npx writes notices to stderr, which PowerShell 5.1 would turn into errors
    Push-Location $server
    try { $out = & npx.cmd --yes wrangler d1 execute ps2-reports --remote --json --command $sql 2>$null } finally { Pop-Location }
    $json = ($out | Out-String)
    $json = $json.Substring([Math]::Max(0, $json.IndexOf('[')))
    @(($json | ConvertFrom-Json) | ForEach-Object { $_.results })
}

$uni = -join ([char[]](0xE4, 0xF6, 0xFC, 0x20, 0xDF, 0x20, 0xE9, 0x20, 0x65E5, 0x672C))   # umlauts, a French e, two Japanese letters
$report = @{ Name = 'TEST'; Code = 'SLUS_000.00'; Text = "Problem report from the PS2 Native Recomp app (the player read this text before sending it)`r`n`r`n" +
    "Game:         TEST, SLUS_000.00 (USA)`r`nApp version:  test-1234`r`nWindows:      Windows 11`r`n`r`nUmlauts survive: $uni`r`n" }
$sent = @()

# 1. a good report
$r = Send-ReportOnline $report 'A test from tests\app-report-send.ps1' 'tester' -Test
Check 'good report gets an id' ([bool]$r.Id) $r.Error
if ($r.Id) {
    $sent += $r.Id
    $row = @(Invoke-Inbox "SELECT game, serial, version, contact, note, test, hex(substr(report, instr(report, 'survive: ') + 9, 10)) AS uni FROM reports WHERE id = '$($r.Id)'")
    Check 'good report is in the inbox' ($row.Count -eq 1)
    if ($row.Count -eq 1) {
        Check 'fields arrive' ($row[0].game -eq 'TEST' -and $row[0].serial -eq 'SLUS_000.00' -and $row[0].version -eq 'test-1234' -and $row[0].contact -eq 'tester' -and $row[0].test -eq 1) ($row[0] | Out-String)
        # compared as UTF-8 bytes: wrangler's output reaches PowerShell in the console's code page
        $want = [BitConverter]::ToString((New-Object Text.UTF8Encoding($false)).GetBytes($uni)) -replace '-', ''
        Check 'text arrives in UTF-8' ($row[0].uni -eq $want) "$($row[0].uni) vs $want"
        Check 'the note arrives' ($row[0].note -eq 'A test from tests\app-report-send.ps1') $row[0].note
    }
}

# 2. a report far over the size limit, in the background: cut to fit, still sent
$big = @{ Name = 'TEST'; Code = ''; Text = $report.Text + (('[ee] a long log line that repeats ' * 3 + "`r`n") * 1200) }
$job = Start-ReportOnline $big '' '' -Test
$t0 = Get-Date
$r2 = $null
while ($null -eq ($r2 = Receive-ReportOnline $job) -and ((Get-Date) - $t0).TotalSeconds -lt 30) { Start-Sleep -Milliseconds 200 }
Check 'big report in the background gets an id' ($r2 -and $r2.Id) $(if ($r2) { $r2.Error } else { 'no answer in 30 s' })
if ($r2 -and $r2.Id) {
    $sent += $r2.Id
    $row = @(Invoke-Inbox "SELECT length(report) AS n, substr(report, -80) AS tail FROM reports WHERE id = '$($r2.Id)'")
    Check 'big report was cut to fit' ($row.Count -eq 1 -and $row[0].n -lt 60000 -and $row[0].tail -like '*size limit*') ($row | Out-String)
}

# 3. no internet (an address that cannot exist), and a wrong address on the right host
$r3 = Send-ReportOnline $report -url 'https://ps2-reports.invalid/report' -Test
Check 'no internet: no id' (-not $r3.Id)
Check 'no internet: a plain sentence' ($r3.Error -like '*could not be reached*') $r3.Error
$r4 = Send-ReportOnline $report -url ($ReportInboxUrl -replace '/report$', '/nothing-here') -Test
Check 'wrong address: a plain sentence' (-not $r4.Id -and $r4.Error -like '*not sent*') $r4.Error

# 4. nothing to send
$r5 = Send-ReportOnline @{ Name = 'TEST'; Code = ''; Text = '  ' } -Test
Check 'empty report is not sent' (-not $r5.Id -and $r5.Error -like '*empty*') $r5.Error

# clean up: the test reports, and today's per-sender counts
if ($sent.Count) { [void](Invoke-Inbox ("DELETE FROM reports WHERE test = 1 AND id IN ('" + ($sent -join "','") + "')")) }
[void](Invoke-Inbox 'DELETE FROM senders')
if ($sent.Count) {
    $left = @(Invoke-Inbox ("SELECT id FROM reports WHERE id IN ('" + ($sent -join "','") + "')"))
    Check 'test reports deleted' ($left.Count -eq 0)
}

"app report-send: $failed failed"
if ($failed) { exit 1 }
