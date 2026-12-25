# Regression test for the app's own-patch-file button (app/app.ps1); opens no window.
# Run:  powershell -NoProfile -File tests\app-local-pnach.ps1
# Verifies AST syntax, local pnach helper functions/UI wiring, and scripts/pnach.py integration.

$ErrorActionPreference = 'Stop'
$RepoRoot = Split-Path -Parent $PSScriptRoot
$AppPath = Join-Path $RepoRoot 'app\app.ps1'
$PnachPy = Join-Path $RepoRoot 'scripts\pnach.py'

$failures = 0
function Assert-True([bool]$Condition, [string]$Message) {
    if ($Condition) {
        Write-Host "PASS: $Message"
    } else {
        Write-Host "FAIL: $Message" -ForegroundColor Red
        $script:failures++
    }
}

# 1. AST syntax check of app/app.ps1
$tokens = $null
$errors = $null
$ast = [System.Management.Automation.Language.Parser]::ParseFile($AppPath, [ref]$tokens, [ref]$errors)
Assert-True ($errors.Count -eq 0) "app/app.ps1 parses with zero syntax errors (got $($errors.Count))"
if ($errors.Count -gt 0) {
    foreach ($err in $errors) { Write-Host "  $($err.Extent.StartLineNumber): $($err.Message)" -ForegroundColor Red }
}

# 2. Required functions exist in AST
$fnNames = @($ast.FindAll({ param($n) $n -is [System.Management.Automation.Language.FunctionDefinitionAst] }, $true) | ForEach-Object { $_.Name })
foreach ($expected in @('New-PatchState', 'Start-PatchRun', 'Start-PatchFile', 'Select-LocalPatchFile', 'Set-PatchInfo', 'Show-PatchState')) {
    Assert-True ($fnNames -contains $expected) "Function $expected is defined in app/app.ps1"
}

