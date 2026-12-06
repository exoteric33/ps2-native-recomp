# Sends a problem report (New-ProblemReport, app\report.ps1) to the project's report inbox (server\report-inbox), when the player presses
# Send. Dot-sourced by app.ps1; functions only, nothing runs here and nothing is sent until Send-ReportOnline is called.
#
# What goes out: the report text exactly as the screen showed it (already cleaned by Hide-Private), the game folder name, the disc code,
# the app version, and the player's note and contact only if they typed them. Nothing else: no files, no pictures.
# The inbox keeps no address of the sender (only a salted hash of it for one day, for the limit of 5 reports a day).

$ReportInboxUrl = 'https://ps2-reports.vituspfeiffer0.workers.dev/report'
# For tests only: PS2APP_REPORT_TEST=http://127.0.0.1:<port>/... sends to a stand-in inbox (or a dead one) on this PC. Anything but a
# local address is ignored, so the switch can never send a player's report somewhere else.
if ($env:PS2APP_REPORT_TEST -match '^http://(127\.0\.0\.1|localhost):\d+(/[A-Za-z0-9/_-]*)?$') { $ReportInboxUrl = $env:PS2APP_REPORT_TEST }
$ReportInboxApp = 'ps2-native-recomp-report-1'   # the X-PS2-App header: a junk filter the inbox checks, not a secret
$ReportInboxMaxBytes = 60000                     # the inbox refuses more than 64 KB; leave room for the other fields
$ReportSendFile = $PSCommandPath                 # for Start-ReportOnline's background runspace

# Sends one report. $report is New-ProblemReport's table (Name, Code, Text). Returns @{ Id = 'K7M2QX9D' } when it arrived, or
# @{ Error = 'a plain sentence for the player' }. Waits 15 seconds at most; runs on the caller's thread (Start-ReportOnline does not).
function Send-ReportOnline($report, [string]$note = '', [string]$contact = '', [string]$url = $ReportInboxUrl, [switch]$Test) {
    try {
        $text = [string]$report.Text
        if (-not $text.Trim()) { return @{ Id = ''; Error = 'The report is empty, so there is nothing to send.' } }
        $version = ''
        if ($text -match '(?m)^App version:\s*(.+?)\s*$') { $version = $Matches[1] }
        $payload = [ordered]@{ version = $version; game = [string]$report.Name; serial = [string]$report.Code; report = $text
                               note = $note.Trim(); contact = $contact.Trim() }
        if ($Test) { $payload.test = $true }

        # under the inbox's size limit: cut the report's end (the report already caps itself at 40,000 characters, so this is rare)
        $utf8 = New-Object Text.UTF8Encoding($false)
        $bytes = $utf8.GetBytes(($payload | ConvertTo-Json -Compress))
        while ($bytes.Length -gt $ReportInboxMaxBytes -and $payload.report.Length -gt 1000) {
            $keep = [int]($payload.report.Length * $ReportInboxMaxBytes / $bytes.Length) - 200
            $payload.report = $payload.report.Substring(0, [Math]::Max(500, $keep)) + "`r`n[... the rest is left out: the report inbox has a size limit ...]`r`n"
            $bytes = $utf8.GetBytes(($payload | ConvertTo-Json -Compress))
        }
        if ($bytes.Length -gt $ReportInboxMaxBytes) { return @{ Id = ''; Error = 'The note is too long. Please make it shorter.' } }

        [Net.ServicePointManager]::SecurityProtocol = [Net.ServicePointManager]::SecurityProtocol -bor [Net.SecurityProtocolType]::Tls12
        $answer = Invoke-RestMethod -Method Post -Uri $url -Body $bytes -ContentType 'application/json; charset=utf-8' `
            -Headers @{ 'X-PS2-App' = $ReportInboxApp } -TimeoutSec 15 -UseBasicParsing -UserAgent 'ps2-native-recomp-app'
        $id = [string]$answer.id
        if ($id -notmatch '^[2-9A-Z]{8}$') { return @{ Id = ''; Error = 'The report inbox gave an answer the app did not understand. The report may not have arrived.' } }
        return @{ Id = $id; Error = '' }
    } catch {
        # the inbox answers every refusal with {"error": "<a sentence for the player>"} (too many reports today, inbox full, too big)
        $said = ''
        try { if ($_.ErrorDetails -and $_.ErrorDetails.Message) { $said = [string]($_.ErrorDetails.Message | ConvertFrom-Json).error } } catch { }
        if ($said) { return @{ Id = ''; Error = "The report was not sent: $said" } }
        $resp = $null
        try { $resp = $_.Exception.Response } catch { }
        if ($resp) { return @{ Id = ''; Error = "The report was not sent: the report inbox answered with an error ($([int]$resp.StatusCode)). Please try again later." } }
        return @{ Id = ''; Error = 'The report was not sent: the report inbox could not be reached. Check the internet connection and try again.' }
    }
}

# The same in the background, so the window does not freeze for up to 15 seconds: returns a job to pass to Receive-ReportOnline from a
# timer. Receive-ReportOnline returns $null while it is still sending, then Send-ReportOnline's answer (once).
function Start-ReportOnline($report, [string]$note = '', [string]$contact = '', [string]$url = $ReportInboxUrl, [switch]$Test) {
    $ps = [PowerShell]::Create()
    $data = @{ Name = [string]$report.Name; Code = [string]$report.Code; Text = [string]$report.Text }
    [void]$ps.AddScript('param($file, $data, $note, $contact, $url, $test) . $file; Send-ReportOnline $data $note $contact $url -Test:$test')
    [void]$ps.AddArgument($ReportSendFile).AddArgument($data).AddArgument($note).AddArgument($contact).AddArgument($url).AddArgument([bool]$Test)
    @{ Ps = $ps; Handle = $ps.BeginInvoke() }
}

function Receive-ReportOnline($job) {
    if (-not $job.Handle.IsCompleted) { return $null }
    $answer = $null
    try { $answer = @($job.Ps.EndInvoke($job.Handle)) | Where-Object { $_ -is [hashtable] } | Select-Object -Last 1 } catch { }
    $job.Ps.Dispose()
    if (-not $answer) { $answer = @{ Id = ''; Error = 'The report was not sent: the app had a problem while sending it.' } }
    $answer
}
