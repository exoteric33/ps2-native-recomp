# Regression test for Local Pnatch support in app/app.ps1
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
    $tempPnach = Join-Path ([IO.Path]::GetTempPath()) ("local_pnatch_test_" + [guid]::NewGuid().ToString('N') + ".pnach")
    try {
        @(
            "gametitle=Test Game [SLUS_00000]"
            "comment=Local Pnatch regression test"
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

if ($failures -gt 0) {
    Write-Host "`nLocal Pnatch test FAILED ($failures failure(s))." -ForegroundColor Red
    exit 1
}
Write-Host "`nLocal Pnatch test PASSED." -ForegroundColor Green
exit 0
