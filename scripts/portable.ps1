# Fetches a portable toolchain into one folder, so scripts/port.sh runs on a Windows PC that has nothing installed:
# no Git, Python, compiler or CMake, and no administrator rights. Downloads only from the official release pages,
# checks every file against a pinned SHA-256, unpacks the zips and writes env.ps1 + shell.cmd. BusyBox has a second
# source for the day its own site does not give it (the busybox.exe of Git for Windows' MinGit-busybox). Safe to run again:
# whatever is already there and valid is skipped. Details: docs/portable.md
#
#   powershell -ExecutionPolicy Bypass -File scripts\portable.ps1             download and unpack what is missing
#   powershell -ExecutionPolicy Bypass -File scripts\portable.ps1 -Check      only report what is there (exit 1 if not all)
#   tools\portable\shell.cmd                                                  a window with only these tools on the PATH
#
# -Dir        where to put it (default: <repo>\tools\portable, which git ignores)
# -Force      download and unpack everything again
# -KeepArchives  keep the downloaded zips in <Dir>\downloads (default: delete each after unpacking)
# -NoTar      unpack with .NET instead of tar.exe (slower; for a Windows 10 that has no tar.exe). The script also falls back to .NET
#             by itself when tar.exe leaves a zip half unpacked
# -ForApp     also print "@app download <bytes done> <bytes total>" about twice a second while a file downloads, which
#             the Windows app (app\app.ps1) reads for its progress bar. Without it the output is unchanged.
#
# The app also dot-sources this file (. scripts\portable.ps1) to read $tools and call Is-Installed; that defines the
# functions and runs nothing.

param(
    [string]$Dir = (Join-Path (Split-Path -Parent $PSScriptRoot) 'tools\portable'),
    [switch]$Check,
    [switch]$Force,
    [switch]$KeepArchives,
    [switch]$NoTar,
    [switch]$ForApp
)

$ErrorActionPreference = 'Stop'
Set-StrictMode -Version 2
$ProgressPreference = 'SilentlyContinue'

# Every tool is one official zip. Probe is a file that must exist after unpacking; Top is the single folder the zip
# wraps its files in (empty when the files sit at the top of the zip). Runs is a command that shows that the tool works.
$tools = @(
    @{ Name = 'llvm-mingw'; Title = 'llvm-mingw 20260908 (clang 23.1.1, UCRT, x86_64)'
       File = 'llvm-mingw-20260908-ucrt-x86_64.zip'
       Url  = 'https://github.com/mstorsjo/llvm-mingw/releases/download/20260908/llvm-mingw-20260908-ucrt-x86_64.zip'
       Sha256 = '1bcf74d06b724aeecaa6412ca85f5b26fb1da770e7cdcefa9263c9c5c3ad34b6'; Size = 190677197
       Top = 'llvm-mingw-20260908-ucrt-x86_64'; Probe = 'bin\clang++.exe'
       Runs = @('bin\clang++.exe', '--version') },
    @{ Name = 'cmake'; Title = 'CMake 4.4.4'
       File = 'cmake-4.4.4-windows-x86_64.zip'
       Url  = 'https://github.com/Kitware/CMake/releases/download/v4.4.4/cmake-4.4.4-windows-x86_64.zip'
       Sha256 = 'bace36e94b31c68ab6fa295f26dfa11219e0701cf7c94b0284a7d1cb13dac536'; Size = 54400562
       Top = 'cmake-4.4.4-windows-x86_64'; Probe = 'bin\cmake.exe'
       Runs = @('bin\cmake.exe', '--version') },
    @{ Name = 'ninja'; Title = 'Ninja 1.13.2'
       File = 'ninja-win.zip'
       Url  = 'https://github.com/ninja-build/ninja/releases/download/v1.13.2/ninja-win.zip'
       Sha256 = '07fc8261b42b20e71d1720b39068c2e14ffcee6396b76fb7a795fb460b78dc65'; Size = 291570
       Top = ''; Probe = 'ninja.exe'
       Runs = @('ninja.exe', '--version') },
    @{ Name = 'python'; Title = 'Python 3.13.16 (embeddable package, amd64)'
       File = 'python-3.13.16-embed-amd64.zip'
       Url  = 'https://www.python.org/ftp/python/3.13.16/python-3.13.16-embed-amd64.zip'
       Sha256 = '97dae5274cc54867065e8d5a3226e48c35017ed332a0fdb0e27d5b5821961297'; Size = 11439094
       Top = ''; Probe = 'python.exe'
       # more than --version, which answers before Python has loaded its library
       Runs = @('python.exe', '-I', '-c', "import sys, zlib, hashlib, subprocess; print('Python ' + sys.version.split()[0])") },
    @{ Name = 'mingit'; Title = 'MinGit 2.56.0.2 (64-bit): bash and the Unix tools'
       File = 'MinGit-2.56.0.2-64-bit.zip'
       Url  = 'https://github.com/git-for-windows/git/releases/download/v2.56.0.windows.2/MinGit-2.56.0.2-64-bit.zip'
       Sha256 = 'da35e72aa21c005a5a0d298cfbae110bc1609a815730ea0dde84b01a1b3cd3be'; Size = 39806486
       Top = ''; Probe = 'usr\bin\sh.exe'
       Runs = @('usr\bin\bash.exe', '--version') },
    # One exe, not a zip. MinGit lacks a few small commands the scripts use (sleep, tee, cksum, stat, ln, realpath,
    # sha256sum, ...); BusyBox has them all. Each name in Applets becomes a copy of busybox.exe (it works out what to do
    # from its own file name). The folder comes after MinGit on the PATH, so MinGit's GNU tools win where both exist.
    # File, Url, Sha256 and Size are filled in below: the Unicode build, or the plain one on a Windows older than 1903.
    @{ Name = 'busybox'; Title = 'BusyBox for Windows FRP-6075 (64-bit): the small Unix commands MinGit lacks'
       Single = 'busybox.exe'; Top = ''; Probe = 'busybox.exe'; Runs = @('busybox.exe', '--help')
       Applets = @('ln', 'realpath', 'sha256sum', 'sha1sum', 'md5sum', 'cksum', 'sleep', 'tee', 'stat', 'seq', 'nproc') }
)

