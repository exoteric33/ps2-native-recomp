# Tests how the app (app\app.ps1, New-HomePattern / Hide-Home) shows the player's home folder in its logs: as "~", only where the
# folder stands on its own. No window, no game. Run: powershell -NoProfile -File tests\app-hide-home.ps1   (prints "app hide-home: 0 failed")
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version 2
$app = Get-Content -LiteralPath (Join-Path $PSScriptRoot '..\app\app.ps1') -Raw
foreach ($name in 'New-HomePattern', 'Hide-Home') {
    $fn = [regex]::Match($app, '(?ms)^function ' + $name + '\b.*?^}\r?$')
    if (-not $fn.Success) { throw "$name not found in app.ps1" }
    . ([scriptblock]::Create($fn.Value))
}

$failed = 0
function Check([string]$label, [string]$got, [string]$want) {
    if ($got -cne $want) { $script:failed++; "FAIL: $label`n  got:  $got`n  want: $want" }
}

$savedProfile = $env:USERPROFILE
$savedFull = $env:PS2_LOG_FULL_PATHS
try {
    $env:PS2_LOG_FULL_PATHS = $null
    $env:USERPROFILE = 'C:\Users\al'
    $HomePattern = New-HomePattern
    Check 'backslashes' (Hide-Home 'built C:\Users\al\Desktop\x\games\gow2\build.log') 'built ~\Desktop\x\games\gow2\build.log'
    Check 'forward slashes' (Hide-Home 'C:/Users/al/Desktop/x/tools/clang++.exe') '~/Desktop/x/tools/clang++.exe'
    Check 'mixed slashes and case' (Hide-Home 'c:/users\AL\Desktop/x') '~\Desktop/x'
    Check 'git bash form' (Hide-Home 'cd /c/Users/al/Desktop && bash scripts/port.sh') 'cd ~/Desktop && bash scripts/port.sh'
    Check 'the folder alone, full stop' (Hide-Home 'home is C:\Users\al.') 'home is ~.'
    Check 'two in a line' (Hide-Home "--disc 'C:\Users\al\a.iso' --x C:\Users\al") "--disc '~\a.iso' --x ~"
    Check 'another user' (Hide-Home 'C:\Users\alice\x C:\Users\al.bob\y C:\Users\al_2') 'C:\Users\alice\x C:\Users\al.bob\y C:\Users\al_2'
    Check 'outside the home folder' (Hide-Home 'D:\games\C:\Users\al\x E:\Users\al\x') 'D:\games\C:\Users\al\x E:\Users\al\x'
    Check 'only starts like it' (Hide-Home 'C:\Users\a and C:\Users\') 'C:\Users\a and C:\Users\'
    Check 'empty' (Hide-Home '') ''

    $env:USERPROFILE = 'C:\Users\al'
    $env:PS2_LOG_FULL_PATHS = '1'
    $HomePattern = New-HomePattern
    Check 'switch keeps the paths' (Hide-Home 'C:\Users\al\x') 'C:\Users\al\x'

    $env:PS2_LOG_FULL_PATHS = $null
    $env:USERPROFILE = 'C:\'
    $HomePattern = New-HomePattern
    Check 'drive root never replaced' (Hide-Home 'C:\x C:\Users\al\x') 'C:\x C:\Users\al\x'

    # this PC's own home folder, with its short form if Windows has one
    $env:USERPROFILE = $savedProfile
    $HomePattern = New-HomePattern
    Check 'this PC' (Hide-Home ($savedProfile + '\Desktop\x')) '~\Desktop\x'
    try {
        $short = (New-Object -ComObject Scripting.FileSystemObject).GetFolder($savedProfile).ShortPath
        Check 'this PC, short form' (Hide-Home ($short + '\AppData')) '~\AppData'
    } catch { }
} finally {
    $env:USERPROFILE = $savedProfile
    $env:PS2_LOG_FULL_PATHS = $savedFull
}
"app hide-home: $failed failed"
if ($failed) { exit 1 }
