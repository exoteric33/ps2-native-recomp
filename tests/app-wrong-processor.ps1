# A game built for AVX2 that stops on a PC without it: the app says so and offers the build, only then (app\app.ps1, host\cpu_check.cpp).
# No window, no game. Run:  powershell -NoProfile -File tests\app-wrong-processor.ps1        (prints "app wrong-processor: 0 failed")
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version 2
$app = Get-Content -LiteralPath (Join-Path $PSScriptRoot '..\app\app.ps1') -Raw
foreach ($name in 'Get-ExitCodeText', 'Test-WrongProcessor') {
    $fn = [regex]::Match($app, '(?ms)^function ' + $name + '\b.*?^}\r?$')
    if (-not $fn.Success) { throw "$name not found in app.ps1" }
    . ([scriptblock]::Create($fn.Value))
}
Add-Type -TypeDefinition (Get-Content -Raw -LiteralPath (Join-Path $PSScriptRoot '..\app\ui.cs')) -ReferencedAssemblies System.Windows.Forms, System.Drawing
$failed = 0
function Check([string]$label, [bool]$ok) { if (-not $ok) { $script:failed++; "FAIL: $label" } }
$illegal = [BitConverter]::ToInt32([BitConverter]::GetBytes([uint32]3221225501), 0)   # 0xC000001D
$badAddress = [BitConverter]::ToInt32([BitConverter]::GetBytes([uint32]3221225477), 0)   # 0xC0000005
Check 'illegal instruction, no AVX2' (Test-WrongProcessor $illegal $false)
Check 'illegal instruction on a processor with AVX2 is a crash like any other' (-not (Test-WrongProcessor $illegal $true))
Check 'another crash, no AVX2' (-not (Test-WrongProcessor $badAddress $false))
Check 'closed normally' (-not (Test-WrongProcessor 0 $false))
Check 'the code has words' ((Get-ExitCodeText $illegal) -like 'code C000001D, *processor*')
Check 'the processor can be asked' ([Ps2Ui.Cpu]::HasAvx2 -is [bool])
"this processor has AVX2: $([Ps2Ui.Cpu]::HasAvx2)"
"app wrong-processor: $failed failed"
exit $(if ($failed) { 1 } else { 0 })