# The Windows build number (10.0.<build>), from the registry because .NET may report an older version to some hosts.
# PS2_PORTABLE_WINBUILD fakes it, for tests only (tests\portable_busybox.ps1).
function Get-WindowsBuild {
    if ($env:PS2_PORTABLE_WINBUILD) { return [int]$env:PS2_PORTABLE_WINBUILD }
    try {
        $value = (Get-ItemProperty -LiteralPath 'HKLM:\SOFTWARE\Microsoft\Windows NT\CurrentVersion' -Name CurrentBuildNumber).CurrentBuildNumber
        return [int]$value
    }
    catch { return [Environment]::OSVersion.Version.Build }
}

# BusyBox's Unicode build (w64u) carries a manifest that switches the program to the UTF-8 code page, so its commands
# take any file name (Chinese letters in a folder name on a Western Windows). Windows before 10 version 1903 (build
# 18362) does not know that manifest entry and BusyBox then refuses to start ("UTF8 manifest not supported"), which
# stopped every build for a player on Windows 10 LTSC 1809 (build 17763). There the plain build (w64) of the same version
# is used. What it loses: its commands (ln, sha256sum, stat, tee, ...) see file names in the ANSI code page, so the app's
# folder must not hold letters outside it (Chinese letters on a Western Windows); accented letters such as German or
# French ones still work. The Unicode build cannot run there at all, so the plain one only adds. A Windows that is
# updated to 1903 or later gets the Unicode build (0.7 MB) at the next start, because the marker names the hash.
$busybox = $tools | Where-Object { $_.Name -eq 'busybox' } | Select-Object -First 1
if ((Get-WindowsBuild) -ge 18362) {
    $busybox.File = 'busybox-w64u-FRP-6075-g169694ebd.exe'
    $busybox.Sha256 = '6e263d154d8548d1eb936f65d1d8312c80df31c45974e48d6335e4dcc0f4f34c'; $busybox.Size = 675840
}
else {
    $busybox.File = 'busybox-w64-FRP-6075-g169694ebd.exe'
    $busybox.Sha256 = '07bb1e5b095b00d68a695481f9240879f33c5724b40aa2308f999d54ed78f075'; $busybox.Size = 719360
}
$busybox.Url = "https://frippery.org/files/busybox/$($busybox.File)"
# The second source, used only when the download above fails: the same program (busybox-w32, the fork Git for Windows
# ships) inside the MinGit-busybox zip of the release that MinGit comes from. It has every command of Applets and no
# UTF-8 manifest, so the same one serves both Windows builds above. Both the zip and the exe taken out of it are pinned.
$busybox.Fallback = @{
    Name = 'busybox'; File = 'MinGit-2.56.0.2-busybox-64-bit.zip'
    Url = 'https://github.com/git-for-windows/git/releases/download/v2.56.0.windows.2/MinGit-2.56.0.2-busybox-64-bit.zip'
    Sha256 = 'a8a9172a6747926648b78a3411f3b94813dd22da8a8ec5dbe61122bc414edd63'; Size = 35287516
    Member = 'ucrt64/bin/busybox.exe'; MemberSize = 837632
    MemberSha256 = '1f1ba351c0e5e5cc1fc0316517d0474d782465b636e0e04f42f87d8449410bb3'
}
# Space to have free on the drive: the zips plus the unpacked tools (measured 1.25 GB) plus room for wgpu and SDL2.
$neededBytes = 2GB

function Say([string]$text) { Write-Host $text }
function Fail([string]$text) { throw $text }
function Mb([double]$bytes) { '{0:0.#}' -f ($bytes / 1MB) }

