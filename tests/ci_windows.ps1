# The Windows job of .github/workflows/ci.yml, one part per step. It builds as a player's PC does: Windows PowerShell 5.1 and only the tools
# that scripts\portable.ps1 fetched (tools\portable\env.ps1) plus System32, never the machine's own compilers, Python or Git Bash.
# No game data: made-up programs and the free ps2autotests.
#
#   powershell -ExecutionPolicy Bypass -File tests\ci_windows.ps1 <part>
#
#   tools     fetch the tools (the downloaded files stay in tools\portable\downloads, so they can be cached)
#   setup     scripts/setup.sh --native-only
#   first     build and run one test program with both renderers in it; its ps2run.exe must start on a PC without any of the tools
#   programs  a few more test programs
#   again     press Build again: over a program's own leftovers, and over files an older version left behind
#   nodisc    the test programs that need no disc
#   app       every tests\app-*.ps1 and tests\portable_*.ps1 that needs no network and no argument
param([Parameter(Mandatory)][ValidateSet('tools', 'setup', 'first', 'programs', 'again', 'nodisc', 'app')][string]$Part)
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version 2
$checkout = Split-Path -Parent $PSScriptRoot
Set-Location -LiteralPath $checkout
$system32 = Join-Path $env:SystemRoot 'System32'
Write-Host "Windows PowerShell $($PSVersionTable.PSVersion), Windows $([Environment]::OSVersion.Version)"

if ($Part -eq 'tools') {
    # a PowerShell of its own, started the way the player's is
    & "$system32\WindowsPowerShell\v1.0\powershell.exe" -NoProfile -ExecutionPolicy Bypass -File "$checkout\scripts\portable.ps1" -KeepArchives | Tee-Object -Variable said
    if ($LASTEXITCODE -eq 0) { exit 0 }
    # BusyBox's own site answers GitHub's machines with 403 (it gives the file to a player's PC). The same program is in the BusyBox edition
    # of MinGit, from the release that portable.ps1 takes MinGit from. Only for this one answer: any other failure is a failure.
    if ("$said" -notmatch 'ERROR: Could not reach https://frippery\.org/\S+\s+The remote server returned an error: \(403\)') { exit 1 }
    Write-Host '::warning::frippery.org refused the download of BusyBox (403): the one from Git for Windows takes its place in this run'
    . "$checkout\scripts\portable.ps1" -KeepArchives
    $zip = @{ File = 'MinGit-2.56.0.2-busybox-64-bit.zip'; Size = 35287516
              Sha256 = 'a8a9172a6747926648b78a3411f3b94813dd22da8a8ec5dbe61122bc414edd63' }
    $zip.Url = "https://github.com/git-for-windows/git/releases/download/v2.56.0.windows.2/$($zip.File)"
    $from = Join-Path $env:TEMP 'mingit-busybox'
    New-Item -ItemType Directory -Force -Path $from | Out-Null
    Unpack-Zip (Get-Verified $zip) $from
    $program = Get-ChildItem -LiteralPath $from -Recurse -File -Filter busybox.exe | Select-Object -First 1
    $busybox.File = 'busybox-of-mingit.exe'
    Copy-Item -LiteralPath $program.FullName -Destination (Join-Path $archives $busybox.File) -Force
    $busybox.Sha256 = (Get-FileHash -LiteralPath $program.FullName -Algorithm SHA256).Hash.ToLower()
    $busybox.Size = $program.Length
    Main
    exit 0
}

