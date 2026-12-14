# No downloads: checks which BusyBox build scripts\portable.ps1 picks for a Windows build number, and that the
# "is it installed" check accepts the build that is there only when it is the right one for that Windows.
# PS2_PORTABLE_WINBUILD fakes the build number (the plain build is for Windows 10 before 1903, build 18362).
#   powershell -ExecutionPolicy Bypass -File tests\portable_busybox.ps1      prints "portable busybox: 0 failed"

$ErrorActionPreference = 'Stop'
$repo = Split-Path -Parent $PSScriptRoot
$script = Join-Path $repo 'scripts\portable.ps1'
$work = Join-Path ([IO.Path]::GetTempPath()) ("portable-busybox-" + [guid]::NewGuid().ToString('N'))
$failed = 0
function Check([bool]$ok, [string]$message) { if (-not $ok) { $script:failed++; Write-Host "FAIL: $message" } }

$unicode = '6e263d154d8548d1eb936f65d1d8312c80df31c45974e48d6335e4dcc0f4f34c'
$plain = '07bb1e5b095b00d68a695481f9240879f33c5724b40aa2308f999d54ed78f075'
# What portable.ps1 picks, run in a fresh PowerShell each time (the choice is made once, when the file is loaded).
function Get-Pick([string]$build) {
    $code = "`$env:PS2_PORTABLE_WINBUILD = '$build'; . '$script' -Dir '$work'; " +
            "`$b = `$tools | Where-Object { `$_.Name -eq 'busybox' }; " +
            "`$b.File + ' ' + `$b.Sha256 + ' ' + `$b.Size + ' ' + `$b.Url + ' ' + [bool](Is-Installed `$b)"
    $out = & powershell.exe -NoProfile -ExecutionPolicy Bypass -Command $code
    if ($LASTEXITCODE -ne 0) { throw "portable.ps1 failed for build $build" }
    $parts = ([string]$out).Trim() -split ' '
    @{ File = $parts[0]; Sha256 = $parts[1]; Size = $parts[2]; Url = $parts[3]; Installed = $parts[4] }
}

try {
    New-Item -ItemType Directory -Path (Join-Path $work 'busybox') -Force | Out-Null
    Set-Content -LiteralPath (Join-Path $work 'busybox\busybox.exe') -Value 'x' -Encoding ASCII
    $applets = 'ln,realpath,sha256sum,sha1sum,md5sum,cksum,sleep,tee,stat,seq,nproc'
    $marker = Join-Path $work 'busybox\.installed'

    foreach ($case in @(@('17763', 'busybox-w64-FRP-6075-g169694ebd.exe', $plain, '719360'),
                        @('18361', 'busybox-w64-FRP-6075-g169694ebd.exe', $plain, '719360'),
                        @('18362', 'busybox-w64u-FRP-6075-g169694ebd.exe', $unicode, '675840'),
                        @('26200', 'busybox-w64u-FRP-6075-g169694ebd.exe', $unicode, '675840'))) {
        $build, $file, $hash, $size = $case
        # installed: the Unicode build
        Set-Content -LiteralPath $marker -Value "$unicode $applets" -Encoding ASCII
        $pick = Get-Pick $build
        Check ($pick.File -eq $file) "build ${build}: picked $($pick.File)"
        Check ($pick.Sha256 -eq $hash) "build ${build}: hash $($pick.Sha256)"
        Check ($pick.Size -eq $size) "build ${build}: size $($pick.Size)"
        Check ($pick.Url -eq "https://frippery.org/files/busybox/$file") "build ${build}: url $($pick.Url)"
        Check ($pick.Installed -eq [string]($hash -eq $unicode)) "build ${build}: Unicode build installed counts as $($pick.Installed)"
        # installed: the plain build
        Set-Content -LiteralPath $marker -Value "$plain $applets" -Encoding ASCII
        $pick = Get-Pick $build
        Check ($pick.Installed -eq [string]($hash -eq $plain)) "build ${build}: plain build installed counts as $($pick.Installed)"
    }
    # without the fake the real build number of this PC is used: it must be a number and pick one of the two
    $pick = Get-Pick ''
    Check (@($plain, $unicode) -contains $pick.Sha256) "this PC: picked $($pick.File)"
}
finally {
    if (Test-Path -LiteralPath $work) { Remove-Item -LiteralPath $work -Recurse -Force }
}
Write-Host "portable busybox: $failed failed"
if ($failed) { exit 1 }