$Dir = [IO.Path]::GetFullPath($Dir)
$archives = Join-Path $Dir 'downloads'
$scratch = Join-Path $Dir '.unpack'
$repo = Split-Path -Parent $PSScriptRoot

function Marker($tool) { Join-Path (Join-Path $Dir $tool.Name) '.installed' }
# What the marker file must say for a tool to count as installed: the hash, and for BusyBox also its list of commands.
function Stamp($tool, [string]$hash = $tool.Sha256) {
    if ($tool.ContainsKey('Applets')) { return "$hash $($tool.Applets -join ',')" }
    return $hash
}
# Installed from either source counts: nothing is fetched again only because it came from the second one.
function Is-Installed($tool) {
    $marker = Marker $tool
    if (-not (Test-Path -LiteralPath $marker)) { return $false }
    $stamps = @(Stamp $tool)
    if ($tool.ContainsKey('Fallback')) { $stamps += Stamp $tool $tool.Fallback.MemberSha256 }
    ($stamps -contains (Get-Content -LiteralPath $marker -Raw).Trim()) -and
        (Test-Path -LiteralPath (Join-Path (Join-Path $Dir $tool.Name) $tool.Probe))
}

# Downloads $tool.Url to $dest. GitHub's servers time out now and then for some players, so a failed try is repeated (5 tries,
# 5 seconds apart; every try continues the half-finished file). Only when the last one fails does the script stop, and then
# it says how to fetch the file by hand (docs\fetch-retry.md).
function Download-File($tool, [string]$dest, [int]$tries = 5) {
    for ($try = 1; $try -le $tries; $try++) {
        try { Download-Once $tool $dest; return }
        catch {
            if ($try -lt $tries) {
                Say "  $(($_.Exception.Message -split "`n")[0].Trim())"
                Say "  trying again in 5 seconds (try $($try + 1) of $tries)"
                Start-Sleep -Seconds 5
                continue
            }
            $hand = Join-Path $repo 'downloads'
            Fail ($_.Exception.Message + "`n  To get it by hand: open $($tool.Url) in a browser, save the file as $($tool.File), " +
                  "put it into $hand, then run this again (in the app: press Try again).")
        }
    }
}

# One try to download $tool.Url to $dest, continuing a half-finished <dest>.part when the server allows it.
function Download-Once($tool, [string]$dest) {
    $part = "$dest.part"
    $total = [int64]$tool.Size
    $have = 0
    if (Test-Path -LiteralPath $part) { $have = (Get-Item -LiteralPath $part).Length }
    if ($have -gt $total) { Remove-Item -LiteralPath $part -Force; $have = 0 }
    if ($have -eq $total) { Move-Item -LiteralPath $part -Destination $dest -Force; return }

    $request = [Net.HttpWebRequest]::Create($tool.Url)
    $request.UserAgent = 'ps2-native-recomp-portable'
    $request.Proxy = [Net.WebRequest]::GetSystemWebProxy()
    $request.Proxy.Credentials = [Net.CredentialCache]::DefaultCredentials
    $request.ReadWriteTimeout = 60000
    $request.Timeout = 60000
    if ($have -gt 0) { $request.AddRange([int64]$have) }
    try { $response = $request.GetResponse() }
    catch {
        $detail = $_.Exception.Message
        if ($_.Exception.InnerException) { $detail = $_.Exception.InnerException.Message }
        Fail "Could not reach $($tool.Url)`n  $detail"
    }
    try {
        $append = ($have -gt 0) -and ([int]$response.StatusCode -eq 206)
        if (-not $append) { $have = 0 }
        $mode = if ($append) { [IO.FileMode]::Append } else { [IO.FileMode]::Create }
        $stream = $response.GetResponseStream()
        $output = New-Object IO.FileStream($part, $mode, [IO.FileAccess]::Write)
        try {
            $buffer = New-Object byte[] (1MB)
            $done = $have
            $nextReport = [Math]::Floor($done * 10 / $total) + 1
            $clock = [Diagnostics.Stopwatch]::StartNew()
            $lastBytes = -1000
            if ($have -gt 0) { Say "  continuing at $(Mb $have) of $(Mb $total) MB" }
            while (($read = $stream.Read($buffer, 0, $buffer.Length)) -gt 0) {
                $output.Write($buffer, 0, $read)
                $done += $read
                if ($ForApp -and $clock.ElapsedMilliseconds -ge ($lastBytes + 500)) {
                    $lastBytes = $clock.ElapsedMilliseconds
                    # The second source is bigger than what the app counts for this tool: show it on the app's scale.
                    if ($tool.ContainsKey('Shown')) { Say "@app download $([int64]($done * $tool.Shown / $total)) $($tool.Shown)" }
                    else { Say "@app download $done $total" }
                }
                if ($total -gt 5MB -and ($done * 10 / $total) -ge $nextReport -and $nextReport -le 10) {
                    Say ("  {0} of {1} MB ({2}%)" -f (Mb $done), (Mb $total), ($nextReport * 10))
                    $nextReport++
                }
            }
        }
        finally { $output.Dispose(); $stream.Dispose() }
    }
    catch {
        Fail "The download of $($tool.File) stopped: $($_.Exception.Message)`n  Run this script again; it continues where it stopped."
    }
    finally { $response.Close() }
    Move-Item -LiteralPath $part -Destination $dest -Force
}