# (it sets a $root of its own)
. "$checkout\tools\portable\env.ps1" -Quiet -Keep GITHUB_TOKEN, CI
$env:SDL_AUDIODRIVER = 'dummy'
$env:TEMP = $env:TMP = Join-Path $env:LOCALAPPDATA 'Temp'   # the build machine gives the short form (C:\Users\RUNNER~1\...)
foreach ($name in 'clang++', 'cmake', 'ninja', 'python', 'bash', 'git') {
    $found = (Get-Command $name -CommandType Application | Select-Object -First 1).Source
    if (-not $found.StartsWith("$checkout\tools\portable\")) { throw "$name is not ours: $found" }
}

$script:failed = @()
# Runs one check and remembers its name when it fails, so that the others still run. (Its own names are odd ones on purpose: the block that
# runs sees them in place of the caller's.)
function Test-One([string]$checkName, [scriptblock]$checkWork) {
    Write-Host "== $checkName"
    $checkBegan = Get-Date
    $global:LASTEXITCODE = 0
    try { & $checkWork | Out-Host; $checkCode = $LASTEXITCODE } catch { Write-Host "$_"; $checkCode = 'exception' }
    Write-Host ('== {0}: exit code {1}, {2:N0} s' -f $checkName, $checkCode, ((Get-Date) - $checkBegan).TotalSeconds)
    if ("$checkCode" -ne '0') { $script:failed += $checkName }
}
# The end of the logs of every ps2autotests program that did not pass, so that the job's own output says why.
function Show-ProgramLogs {
    foreach ($result in Get-ChildItem -Path games\_autotests*\*\result.json -ErrorAction SilentlyContinue) {
        if ((Get-Content -LiteralPath $result.FullName -Raw) -match '"status": "PASS"') { continue }
        foreach ($log in 'port.log', 'test.diff') {
            $log = Join-Path $result.DirectoryName $log
            if (Test-Path -LiteralPath $log) { Write-Host "-- the end of $log"; Get-Content -LiteralPath $log -Tail 30 | Out-Host }
        }
    }
}
function Complete-Part {
    if ($script:failed.Count) {
        if ($Part -in 'first', 'programs', 'again') { Show-ProgramLogs }
        Write-Host "FAILED ($($script:failed.Count)): $($script:failed -join ', ')"
        exit 1
    }
    Write-Host 'all passed'
    exit 0
}
# Our small Python does not look for modules beside the script it runs, which some of the test scripts expect.
function Invoke-Python([string]$file) {
    & python -c 'import os, runpy, sys; sys.argv = sys.argv[1:]; sys.path.insert(0, os.path.dirname(os.path.abspath(sys.argv[0]))); runpy.run_path(sys.argv[0], run_name=''__main__'')' "$checkout\$file" @args
}

$alu = 'at-cpu-ee-alu'
switch ($Part) {
    'setup' {
        Test-One 'scripts/setup.sh' { & bash scripts/setup.sh --native-only }
    }
    'first' {
        $env:PS2_GS_PCSX2 = 'auto'   # as a player's build; autotests.py leaves the second renderer out by itself
        Test-One 'build and run cpu/ee/alu' { Invoke-Python scripts/autotests.py --jobs 1 --tokens 0 --timeout 1500 cpu-ee-alu }
        # A renderer that does not compile never stops a player's build, so it is asked for here.
        Test-One 'both renderers are in it' {
            if (Select-String -LiteralPath "build\native-$alu\.port-config" -Pattern 'pcsx2-renderer' -SimpleMatch -Quiet) { return }
            Get-ChildItem build\renderer-native-*\failed.log | Get-Content -Tail 60
            throw 'the build went on without the renderer'
        }
        Test-One 'tests/win_imports.py' { & python tests/win_imports.py "build\native-$alu\ps2run.exe" }
        Test-One 'ps2run.exe with a PATH of only System32' {
            $path = $env:Path
            $env:Path = $system32
            $game = Get-ChildItem -LiteralPath "games\$alu\disc" -File | Where-Object { $_.Name -ne 'SYSTEM.CNF' } | Select-Object -First 1
            & cmd.exe /d /c "build\native-$alu\ps2run.exe games\$alu\disc\$($game.Name) --disc isos\autotests\cpu-ee-alu\test.iso --frames 600 > build\bare-run.log 2>&1"
            $code = $LASTEXITCODE
            $env:Path = $path
            Get-Content build\bare-run.log -Tail 5
            if (-not (Select-String -LiteralPath build\bare-run.log -Pattern '-- TEST END' -SimpleMatch -Quiet)) { throw "the program did not run to its end, exit code $code" }
            $global:LASTEXITCODE = $code
        }
    }
    'programs' {
        $env:PS2_GS_PCSX2 = 'auto'
        Test-One 'test programs' {
            Invoke-Python scripts/autotests.py --jobs 3 --tokens 4 --timeout 600 cpu-ee-branch cpu-ee_fpu-arithmetic cpu-ee_simd-shuffle cpu-vu0_macro-integer `
                dma-vif-basic gs-signal kernel-ee-thread-sleep vu-lower-integer
        }
    }
    'again' {
        $env:PS2_GS_PCSX2 = 'auto'
        Test-One 'cpu/ee/alu again over its own leftovers' { Invoke-Python scripts/autotests.py --jobs 1 --tokens 0 --timeout 900 --out games/_autotests_again cpu-ee-alu }
        Test-One 'tests/port_stale.py' { Invoke-Python tests/port_stale.py }
    }
    'nodisc' {
        # The folder of the players' runtime (scripts/runtime.sh) has the test programs as targets too, so the runtime is not compiled again.
        $build = @(Get-ChildItem build -Directory -Filter 'runtime-native-*' | Where-Object { Test-Path "$($_.FullName)\build.ninja" })
        if ($build.Count -ne 1) { throw "$($build.Count) runtime folders in build" }
        $build = "build/$($build[0].Name)"
        $programs = 'ps2thbasetest', 'ps2sifcmdtest', 'ps2sifbindtest', 'ps2vifreadbacktest', 'ps2vuregtest', 'ps2gscopytest', 'ps2clutcpsmtest', 'ps2bilinearcuttest',
            'ps2savetest', 'ps2discinputtest', 'ps2iopboundstest', 'ps2romdirtest', 'ps2cardfilestest', 'ps2rollbackstatetest',
            'ps2cdvdinittest', 'ps2cdvdreadytest', 'ps2cdvdcommandstest', 'ps2fileiolayoutstest', 'ps2discfoldertest',
            'ps2spu2sametest', 'ps2iopthreadlisttest'
        # ps2savelocktest is left out: its two stand-in compilers write to one log letter by letter, and here they start at the same moment, so
        # the letters mix and its check of that log fails. The saves themselves passed. The Linux and Mac jobs run it.
        Test-One 'compile the test programs' { & ninja -C $build -k 0 @programs chdunpack }
        foreach ($name in $programs) {
            $more = @(if ($name -eq 'ps2savetest') { "$env:TEMP\savetest" })
            # 20 random set-ups of the sound chip instead of 400
            if ($name -eq 'ps2spu2sametest') { $more = @('20') }
            if ($name -in 'ps2gscopytest', 'ps2clutcpsmtest') { $env:PS2_GS = 'cpu' }
            Test-One $name { & "$build/$name.exe" @more }
            $env:PS2_GS = $null
        }
        foreach ($name in 'stretch', 'switch_file') {
            Test-One "tests/${name}_test.cpp" {
                & clang++ -std=c++20 -O2 "tests/${name}_test.cpp" "host/$name.cpp" -o "$build/$name-test.exe"
                if ($LASTEXITCODE -eq 0) { & "$build/$name-test.exe" }
            }
        }
        foreach ($name in 'analysis_tailcall', 'analysis_weak_checks', 'elf_bss', 'init_tables', 'codegen_fallthrough', 'codegen_labels', 'toggle_slot') {
            Test-One "tests/$name.py" { Invoke-Python "tests/$name.py" --recompiler build/tools/eerecomp.exe }
        }
        Test-One 'tests/disc_boot.py' { Invoke-Python tests/disc_boot.py --recompiler build/tools/eerecomp.exe --runtime "$build/libps2runtime.a" --cxx clang++ }
        Test-One 'tests/ram_writers.py' { Invoke-Python tests/ram_writers.py }
        Test-One 'tests/fpu_half_damage.py' { Invoke-Python tests/fpu_half_damage.py clang++ }
        # scripts/test_vu_codegen.py needs Node, which is not among the player's tools: the Linux job has it
        $env:CXX = 'clang++'
        Test-One 'scripts/test_vu0_codegen.py' { Invoke-Python scripts/test_vu0_codegen.py }
        $env:CXX = $null
        Test-One 'tests/vu_slot_target.py' { Invoke-Python tests/vu_slot_target.py clang++ }
        Test-One 'tests/vurecomp_incremental.py' { Invoke-Python tests/vurecomp_incremental.py --vurecomp build/tools/vurecomp.exe }
        Test-One 'tests/vurecomp_ovlytab.py' { Invoke-Python tests/vurecomp_ovlytab.py --vurecomp build/tools/vurecomp.exe }
        Test-One 'tests/chd_check.py' { Invoke-Python tests/chd_check.py --chdunpack "$build/chdunpack.exe" }
        Test-One 'tests/card_files.py' { Invoke-Python tests/card_files.py --cardtest "$build/ps2cardfilestest.exe" }
    }
    'app' {
        # app-screens.ps1 opens the app's windows, also as big as on a 150 % screen; the build machine's own screen is 1024 x 768.
        if ($env:CI) { Set-DisplayResolution -Width 1920 -Height 1080 -Force }
        # The tests start powershell.exe by its name, as Windows' own PATH allows.
        $env:Path += ";$system32\WindowsPowerShell\v1.0"
        # app-report-send.ps1 can write into the live report inbox; app-update-check.ps1 needs a folder and the network.
        $tests = @(Get-ChildItem -Path tests\app-*.ps1, tests\portable_*.ps1 | Where-Object { $_.Name -notin 'app-report-send.ps1', 'app-update-check.ps1' })
        if ($tests.Count -lt 5) { throw "only $($tests.Count) tests found" }
        foreach ($test in $tests) {
            Test-One $test.Name {
                & powershell.exe -NoProfile -ExecutionPolicy Bypass -File $test.FullName | Tee-Object -Variable said
                if ("$said" -match 'skipped') { throw 'it skipped its work' }
            }
        }
    }
}
Complete-Part
