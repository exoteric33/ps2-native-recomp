# No downloads: a portable compiler that starts but cannot build a program is fetched again (a player's report: "'mm_malloc.h' file not
# found" at every try, while scripts\portable.ps1 said "already there"). Uses the real compiler of tools\portable, as hard links in a
# folder with a space, an apostrophe and Chinese letters; the user's temp folder has them too. The other five tools are a small stand-in,
# and "downloading" links the good compiler again.
#   powershell -ExecutionPolicy Bypass -File tests\portable_compiler.ps1      prints "portable compiler: 0 failed"
#   -From <llvm-mingw folder>    the compiler to use (default: this checkout's tools\portable\llvm-mingw, or the main checkout's for wt\<lane>)

param([string]$From = '')
$ErrorActionPreference = 'Stop'
$checkout = Split-Path -Parent $PSScriptRoot
if (-not $From) {
    $From = @("$checkout\tools\portable\llvm-mingw", "$checkout\..\..\tools\portable\llvm-mingw") | Where-Object { Test-Path -LiteralPath "$_\bin\clang++.exe" } | Select-Object -First 1
    if (-not $From) { Write-Host 'portable compiler: skipped (run scripts\portable.ps1 first)'; exit 0 }
}
$From = (Get-Item -LiteralPath $From).FullName
$odd = "Zach's " + [char]0x6E2C + [char]0x8A66
$work = Join-Path ([IO.Path]::GetTempPath()) ('pc-' + [guid]::NewGuid().ToString('N').Substring(0, 6))
$copy = Join-Path $work $odd
$oldTemp = $env:TEMP, $env:TMP
$failed = 0
function Check([bool]$ok, [string]$message) { if (-not $ok) { $script:failed++; Write-Host "FAIL: $message" } }

Add-Type -TypeDefinition @'
using System; using System.IO; using System.Runtime.InteropServices;
public static class Links {
    [DllImport("kernel32.dll", CharSet = CharSet.Unicode)] static extern bool CreateHardLinkW(string to, string from, IntPtr none);
    // hard links; a plain copy where the drive cannot link (or the folder is on another drive)
    public static void Tree(string from, string to, string pattern, bool deep) {
        Directory.CreateDirectory(to);
        foreach (string f in Directory.GetFiles(from, pattern)) {
            string t = Path.Combine(to, Path.GetFileName(f));
            if (!File.Exists(t) && !CreateHardLinkW(t, f, IntPtr.Zero)) File.Copy(f, t);
        }
        if (deep) foreach (string d in Directory.GetDirectories(from)) Tree(d, Path.Combine(to, Path.GetFileName(d)), pattern, true);
    }
}
'@
# The parts of the compiler that a 64-bit C++ program needs
function Copy-Compiler([string]$to) {
    foreach ($pattern in 'clang++.exe', 'clang-[0-9]*.exe', 'ld.lld.exe', '*.dll', '*.cfg') {
        if ($pattern -like '*`[*') {
            foreach ($f in Get-ChildItem -Path "$From\bin\$pattern") { [Links]::Tree("$From\bin", "$to\bin", $f.Name, $false) }
        }
        else { [Links]::Tree("$From\bin", "$to\bin", $pattern, $false) }
    }
    foreach ($folder in 'include', 'lib\clang', 'x86_64-w64-mingw32\lib') { [Links]::Tree("$From\$folder", "$to\$folder", '*', $true) }
}