function Get-Verified($tool, [int]$tries = 5) {
    $zip = Join-Path $archives $tool.File
    for ($attempt = 1; $attempt -le 2; $attempt++) {
        if (-not (Test-Path -LiteralPath $zip)) {
            # A file the player saved by hand into <repo>\downloads (its name from the URL) is used instead of downloading.
            # It is copied, so a wrong one is only thrown away as a copy (the check below) and the next try downloads.
            $hand = Join-Path (Join-Path $repo 'downloads') $tool.File
            if (($attempt -eq 1) -and (Test-Path -LiteralPath $hand)) {
                Say "  using the file you saved by hand: $hand"
                New-Item -ItemType Directory -Force -Path $archives | Out-Null
                Copy-Item -LiteralPath $hand -Destination $zip -Force
            }
            else { Download-File $tool $zip $tries }
        }
        $actual = (Get-FileHash -LiteralPath $zip -Algorithm SHA256).Hash.ToLower()
        if ($actual -eq $tool.Sha256) { Say '  checksum ok'; return $zip }
        Remove-Item -LiteralPath $zip -Force
        if (Test-Path -LiteralPath "$zip.part") { Remove-Item -LiteralPath "$zip.part" -Force }
        if ($attempt -eq 2) {
            Fail ("The file $($tool.File) does not match its pinned SHA-256, so it was deleted and not used.`n" +
                  "  expected $($tool.Sha256)`n  got      $actual`n" +
                  "  A damaged download or a proxy that rewrites files can cause this. Run the script again; if it fails again, " +
                  "the file at the source has changed and the pin in scripts\portable.ps1 needs a review.")
        }
        Say '  checksum does not match: downloading it once more'
    }
}

