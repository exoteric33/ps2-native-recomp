# Tests the red headline of the app (app\app.ps1, Get-FailureMessage) when the compiler cannot build a program right after a fresh download,
# without the window. The output lines go through the app's own Read-BuildLine, in both stages that can run scripts\portable.ps1.
# Run: powershell -NoProfile -File tests\app-broken-compiler.ps1   (prints "app broken compiler: 0 failed")
#   -Log <file>   use a recorded output instead of the message taken from portable.ps1
param([string]$Log = '')
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version 2
$app = Get-Content -LiteralPath (Join-Path $PSScriptRoot '..\app\app.ps1') -Raw
foreach ($name in 'Read-BuildLine', 'Get-FailureMessage') {
    $fn = [regex]::Match($app, "(?ms)^function $name\b.*?^}\r?$")
    if (-not $fn.Success) { throw "$name not found in app.ps1" }
    . ([scriptblock]::Create($fn.Value))
}
function Add-LogLine($b, $line) { }
function Set-Status($text, $detail) { }

$failed = 0
function Check([bool]$ok, [string]$message) { if (-not $ok) { $script:failed++; "FAIL: $message" } }
function Get-Headline([string]$stage, [string[]]$lines) {
    $b = @{ Stage = @{ Id = $stage }; Tail = New-Object 'Collections.Generic.List[string]'; Error = ''; Pack = $null; Step = 0; Phase = 0; F = 0.0
            LastLine = $null; Tools = @{ Missing = @(); Current = $null; Cur = 0.0; Done = 0.0; Short = '' } }
    foreach ($line in $lines) { Read-BuildLine $b $line }
    Get-FailureMessage $b
}

# the words of the script itself, so that a change there is noticed here
$portable = Get-Content -LiteralPath (Join-Path $PSScriptRoot '..\scripts\portable.ps1') -Raw
$words = [regex]::Match($portable, 'Fail \("(The compiler was just unpacked[^"$]*)\$problem')
if (-not $words.Success) { throw 'the message is not in portable.ps1' }
$repair = "llvm-mingw is there but cannot build a program (malloc.h:52:10: fatal error: 'mm_malloc.h' file not found): fetching it again"
$broken = @($repair, '', ('ERROR: ' + $words.Groups[1].Value + "malloc.h:52:10: fatal error: 'mm_malloc.h' file not found"),
            '  A virus scanner or a failing drive can remove files. Let the virus scanner leave this folder alone: C:\x', '  Then restart the PC and try again; the compiler is fetched again then.')
if ($Log) { $broken = @(Get-Content -LiteralPath $Log) }
foreach ($stage in 'tools', 'setup') {
    $text = Get-Headline $stage $broken
    Check ($text -match 'compiler was downloaded again but still does not work' -and $text -match 'virus scanner' -and $text -match 'restart the PC and press Try again' -and $text -notmatch 'internet') "${stage}: $text"
}

# the other headlines stay; a repair whose download fails is still about the connection
$offline = @($repair, 'ERROR: Could not reach https://github.com/x')
Check ((Get-Headline 'tools' $offline) -match '^The build tools could not be downloaded\. Please check your internet connection') 'tools, no connection'
Check ((Get-Headline 'setup' $offline) -match '^The libraries or translator tools could not be prepared\. If your internet connection') 'setup, no connection'
Check ((Get-Headline 'tools' @('ERROR: The file x does not match its pinned SHA-256, so it was deleted')) -match 'checksum test') 'tools, checksum'
Check ((Get-Headline 'tools' @('ERROR: Not enough free disk space on C:')) -match 'not enough free disk space for the build tools') 'tools, disk space'
"app broken compiler: $failed failed"
if ($failed) { exit 1 }
