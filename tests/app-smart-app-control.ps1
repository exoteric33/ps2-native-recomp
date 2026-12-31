# Tests what the app (app\app.ps1) does about Smart App Control, without a window and without reading or writing the registry: the state is
# passed in and the dialog is replaced by a stub that records it. Also checks that scripts\port.sh says the words the app looks for.
# Run: powershell -NoProfile -File tests\app-smart-app-control.ps1   (prints "app smart app control: 0 failed")
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version 2
$app = Get-Content -LiteralPath (Join-Path $PSScriptRoot '..\app\app.ps1') -Raw
foreach ($name in 'Get-SmartAppControlText', 'Confirm-SmartAppControl', 'Test-BlockedByWindows', 'Get-BlockedMessage') {
    $fn = [regex]::Match($app, "(?ms)^function $name\b.*?^}\r?$")
    if (-not $fn.Success) { throw "$name not found in app.ps1" }
    . ([scriptblock]::Create($fn.Value))
}
$script:shown = 0; $script:opened = 0; $script:answer = 'cancel'
function Show-SmartAppControl([string]$when) { $script:shown++; $script:answer }
function Open-SmartAppControlSettings { $script:opened++ }

$failed = 0
function Check([bool]$ok, [string]$message) { if (-not $ok) { $script:failed++; "FAIL: $message" } }

# off and evaluation: no question
foreach ($state in 0, 2) { Check ((Confirm-SmartAppControl $state) -and $script:shown -eq 0) "state $state asks" }
foreach ($case in @(@('cancel', $false, 0), @('anyway', $true, 0), @('open', $false, 1))) {
    $script:shown = 0; $script:opened = 0; $script:answer = $case[0]
    $go = Confirm-SmartAppControl 1
    Check ($go -eq $case[1] -and $script:shown -eq 1 -and $script:opened -eq $case[2]) "on, answer $($case[0])"
}

foreach ($when in 'build', 'failed', 'game') {
    $text = Get-SmartAppControlText $when
    Check (@($text -split "`n`n").Count -eq 3 -and $text.Length -le 620) "text $when is not three short paragraphs"
    Check ($text -match 'App & browser control > Smart App Control settings' -and $text -match 'whole PC' -and $text -match 'turn it on again') "text $when"
}

function Build([string[]]$lines) { @{ Tail = $lines } }
$denied = Build @('scripts/port.sh: line 370: build/tools/vurecomp: Permission denied')
Check ((Get-BlockedMessage $denied 1) -match 'Smart App Control.*whole PC') 'permission denied, on'
Check ((Get-BlockedMessage $denied 0) -eq '') 'permission denied, off: another cause'
$port = Get-Content -LiteralPath (Join-Path $PSScriptRoot '..\scripts\port.sh') -Raw
$line = [regex]::Match($port, 'echo "(Windows blocked \$2 from starting[^"]*)"')
Check $line.Success 'port.sh has the line'
$said = Build @($line.Groups[1].Value.Replace('$2', 'build/tools/vurecomp'))
Check ((Get-BlockedMessage $said 1) -match 'Smart App Control') 'the line of port.sh, on'
Check ((Get-BlockedMessage $said 0) -match 'work or school PC') 'the line of port.sh, off: another rule'
$windows = Build @("ninja: fatal: CreateProcess: $((New-Object ComponentModel.Win32Exception 4551).Message)")
Check ((Get-BlockedMessage $windows 0) -ne '') 'the message of Windows in its own language'
Check ((Get-BlockedMessage (Build @('OSError: [WinError 4551] x')) 0) -ne '') 'python'
Check ((Get-BlockedMessage (Build @("fatal error: 'mm_malloc.h' file not found")) 1) -eq '') 'an ordinary compiler error'

"app smart app control: $failed failed"
if ($failed) { exit 1 }