# tar.exe takes its command line in the ANSI code page, so it cannot open a folder with letters outside it (Chinese on a
# Western Windows). Its working directory is passed on as Unicode, though: it runs inside the zip's folder with the plain
# file name and a relative target. $null when the two folders have no common parent (another drive).
function Get-RelativePath([string]$from, [string]$to) {
    $a = @([IO.Path]::GetFullPath($from).TrimEnd('\').Split('\'))
    $b = @([IO.Path]::GetFullPath($to).TrimEnd('\').Split('\'))
    $common = 0
    while ($common -lt $a.Count -and $common -lt $b.Count -and $a[$common] -ieq $b[$common]) { $common++ }
    if ($common -eq 0) { return $null }
    $parts = @()
    for ($i = $common; $i -lt $a.Count; $i++) { $parts += '..' }
    for ($i = $common; $i -lt $b.Count; $i++) { $parts += $b[$i] }
    if ($parts.Count -eq 0) { return '.' }
    $parts -join '\'
}

function Test-AnsiSafe([string]$text) {
    $ansi = [Text.Encoding]::Default   # the system's ANSI code page (Windows PowerShell 5.1 runs on .NET Framework)
    $ansi.GetString($ansi.GetBytes($text)) -ceq $text
}

# Test hook: PS2_PORTABLE_TAR names another program for tar.exe (tests\portable_unpack.ps1 uses stand-ins that fail the way a drive does).
function Get-TarExe {
    if ($env:PS2_PORTABLE_TAR) { return $env:PS2_PORTABLE_TAR }
    Join-Path $env:SystemRoot 'System32\tar.exe'
}

# Unpacks with .NET, copying the bytes of every file by hand. ZipFile.ExtractToDirectory also sets each file's time, and a drive
# that refuses that (an SD card or exFAT volume in a handheld, a player's report) stops it as it stopped tar.exe. The times of
# a toolchain's files do not matter, so none are set.
function Unpack-ZipNet([string]$zip, [string]$into) {
    Add-Type -AssemblyName System.IO.Compression.FileSystem
    $root = [IO.Path]::GetFullPath($into).TrimEnd('\') + '\'
    $archive = [IO.Compression.ZipFile]::OpenRead($zip)
    try {
        foreach ($entry in $archive.Entries) {
            $path = [IO.Path]::GetFullPath((Join-Path $root ($entry.FullName -replace '/', '\')))
            if (-not $path.StartsWith($root, [StringComparison]::OrdinalIgnoreCase)) { Fail "$zip holds a file outside its folder ($($entry.FullName)); not unpacked." }
            if ($entry.FullName.EndsWith('/') -or $entry.FullName.EndsWith('\')) {
                New-Item -ItemType Directory -Force -Path $path | Out-Null
                continue
            }
            New-Item -ItemType Directory -Force -Path (Split-Path -Parent $path) | Out-Null
            $in = $entry.Open()
            try {
                $out = [IO.File]::Create($path)
                try { $in.CopyTo($out) } finally { $out.Dispose() }
            }
            finally { $in.Dispose() }
        }
    }
    finally { $archive.Dispose() }
}

# True when every file of the zip is in the folder with the size the zip gives it.
function Test-Unpacked([string]$zip, [string]$into) {
    Add-Type -AssemblyName System.IO.Compression.FileSystem
    $archive = [IO.Compression.ZipFile]::OpenRead($zip)
    try {
        foreach ($entry in $archive.Entries) {
            if ($entry.FullName.EndsWith('/') -or $entry.FullName.EndsWith('\')) { continue }
            $item = Get-Item -LiteralPath (Join-Path $into ($entry.FullName -replace '/', '\')) -Force -ErrorAction SilentlyContinue
            if (-not $item -or $item.PSIsContainer -or $item.Length -ne $entry.Length) { return $false }
        }
    }
    finally { $archive.Dispose() }
    return $true
}

function Unpack-Zip([string]$zip, [string]$into) {
    $tar = Get-TarExe
    $dir = Split-Path -Parent $zip
    $name = Split-Path -Leaf $zip
    $relative = Get-RelativePath $dir $into
    if ((Test-Path -LiteralPath $tar) -and -not $NoTar -and $relative -and (Test-AnsiSafe $name) -and (Test-AnsiSafe $relative)) {
        # -m: do not set the files' times. A drive that cannot take a time (a player's report: "ninja.exe: Can't restore
        # time: Invalid argument" on an SD card) makes tar.exe end with exit code 1 after it has written every file.
        Push-Location -LiteralPath $dir
        try {
            & $tar -xmf $name -C $relative
            $code = $LASTEXITCODE
        }
        finally { Pop-Location }
        if ($code -ne 0) {
            # The zip's checksum was checked before. If all its files are here, the exit code was about something small.
            if (Test-Unpacked $zip $into) {
                Say "  tar.exe ended with exit code $code, but every file of the archive is there: going on"
            }
            else {
                Say "  tar.exe could not unpack it (exit code $code): trying again with .NET"
                Get-ChildItem -LiteralPath $into -Force | Remove-Item -Recurse -Force
                Unpack-ZipNet $zip $into
            }
        }
    }
    else {
        Unpack-ZipNet $zip $into
    }
}

# The reason of a failed download in one line (the message of Download-File or Get-Verified).
function Get-Reason([string]$message) {
    $lines = @($message -split "`r?`n" | ForEach-Object { $_.Trim() })
    if ($lines.Count -gt 1 -and $lines[0] -match '^Could not reach ') { return "$($lines[0]): $($lines[1])" }
    $lines[0]
}

# Takes $member out of the zip into $dest and refuses it unless size and SHA-256 are the pinned ones. Nothing runs it first.
function Expand-Member([string]$zip, $source, [string]$dest) {
    Add-Type -AssemblyName System.IO.Compression.FileSystem
    $archive = [IO.Compression.ZipFile]::OpenRead($zip)
    try {
        $entry = $archive.GetEntry($source.Member)
        if (-not $entry) { Fail "$($source.File) does not hold $($source.Member)." }
        $in = $entry.Open()
        try {
            $out = [IO.File]::Create($dest)
            try { $in.CopyTo($out) } finally { $out.Dispose() }
        }
        finally { $in.Dispose() }
    }
    finally { $archive.Dispose() }
    $size = (Get-Item -LiteralPath $dest).Length
    $hash = (Get-FileHash -LiteralPath $dest -Algorithm SHA256).Hash.ToLower()
    if ($size -ne $source.MemberSize -or $hash -ne $source.MemberSha256) {
        Remove-Item -LiteralPath $dest -Force
        Fail "$($source.Member) of $($source.File) does not match its pinned size and SHA-256, so it was not used."
    }
}

# The program of a one-exe tool with a second source: from its own site, else out of the other release. Returns the exe
# (checked), the hash the marker gets, the bytes downloaded and the files to delete afterwards.
function Get-Single($tool) {
    $other = $tool.Fallback
    # two tries only: a site that refuses (403) does so every time, and the second source is waiting
    try {
        $exe = Get-Verified $tool 2
        return @{ Exe = $exe; Hash = $tool.Sha256; Bytes = $tool.Size; Remove = @($exe) }
    }
    catch { $first = Get-Reason $_.Exception.Message }
    $leftover = Join-Path $archives "$($tool.File).part"
    if (Test-Path -LiteralPath $leftover) { Remove-Item -LiteralPath $leftover -Force }
    Say "  BusyBox's own site did not give it ($first), so it is taken from Git for Windows instead: $(Mb $other.Size) MB"
    try {
        $other.Shown = $tool.Size
        $zip = Get-Verified $other
        $exe = Join-Path $scratch 'member.exe'
        Expand-Member $zip $other $exe
    }
    catch {
        $second = Get-Reason $_.Exception.Message
        Fail ("BusyBox could not be downloaded from either place:`n" +
              "  $($tool.Url)`n    $first`n  $($other.Url)`n    $second`n" +
              "  To get it by hand: open one of the two addresses in a browser, keep the file's name ($($tool.File) or $($other.File)), " +
              "put it into $(Join-Path $repo 'downloads'), then run this again (in the app: press Try again).")
    }
    @{ Exe = $exe; Hash = $other.MemberSha256; Bytes = $other.Size; Remove = @($zip) }
}

function Install-Tool($tool) {
    $target = Join-Path $Dir $tool.Name
    if (Test-Path -LiteralPath $scratch) { Remove-Item -LiteralPath $scratch -Recurse -Force }
    New-Item -ItemType Directory -Path $scratch | Out-Null
    $hash = $tool.Sha256
    $script:bytesGot = $tool.Size
    if ($tool.ContainsKey('Single')) {
        $got = Get-Single $tool
        $hash = $got.Hash
        $script:bytesGot = $got.Bytes
        $zips = $got.Remove
        Say '  setting up'
        $root = Join-Path $scratch $tool.Name
        New-Item -ItemType Directory -Path $root | Out-Null
        Copy-Item -LiteralPath $got.Exe -Destination (Join-Path $root $tool.Single)
        foreach ($applet in $tool.Applets) { Copy-Item -LiteralPath $got.Exe -Destination (Join-Path $root "$applet.exe") }
    }
    else {
        $zip = Get-Verified $tool
        $zips = @($zip)
        Say '  unpacking'
        Unpack-Zip $zip $scratch
        $root = $scratch
        if ($tool.Top) { $root = Join-Path $scratch $tool.Top }
        if (-not (Test-Path -LiteralPath (Join-Path $root $tool.Probe))) {
            Fail "$($tool.File) unpacked, but $($tool.Probe) is not in it. The zip is not what this script expects."
        }
    }
    if (Test-Path -LiteralPath $target) { Remove-Item -LiteralPath $target -Recurse -Force }
    Move-Item -LiteralPath $root -Destination $target
    if (Test-Path -LiteralPath $scratch) { Remove-Item -LiteralPath $scratch -Recurse -Force }

    if ($tool.Name -eq 'mingit') {
        # MinGit ships bash as sh.exe only. Git Bash starts it as "bash" (the scripts say #!/usr/bin/env bash), so
        # give it that name too; the same program behaves as bash when it is called bash.
        Copy-Item -LiteralPath (Join-Path $target 'usr\bin\sh.exe') -Destination (Join-Path $target 'usr\bin\bash.exe') -Force
    }
    Set-Content -LiteralPath (Marker $tool) -Value (Stamp $tool $hash) -Encoding ASCII
    if (-not $KeepArchives) { foreach ($file in $zips) { if (Test-Path -LiteralPath $file) { Remove-Item -LiteralPath $file -Force } } }
}

# The files that make a window "clean": only these tools and Windows itself are on the PATH.
function Write-EnvFiles {
    $envPs1 = @'
# Generated by scripts\portable.ps1. Dot-source it:  . .\env.ps1
# Leaves this PowerShell window with only the portable tools and Windows itself: the PATH is rebuilt from scratch and
# every environment variable that is not on the short list below is removed (PYTHONHOME, CXX, CMAKE_*, EMSDK, ...).
# Use a new window (shell.cmd does that). Add variables to keep with -Keep, for example  -Keep PS2_JOBS,PS2_SCALE
param([string[]]$Keep = @(), [switch]$Quiet)
$root = $PSScriptRoot
$allowed = @('SystemRoot', 'SystemDrive', 'windir', 'ComSpec', 'PATHEXT', 'TEMP', 'TMP', 'USERNAME', 'USERPROFILE',
    'APPDATA', 'LOCALAPPDATA', 'ProgramData', 'ProgramFiles', 'ProgramFiles(x86)', 'ProgramW6432', 'CommonProgramFiles',
    'CommonProgramFiles(x86)', 'CommonProgramW6432', 'ALLUSERSPROFILE', 'PUBLIC', 'HOMEDRIVE', 'HOMEPATH', 'OS',
    'NUMBER_OF_PROCESSORS', 'PROCESSOR_ARCHITECTURE', 'PROCESSOR_IDENTIFIER', 'PROCESSOR_LEVEL', 'PROCESSOR_REVISION',
    'COMPUTERNAME', 'DriverData', 'PSModulePath', 'Path') + $Keep
foreach ($name in @([Environment]::GetEnvironmentVariables().Keys)) {
    if ($allowed -notcontains $name) { [Environment]::SetEnvironmentVariable($name, $null, 'Process') }
}
$env:Path = (@(
    "$root\llvm-mingw\bin", "$root\cmake\bin", "$root\ninja", "$root\python",
    "$root\mingit\cmd", "$root\mingit\usr\bin", "$root\busybox", "$env:SystemRoot\System32") -join ';')
if (-not $Quiet) {
    Write-Host 'Portable tools are on the PATH (and nothing else):'
    Write-Host '  bash scripts/setup.sh --native-only'
    Write-Host '  bash scripts/port.sh <name> <disc image> --native-only'
}
'@
    Set-Content -LiteralPath (Join-Path $Dir 'env.ps1') -Value $envPs1 -Encoding UTF8
    $shellCmd = @"
@echo off
rem Generated by scripts\portable.ps1. Opens a window in which only the portable tools and Windows itself are on the PATH.
if exist "$repo\scripts\port.sh" ( set "start=$repo" ) else ( set "start=%~dp0" )
set "start=%start:'=''%"
powershell.exe -NoLogo -NoProfile -ExecutionPolicy Bypass -NoExit -Command "Set-Location -LiteralPath '%start%'; . '%~dp0env.ps1'"
"@
    Set-Content -LiteralPath (Join-Path $Dir 'shell.cmd') -Value $shellCmd -Encoding ASCII
}

# Starts a tool. Line is the first line it printed, Problem says why it does not work ('' when it does).
function Test-Start($tool) {
    $exe = Join-Path (Join-Path $Dir $tool.Name) $tool.Runs[0]
    $arguments = @($tool.Runs | Select-Object -Skip 1)
    try { $lines = @(& $exe @arguments) }
    catch { return @{ Line = ''; Problem = ($_.Exception.Message -split "`n")[0].Trim() } }
    $code = $LASTEXITCODE
    if ($code -ne 0) {
        $text = if ($code -lt 0) { '{0:X8}' -f $code } else { "$code" }
        return @{ Line = ''; Problem = "exit code $text" }
    }
    if ($lines.Count -eq 0) { return @{ Line = ''; Problem = 'it printed nothing' } }
    @{ Line = $lines[0]; Problem = '' }
}

function Show-Version($tool) {
    $start = Test-Start $tool
    if ($start.Problem) {
        Fail ("$($tool.Name) was unpacked but does not start ($($start.Problem)): $(Join-Path (Join-Path $Dir $tool.Name) $tool.Runs[0])`n" +
              '  A virus scanner or a failing drive can cause this. Restart the PC and try again; if it stays, let the virus scanner leave this folder alone.')
    }
    Say ("  {0,-11} {1}" -f $tool.Name, $start.Line)
}

# The program of the probe in scripts/cxx.sh, line for line (tests\portable_compiler.ps1 compares the two): what setup.sh rejects must
# not count as working here, or every build stops at the same place.
$compilerProbe = @'
#ifndef __clang__
#error not clang
#endif
#include <format>
typedef int v4i __attribute__((vector_size(16)));
int main() {
  v4i a = {1, 2, 3, 4};
  return __builtin_reduce_or(__builtin_elementwise_min(a, a)) != 7 || std::format("{}", 1).size() != 1;
}
'@

# Lets the compiler build that program, which is never run. Returns why it cannot ('' when it can). A compiler that lost some of its
# headers or libraries still starts (a player's report: 'mm_malloc.h' file not found, at every try). It works in the user's temp
# folder, as cxx.sh does, and passes plain file names only: no folder name has to be quoted.
function Test-Compiler($tool) {
    $folder = Join-Path ([IO.Path]::GetTempPath()) ('ps2-compiler-' + [guid]::NewGuid().ToString('N'))
    New-Item -ItemType Directory -Force -Path $folder | Out-Null
    try {
        [IO.File]::WriteAllText((Join-Path $folder 't.cpp'), $compilerProbe + "`n")
        $start = New-Object Diagnostics.ProcessStartInfo
        $start.FileName = Join-Path (Join-Path $Dir $tool.Name) $tool.Probe
        $start.Arguments = '-std=c++20 t.cpp -o t.exe'
        $start.WorkingDirectory = $folder
        $start.UseShellExecute = $false
        $start.CreateNoWindow = $true
        # not 2>&1: Windows PowerShell turns the first line a program writes there into an exception
        $start.RedirectStandardError = $true
        $start.StandardErrorEncoding = [Text.Encoding]::UTF8
        try { $process = [Diagnostics.Process]::Start($start) }
        catch { return ($_.Exception.Message -split "`n")[0].Trim() }
        $lines = @($process.StandardError.ReadToEnd() -split "`r?`n")
        $process.WaitForExit()
        if ($process.ExitCode -eq 0) { return '' }
        $first = @($lines | Where-Object { $_ -match 'error:' }) + @("exit code $($process.ExitCode)")
        return $first[0].Trim()
    }
    finally {
        # a virus scanner may still hold the new program: a leftover in the temp folder is no reason to stop
        try { [IO.Directory]::Delete($folder, $true) } catch { }
    }
}

function Main {
    $started = Get-Date
    if ($Dir.Length -gt 70) {
        Write-Host 'Note: the folder path is long. Windows stops at 260 characters, and the compiler has deep folders. A shorter path is safer.' -ForegroundColor Yellow
    }

    if ($Check) {
        $missing = 0
        foreach ($tool in $tools) {
            if (Is-Installed $tool) { Say "ok       $($tool.Title)" } else { Say "missing  $($tool.Title)"; $missing++ }
        }
        if ($missing -gt 0) { Say "$missing of $($tools.Count) tools are missing: run scripts\portable.ps1"; exit 1 }
        Say "All $($tools.Count) tools are in $Dir"
        return
    }

    Say "Portable toolchain folder: $Dir"
    # A tool that is there but does not start any more (a damaged file) is fetched again. Without this the marker file kept it forever:
    # every build stopped at the same place (a player's report, python: Illegal instruction).
    $todo = @()
    foreach ($tool in $tools) {
        if ($Force -or -not (Is-Installed $tool)) { $todo += $tool.Name; continue }
        $problem = (Test-Start $tool).Problem
        if ($problem) { Say "$($tool.Name) is there but does not start ($problem): fetching it again"; $todo += $tool.Name; continue }
        if ($tool.Name -eq 'llvm-mingw') {
            $problem = Test-Compiler $tool
            if ($problem) { Say "$($tool.Name) is there but cannot build a program ($problem): fetching it again"; $todo += $tool.Name }
        }
    }
    if ($todo.Count -gt 0) {
        $root = [IO.Path]::GetPathRoot($Dir)
        if ($root -and -not $root.StartsWith('\\')) {
            $free = (New-Object IO.DriveInfo($root)).AvailableFreeSpace
            if ($free -lt $neededBytes) {
                Fail ("Not enough free disk space on ${root}: $(Mb $free) MB free, about $(Mb $neededBytes) MB needed. " +
                      "Free some space, or pass -Dir with a folder on another drive.")
            }
        }
    }
    New-Item -ItemType Directory -Force -Path $Dir | Out-Null
    New-Item -ItemType Directory -Force -Path $archives | Out-Null
    [Net.ServicePointManager]::SecurityProtocol = [Net.ServicePointManager]::SecurityProtocol -bor 3072  # TLS 1.2

    $downloaded = 0
    $index = 0
    foreach ($tool in $tools) {
        $index++
        $label = "[$index/$($tools.Count)] $($tool.Title)"
        if ($todo -notcontains $tool.Name) { Say "$label : already there"; continue }
        Say "$label : $(Mb $tool.Size) MB"
        $step = Get-Date
        $script:bytesGot = $tool.Size
        Install-Tool $tool
        $downloaded += $script:bytesGot
        Say ("  done in {0:N0} s" -f ((Get-Date) - $step).TotalSeconds)
    }

    Write-EnvFiles
    if (-not $KeepArchives -and (Test-Path -LiteralPath $archives) -and -not (Get-ChildItem -LiteralPath $archives -Force)) {
        Remove-Item -LiteralPath $archives
    }

    Say 'Checking that every tool starts:'
    foreach ($tool in $tools) {
        Show-Version $tool
        if ($tool.Name -ne 'llvm-mingw' -or $todo -notcontains $tool.Name) { continue }   # one that was there was tried above
        $problem = Test-Compiler $tool
        if ($problem) {
            # without its marker it counts as missing, so the next try (also the app's) fetches it again
            Remove-Item -LiteralPath (Marker $tool) -Force
            Fail ("The compiler was just unpacked but cannot build a program: $problem`n" +
                  "  A virus scanner or a failing drive can remove files. Let the virus scanner leave this folder alone: $Dir`n" +
                  '  Then restart the PC and try again; the compiler is fetched again then.')
        }
    }

    $size = (Get-ChildItem -LiteralPath $Dir -Recurse -Force -File | Measure-Object Length -Sum).Sum
    Say ''
    Say ("Ready: {0} MB on disk in {1}, {2} MB downloaded this time, {3:N0} s." -f (Mb $size), $Dir, (Mb $downloaded), ((Get-Date) - $started).TotalSeconds)
    Say 'Next: start tools\portable\shell.cmd (or run  . tools\portable\env.ps1  in a fresh PowerShell) and then'
    Say '  bash scripts/setup.sh --native-only'
}

# Dot-sourcing (. scripts\portable.ps1) only loads $tools and the functions; running the file does the work.
if ($MyInvocation.InvocationName -ne '.') {
    try { Main }
    catch {
        Write-Host ''
        Write-Host "ERROR: $($_.Exception.Message)" -ForegroundColor Red
        exit 1
    }
}
