# No downloads: checks how scripts\portable.ps1 unpacks a zip when tar.exe ends with exit code 1 after writing the files
# ("ninja.exe: Can't restore time: Invalid argument" on an SD card or exFAT drive, a player's report), and when it leaves
# files out. Stand-ins for tar.exe are put in through PS2_PORTABLE_TAR. Each case runs in a fresh PowerShell.
#   powershell -ExecutionPolicy Bypass -File tests\portable_unpack.ps1      prints "portable unpack: 0 failed"

$ErrorActionPreference = 'Stop'
$repo = Split-Path -Parent $PSScriptRoot
$script = Join-Path $repo 'scripts\portable.ps1'
$work = Join-Path ([IO.Path]::GetTempPath()) ("portable-unpack-" + [guid]::NewGuid().ToString('N'))
$failed = 0
function Check([bool]$ok, [string]$message) { if (-not $ok) { $script:failed++; Write-Host "FAIL: $message" } }

# A zip with a file, a folder with a file, and (when $slip) one entry that points out of the folder.
function New-TestZip([string]$path, [bool]$slip) {
    Add-Type -AssemblyName System.IO.Compression.FileSystem
    $zip = [IO.Compression.ZipFile]::Open($path, 'Create')
    try {
        foreach ($e in @(@('ninja.exe', ('MZ' + ('x' * 5000))), @('sub/readme.txt', "hello`n"), @('sub/deeper/empty.txt', ''))) {
            $entry = $zip.CreateEntry($e[0])
            $entry.LastWriteTime = [DateTimeOffset]::new(1980, 1, 1, 0, 0, 0, [TimeSpan]::Zero)
            $w = New-Object IO.StreamWriter($entry.Open())
            $w.Write($e[1]); $w.Dispose()
        }
        if ($slip) {
            $w = New-Object IO.StreamWriter($zip.CreateEntry('../evil.txt').Open()); $w.Write('x'); $w.Dispose()
        }
    }
    finally { $zip.Dispose() }
}

# Runs Unpack-Zip in a fresh PowerShell with the given stand-in for tar.exe; returns the output lines, the exit code and the folder.
function Run-Unpack([string]$zip, [string]$into, [string]$tar, [string]$log) {
    $code = "`$env:PS2_PORTABLE_TAR = '$tar'; `$env:PS2_FAKE_TAR_LOG = '$log'; . '$script' -Dir '$work'; " +
            "try { Unpack-Zip '$zip' '$into'; 'done' } catch { 'ERROR ' + `$_.Exception.Message }"
    $out = & powershell.exe -NoProfile -ExecutionPolicy Bypass -Command $code
    ,@($out)
}
function Has-Files([string]$into) {
    (Test-Path -LiteralPath (Join-Path $into 'ninja.exe')) -and
    ((Get-Item -LiteralPath (Join-Path $into 'ninja.exe')).Length -eq 5002) -and
    ((Get-Content -LiteralPath (Join-Path $into 'sub\readme.txt') -Raw).Trim() -eq 'hello') -and
    (Test-Path -LiteralPath (Join-Path $into 'sub\deeper\empty.txt'))
}

try {
    New-Item -ItemType Directory -Path $work -Force | Out-Null
    $real = Join-Path $env:SystemRoot 'System32\tar.exe'
    $zip = Join-Path $work 'tool.zip'
    New-TestZip $zip $false
    $log = Join-Path $work 'tar-args.txt'

    # Stand-in 1: writes everything, then complains about a time and exits with 1 (what the handheld's drive did).
    $timeFail = Join-Path $work 'tar-time.cmd'
    Set-Content -LiteralPath $timeFail -Encoding ASCII -Value @(
        '@echo off', 'echo %*>> "%PS2_FAKE_TAR_LOG%"', ('"' + $real + '" %*'),
        'echo ninja.exe: Can''t restore time: Invalid argument 1>&2', 'echo tar.exe: Error exit delayed from previous errors. 1>&2', 'exit /b 1')
    # Stand-in 2: writes only the first file, then fails: the unpacking is not complete.
    $partial = Join-Path $work 'tar-partial.cmd'
    Set-Content -LiteralPath $partial -Encoding ASCII -Value @(
        '@echo off', 'echo %*>> "%PS2_FAKE_TAR_LOG%"', 'echo MZ> ninja.exe.tmp', 'exit /b 1')

    # 1. the real tar.exe, as it is
    $into = Join-Path $work 'o1'; New-Item -ItemType Directory -Path $into | Out-Null
    $out = Run-Unpack $zip $into '' $log
    Check ($out -contains 'done') "real tar.exe: $out"
    Check (Has-Files $into) 'real tar.exe: the files are not right'

    # 2. exit code 1, all files there: goes on, says so, does not unpack twice
    $into = Join-Path $work 'o2'; New-Item -ItemType Directory -Path $into | Out-Null
    Remove-Item -LiteralPath $log -ErrorAction SilentlyContinue
    $out = Run-Unpack $zip $into $timeFail $log
    Check ($out -contains 'done') "time failure: $out"
    Check (($out -join ' ') -match 'every file of the archive is there') "time failure: no note: $out"
    Check (Has-Files $into) 'time failure: the files are not right'
    Check ((Get-Content -LiteralPath $log -Raw) -match '-xmf') 'tar.exe was not asked to leave the times alone (-m)'

    # 3. exit code 1, files missing: unpacked again with .NET, over the leftovers
    $into = Join-Path $work 'o3'; New-Item -ItemType Directory -Path $into | Out-Null
    $out = Run-Unpack $zip $into $partial $log
    Check ($out -contains 'done') "partial: $out"
    Check (($out -join ' ') -match 'trying again with .NET') "partial: no note: $out"
    Check (Has-Files $into) 'partial: the files are not right'
    Check (-not (Test-Path -LiteralPath (Join-Path $into 'ninja.exe.tmp'))) 'partial: the leftover was not cleared'

    # 4. an entry that points out of the folder is refused (no tar.exe: the .NET path)
    $slipZip = Join-Path $work 'slip.zip'; New-TestZip $slipZip $true
    $into = Join-Path $work 'o4'; New-Item -ItemType Directory -Path $into | Out-Null
    $out = Run-Unpack $slipZip $into (Join-Path $work 'no-such-tar.exe') $log
    Check (($out -join ' ') -match 'ERROR .*outside its folder') "zip slip: $out"
    Check (-not (Test-Path -LiteralPath (Join-Path $work 'evil.txt'))) 'zip slip: the file was written outside'

    # 5. no tar.exe at all: .NET
    $into = Join-Path $work 'o5'; New-Item -ItemType Directory -Path $into | Out-Null
    $out = Run-Unpack $zip $into (Join-Path $work 'no-such-tar.exe') $log
    Check ($out -contains 'done') "no tar.exe: $out"
    Check (Has-Files $into) 'no tar.exe: the files are not right'
}
finally {
    if (Test-Path -LiteralPath $work) { Remove-Item -LiteralPath $work -Recurse -Force }
}
Write-Host "portable unpack: $failed failed"
exit $(if ($failed) { 1 } else { 0 })
