# No network: checks BusyBox's second source in scripts\portable.ps1 (the busybox.exe inside Git for Windows' MinGit-busybox zip).
# The download itself is replaced by a stand-in that gives a made-up file or fails, and the pins by those of the made-up files.
#   powershell -ExecutionPolicy Bypass -File tests\portable_fallback.ps1      prints "portable fallback: 0 failed"

$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$work = Join-Path ([IO.Path]::GetTempPath()) ("portable-fallback-" + [guid]::NewGuid().ToString('N'))
$failed = 0
function Check([bool]$ok, [string]$message) { if (-not $ok) { $script:failed++; Write-Host "FAIL: $message" } }

. (Join-Path $root 'scripts\portable.ps1') -Dir (Join-Path $work 'portable')
$repo = $work   # so that a file saved by hand in this checkout's downloads\ folder plays no part

function Hash([string]$path) { (Get-FileHash -LiteralPath $path -Algorithm SHA256).Hash.ToLower() }

# The made-up files: the first source's exe and the second's zip with another exe in it. Nothing of this is ever started.
New-Item -ItemType Directory -Force -Path (Join-Path $work 'served\ucrt64\bin') | Out-Null
$program = [Text.Encoding]::ASCII.GetBytes('MZ' + ('x' * 4000))
$firstExe = Join-Path $work 'served\first.exe'
$memberExe = Join-Path $work 'served\ucrt64\bin\busybox.exe'
[IO.File]::WriteAllBytes($firstExe, $program + [byte[]](1, 1))
[IO.File]::WriteAllBytes($memberExe, $program + [byte[]](2, 2, 2))
Add-Type -AssemblyName System.IO.Compression.FileSystem
$secondZip = Join-Path $work 'served\second.zip'
$zip = [IO.Compression.ZipFile]::Open($secondZip, 'Create')
try { [IO.Compression.ZipFileExtensions]::CreateEntryFromFile($zip, $memberExe, 'ucrt64/bin/busybox.exe') | Out-Null }
finally { $zip.Dispose() }

$busybox.Sha256 = Hash $firstExe; $busybox.Size = (Get-Item -LiteralPath $firstExe).Length
$other = $busybox.Fallback
$other.Sha256 = Hash $secondZip; $other.Size = (Get-Item -LiteralPath $secondZip).Length
$other.MemberSha256 = Hash $memberExe; $other.MemberSize = (Get-Item -LiteralPath $memberExe).Length
$tools = @($busybox)

# What each address does: ok, 403, wronghash (same size, other bytes), short (cut off).
$serve = @{ first = 'ok'; second = 'ok' }
$calls = New-Object Collections.ArrayList
function Start-Sleep { param($Seconds) }
# "Does it start": one of the two made-up programs does, a damaged one does not.
function Test-Start($tool) {
    $exe = Join-Path (Join-Path $Dir $tool.Name) $tool.Probe
    $good = @($busybox.Sha256, $other.MemberSha256) -contains (Hash $exe)
    @{ Line = 'stand-in'; Problem = $(if ($good) { '' } else { 'exit code 1' }) }
}
function Download-Once($tool, [string]$dest) {
    $which = if ($tool.Url -eq $busybox.Url) { 'first' } else { 'second' }
    [void]$calls.Add($which)
    $source = if ($which -eq 'first') { $firstExe } else { $secondZip }
    $bytes = [IO.File]::ReadAllBytes($source)
    switch ($serve[$which]) {
        '403' { Fail "Could not reach $($tool.Url)`n  The remote server returned an error: (403) Forbidden." }
        'wronghash' { $bytes[$bytes.Length - 1] = $bytes[$bytes.Length - 1] -bxor 255 }
        'short' { $bytes = [byte[]]($bytes[0..99]) }
    }
    [IO.File]::WriteAllBytes($dest, $bytes)
}
# Everything Main and Install-Tool say, and the error when they stop, as one string.
function Run-Main {
    $calls.Clear()
    $script:said = New-Object Collections.ArrayList
    try { Main; return '' } catch { return $_.Exception.Message }
}
function Say([string]$text) { [void]$script:said.Add($text) }
function Reset {
    if (Test-Path -LiteralPath $Dir) { [IO.Directory]::Delete($Dir, $true) }
}
$applets = $busybox.Applets
function Installed-From([string]$hash, [string]$case) {
    $folder = Join-Path $Dir 'busybox'
    Check ((Get-Content -LiteralPath (Join-Path $folder '.installed') -Raw).Trim() -eq "$hash $($applets -join ',')") "${case}: marker"
    foreach ($name in @('busybox') + $applets) {
        $exe = Join-Path $folder "$name.exe"
        Check ((Test-Path -LiteralPath $exe) -and (Hash $exe) -eq $hash) "${case}: $name.exe is not the right program"
    }
    Check (Is-Installed $busybox) "${case}: does not count as installed"
}