# 3. Key UI wiring and state fields present in source
$content = [IO.File]::ReadAllText($AppPath)
Assert-True ($content -match "ChoosePatchFile") "ChoosePatchFile button is defined"
Assert-True ($content -match "browsePatch\.Add_Click\(\{\s*Select-LocalPatchFile\s*\}\)") "browsePatch click handler invokes Select-LocalPatchFile"
Assert-True ($content -match 'Warning\s*=\s*'''';\s*Local\s*=\s*\$false') "New-PatchState includes Warning and Local fields"
Assert-True ($content -match "sections --json") "Start-PatchRun invokes scripts/pnach.py sections --json"
Assert-True ($content -match "PCSX2 patch files \(\*\.pnach\)\|\*\.pnach") "OpenFileDialog filters for *.pnach"

# 4. Integration with scripts/pnach.py using a temporary .pnach file
Assert-True (Test-Path -LiteralPath $PnachPy -PathType Leaf) "scripts/pnach.py exists"

$python = Get-Command python -ErrorAction SilentlyContinue
if (-not $python) { $python = Get-Command python3 -ErrorAction SilentlyContinue }
if ($python) {
    $tempPnach = Join-Path ([IO.Path]::GetTempPath()) ("local_pnach_test_" + [guid]::NewGuid().ToString('N') + ".pnach")
    try {
        @(
            "gametitle=Test Game [SLUS_00000]"
            "comment=Local pnach regression test"
            ""
            "[Test Widescreen]"
            "author=Test"
            "description=Sample section"
            "patch=1,EE,00100000,extended,00000001"
        ) | Set-Content -LiteralPath $tempPnach -Encoding UTF8

        $jsonOut = & $python.Source -I -X utf8 $PnachPy sections --json $tempPnach
        $exitCode = $LASTEXITCODE
        Assert-True ($exitCode -eq 0) "scripts/pnach.py sections --json exited 0 (got $exitCode)"
        $parsed = ($jsonOut -join "`n") | ConvertFrom-Json
        Assert-True ($parsed.status -eq 'ok') "scripts/pnach.py returned status 'ok' (got '$($parsed.status)')"
        $sectionNames = @($parsed.sections | ForEach-Object { $_.name })
        Assert-True ($sectionNames -contains 'Test Widescreen') "scripts/pnach.py discovered 'Test Widescreen' section"
    } finally {
        if (Test-Path -LiteralPath $tempPnach) { Remove-Item -LiteralPath $tempPnach -Force }
    }
} else {
    Write-Host "SKIP: python not found on PATH; skipped scripts/pnach.py runtime invocation" -ForegroundColor Yellow
}

# 5. Copy-LocalPatchFile and Start-PatchFile, run outside the app in a made-up app folder (a space and letters outside ASCII in the path)
foreach ($fn in $ast.FindAll({ param($n) $n -is [System.Management.Automation.Language.FunctionDefinitionAst] -and @('Copy-LocalPatchFile', 'Start-PatchFile', 'Set-PatchError') -contains $n.Name }, $true)) {
    . ([scriptblock]::Create($fn.Extent.Text))
}
Assert-True ($content -match '(?m)^\$MaxPatchFile = 4MB') "The size limit is 4 MB"
$MaxPatchFile = 4MB
$uni = -join ([char[]](0xE4, 0xDF, 0x20, 0x65E5, 0x672C))
$sandbox = Join-Path ([IO.Path]::GetTempPath()) ("local_pnach_" + [guid]::NewGuid().ToString('N'))
$Root = Join-Path $sandbox "app $uni"
$downloads = Join-Path $sandbox "my files $uni"
$other = Join-Path $sandbox 'other'
$own = Join-Path $Root 'isos\patches\own'
$State = @{ Patch = @{ Run = $null; Status = 'idle'; Message = ''; Detail = '' } }
$script:runs = @()
function Show-PatchState {}
function Test-AppPython { $true }
function Start-PatchRun([string]$mode, [string]$then = '', [string]$file = '') { $script:runs += , @($mode, $then, $file) }
try {
    foreach ($d in $Root, $downloads, $other) { New-Item -ItemType Directory -Force -Path $d | Out-Null }
    $name = 'SLUS-00000_ABCD1234.pnach'
    $file = Join-Path $downloads $name
    [IO.File]::WriteAllText($file, "[A]`npatch=1,EE,00100000,extended,00000001`n")
    [IO.File]::WriteAllText((Join-Path $other $name), "[B]`npatch=1,EE,00100000,extended,00000002`n")

    Start-PatchFile $file
    $copy = Join-Path $own $name
    Assert-True ($runs.Count -eq 1 -and $runs[0][0] -eq 'sections' -and $runs[0][2] -eq $copy) "The app reads its copy in isos\patches\own, not the original"
    Assert-True ((Test-Path -LiteralPath $copy) -and [IO.File]::ReadAllText($copy) -ceq [IO.File]::ReadAllText($file)) "The copy has the original's content"
    Assert-True ((Copy-LocalPatchFile $file) -eq $copy) "The same file again: the same copy"
    Assert-True ((Copy-LocalPatchFile (Join-Path $other $name)) -eq (Join-Path $own "2_$name")) "Another file of the same name gets a number in front"
    Assert-True ([IO.File]::ReadAllText($copy) -ceq [IO.File]::ReadAllText($file)) "The first copy is left alone"
    Remove-Item -LiteralPath $file
    Assert-True (Test-Path -LiteralPath $copy) "The copy stays when the original is deleted"
    Assert-True ((Copy-LocalPatchFile $copy) -eq $copy) "A file already in isos\patches is used where it is"

    $script:runs = @()
    $big = Join-Path $downloads 'big.pnach'
    [IO.File]::WriteAllBytes($big, (New-Object byte[] (5MB)))
    Start-PatchFile $big
    Assert-True ($runs.Count -eq 0 -and $State.Patch.Status -eq 'error' -and $State.Patch.Detail -like 'This does not look like a patch file*') "A 5 MB file is refused with a plain sentence"
    Assert-True (@(Get-ChildItem -LiteralPath $own).Count -eq 2) "Nothing of the refused file is copied"
    Start-PatchFile (Join-Path $downloads 'missing.pnach')
    Assert-True ($runs.Count -eq 0 -and $State.Patch.Message -eq 'The patch file could not be found.') "A missing file is said so"

    if ($python) {
        $data = (& $python.Source -I -X utf8 $PnachPy sections --json $copy) -join "`n" | ConvertFrom-Json
        Assert-True ($data.status -eq 'ok' -and @($data.sections)[0].name -eq 'A') "scripts/pnach.py reads the copy (space and letters outside ASCII in the path)"
        $iop = Join-Path $downloads 'iop.pnach'
        [IO.File]::WriteAllText($iop, "[Only IOP]`npatch=1,IOP,00010000,word,00000001`n")
        $data = (& $python.Source -I -X utf8 $PnachPy sections --json $iop) -join "`n" | ConvertFrom-Json
        $section = @($data.sections)[0]
        Assert-True ($data.status -eq 'ok' -and [int]$section.lines -eq 1 -and [int]$section.usable -eq 0) "A section with only IOP lines counts as not usable"
    }
} finally {
    if (Test-Path -LiteralPath $sandbox) { [IO.Directory]::Delete($sandbox, $true) }
}

if ($failures -gt 0) {
    Write-Host "`nLocal pnach test FAILED ($failures failure(s))." -ForegroundColor Red
    exit 1
}
Write-Host "`nLocal pnach test PASSED." -ForegroundColor Green
exit 0