try {
    New-Item -ItemType Directory -Path "$copy\scripts", "$copy\temp" | Out-Null
    # before the temp folder changes: csc.exe cannot write to a folder with Chinese letters
    $standIn = Join-Path $work 'standin.exe'
    Add-Type -TypeDefinition 'class P { static int Main() { System.Console.WriteLine("works"); return 0; } }' -OutputAssembly $standIn -OutputType ConsoleApplication
    $env:TEMP = $env:TMP = "$copy\temp"
    Copy-Item -LiteralPath "$checkout\scripts\portable.ps1" -Destination "$copy\scripts"
    . "$copy\scripts\portable.ps1"   # its own folder decides where the tools are: $Dir = <copy>\tools\portable
    Check ($Dir -eq "$copy\tools\portable") "the tools folder is $Dir"

    # Stand-ins from here on: what is said is kept, "the download" is an empty file, and "unpacking" links the compiler and runs $damage on it.
    $said = @(); $fetched = @(); $damage = $null
    function Say([string]$text) { $script:said += $text }
    function Get-Verified($tool) {
        $script:fetched += $tool.Name
        $zip = Join-Path $archives $tool.File; Set-Content -LiteralPath $zip -Value 'x'; $zip
    }
    function Unpack-Zip([string]$zip, [string]$into) {
        $root = Join-Path $into $tools[0].Top
        Copy-Compiler $root
        if ($script:damage) { & $script:damage $root }
    }
    function Run-Main { $script:said = @(); $script:fetched = @(); try { Main; '' } catch { $_.Exception.Message } }

    foreach ($tool in $tools | Select-Object -Skip 1) {
        foreach ($file in $tool.Probe, $tool.Runs[0]) {
            $to = Join-Path (Join-Path $Dir $tool.Name) $file
            New-Item -ItemType Directory -Force -Path (Split-Path -Parent $to) | Out-Null
            Copy-Item -LiteralPath $standIn -Destination $to -Force
        }
        Set-Content -LiteralPath (Marker $tool) -Value (Stamp $tool) -Encoding ASCII
    }
    $clang = Join-Path $Dir 'llvm-mingw'
    Copy-Compiler $clang
    Set-Content -LiteralPath (Marker $tools[0]) -Value (Stamp $tools[0]) -Encoding ASCII

    # 1. the program is the one of scripts\cxx.sh
    $cxx = [IO.File]::ReadAllText("$checkout\scripts\cxx.sh") -replace "`r", ''
    Check ($cxx.Contains("<< 'PROBE'`n" + ($compilerProbe -replace "`r", '') + "`nPROBE`n")) 'the program is not the probe of scripts\cxx.sh'

    # 2. a good compiler, the script run as setup.sh and the app do: nothing is fetched, nothing is said about it
    $clock = [Diagnostics.Stopwatch]::StartNew()
    $out = @(& powershell.exe -NoProfile -ExecutionPolicy Bypass -File "$copy\scripts\portable.ps1")
    Check ($LASTEXITCODE -eq 0) "good: exit code $LASTEXITCODE, $out"
    Check (@($out -match ' : already there$').Count -eq 6) "good: $out"
    Check (($out -join ' ') -notmatch 'cannot build') "good: $out"
    $clock.Restart(); $problem = Test-Compiler $tools[0]
    Check ($problem -eq '') "good: $problem"
    Write-Host ('the check of a good compiler takes {0:N1} s' -f $clock.Elapsed.TotalSeconds)

    # 3. three kinds of damage: noticed, said in one line, fetched once, and then all is well
    $header = { param($root) Get-ChildItem -LiteralPath "$root\lib\clang" -Recurse -Filter mm_malloc.h | Remove-Item }
    foreach ($case in @(@('mm_malloc.h', $header, "mm_malloc.h' file not found"),
                        @('lib\clang', { param($root) [IO.Directory]::Delete("$root\lib\clang", $true) }, 'error: .*file not found'),
                        @('libc++', { param($root) Get-ChildItem "$root\x86_64-w64-mingw32\lib\libc++.*" | Remove-Item }, 'error: unable to find library -lc\+\+'))) {
        $name, $break, $why = $case
        & $break $clang
        $message = Run-Main
        Check ($message -eq '') "without ${name}: $message"
        $lines = @($said -match 'is there but cannot build a program')
        Check ($lines.Count -eq 1 -and $lines[0] -match $why -and $lines[0] -notmatch "`n") "without ${name}: said '$lines'"
        Check (($fetched -join ',') -eq 'llvm-mingw') "without ${name}: fetched '$fetched'"
    }

    # 4. the new copy is broken too: one fetch, a clear message; the next try fetches again and repairs it
    & $header $clang
    $damage = $header
    $message = Run-Main
    Check (($fetched -join ',') -eq 'llvm-mingw') "broken again: fetched '$fetched'"
    Check (($message -split "`n")[0] -match "just unpacked but cannot build a program: .*error: 'mm_malloc.h' file not found") "broken again: '$message'"
    Check ($message -match 'virus scanner' -and $message -match 'failing drive' -and $message.Contains($Dir) -and $message -match 'restart the PC') "broken again: '$message'"
    Check (-not (Is-Installed $tools[0])) 'broken again: the app would still take it for installed'
    $damage = $null
    $message = Run-Main
    Check ($message -eq '' -and ($fetched -join ',') -eq 'llvm-mingw' -and (Is-Installed $tools[0])) "the next try: '$message', fetched '$fetched'"

    Check (@(Get-ChildItem -LiteralPath $env:TEMP -Filter 'ps2-compiler-*').Count -eq 0) 'something was left in the temp folder'
}
finally {
    $env:TEMP, $env:TMP = $oldTemp
    if (Test-Path -LiteralPath $work) { [IO.Directory]::Delete($work, $true) }
}
Write-Host "portable compiler: $failed failed"
exit $(if ($failed) { 1 } else { 0 })