try {
    # 1. the first source works: the second is not asked
    Reset; $serve.first = 'ok'
    $problem = Run-Main
    Check ($problem -eq '') "first ok: $problem"
    Check (($calls -join ',') -eq 'first') "first ok: asked $($calls -join ',')"
    Installed-From $busybox.Sha256 'first ok'

    # 2. to 4. the first source refuses, sends other bytes, sends too little: the second one, and one sentence says so
    foreach ($how in '403', 'wronghash', 'short') {
        Reset; $serve.first = $how; $serve.second = 'ok'
        $problem = Run-Main
        Check ($problem -eq '') "first ${how}: $problem"
        Check ($calls[-1] -eq 'second' -and @($calls | Where-Object { $_ -eq 'second' }).Count -eq 1) "first ${how}: asked $($calls -join ',')"
        $note = @($said | Where-Object { $_ -match "own site did not give it \(.+\), so it is taken from Git for Windows instead" })
        Check ($note.Count -eq 1) "first ${how}: the sentence is not there once: $($said -join ' | ')"
        Installed-From $other.MemberSha256 "first $how"
        Check (-not (Test-Path -LiteralPath $archives)) "first ${how}: downloaded files were left behind"

        # an install from the second source is not fetched again, on a new and on an old Windows
        $problem = Run-Main
        Check ($problem -eq '' -and $calls.Count -eq 0) "first ${how}, run again: asked $($calls -join ',') $problem"
        Check (($said -join ' ') -match 'already there') "first ${how}, run again: not 'already there'"
    }

    # 5. a broken program of an install from the second source is fetched again (the repair of a damaged tool)
    [IO.File]::WriteAllText((Join-Path $Dir 'busybox\busybox.exe'), 'damaged')
    $serve.first = '403'
    $problem = Run-Main
    Check ($problem -eq '' -and $calls[-1] -eq 'second') "repair: asked $($calls -join ',') $problem"
    Installed-From $other.MemberSha256 'repair'

    # 6. both sources fail: both addresses and what to do, nothing installed
    foreach ($how in '403', 'wronghash') {
        Reset; $serve.first = '403'; $serve.second = $how
        $problem = Run-Main
        Check ($problem.Contains($busybox.Url) -and $problem.Contains($other.Url)) "both ${how}: not both addresses: $problem"
        Check ($problem -match 'To get it by hand' -and $problem.Contains((Join-Path $repo 'downloads'))) "both ${how}: no way out: $problem"
        Check (-not (Test-Path -LiteralPath (Join-Path $Dir 'busybox'))) "both ${how}: something was installed"
    }

    # 7. the zip is right but the program in it is not the pinned one: refused
    Reset; $serve.first = '403'; $serve.second = 'ok'
    $pinned = $other.MemberSha256; $other.MemberSha256 = '0' * 64
    $problem = Run-Main
    Check ($problem -match 'does not match its pinned size and SHA-256') "wrong program in the zip: $problem"
    Check (-not (Test-Path -LiteralPath (Join-Path $Dir 'busybox'))) 'wrong program in the zip: something was installed'
    Check (-not (Get-ChildItem -LiteralPath $Dir -Recurse -Filter member.exe)) 'wrong program in the zip: it was left behind'
    $other.MemberSha256 = $pinned

    # 8. a zip saved by hand is used when neither address answers
    Reset; $serve.first = '403'; $serve.second = '403'
    New-Item -ItemType Directory -Force -Path (Join-Path $repo 'downloads') | Out-Null
    Copy-Item -LiteralPath $secondZip -Destination (Join-Path (Join-Path $repo 'downloads') $other.File)
    $problem = Run-Main
    Check ($problem -eq '' -and -not ($calls -contains 'second')) "by hand: asked $($calls -join ',') $problem"
    Installed-From $other.MemberSha256 'by hand'
}
finally {
    if (Test-Path -LiteralPath $work) { [IO.Directory]::Delete($work, $true) }
}
Write-Host "portable fallback: $failed failed"
if ($failed) { exit 1 }
