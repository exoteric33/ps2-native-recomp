# Guards the app (app\app.ps1 and the files it dot-sources) against hiding one of its own variables. PowerShell does not tell upper and lower
# case apart and looks variables up along the call stack: a parameter $state hides the app's table $State from everything that is called
# from there, also from a timer that ticks while a dialog is open there. This test fails when a function or script block declares or assigns
# a variable with the name of a top-level one without "$script:". Reads the files with PowerShell's parser; runs nothing of the app.
# Run: powershell -NoProfile -File tests\app-names.ps1 [app.ps1]   (prints "app names: 0 failed")
param([string]$App = (Join-Path $PSScriptRoot '..\app\app.ps1'))
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version 2
$A = 'System.Management.Automation.Language'

# Known harmless places, "where/variable" = why. Keep it short: renaming is better than a line here.
$allowed = @{
    'Get-ReportVersion/root'  = 'a parameter that is given the app folder: the same value as $Root'
    'New-ProblemReport/root'  = 'a parameter that is given the app folder: the same value as $Root'
}

function Read-Ast([string]$path) {
    $errors = $null
    $ast = [Management.Automation.Language.Parser]::ParseFile($path, [ref]$null, [ref]$errors)
    if ($errors) { throw "${path}: $($errors[0].Message)" }
    $ast
}

# The variables a node declares or assigns. An assignment to $x.y or $x[0] declares nothing.
function Get-Target($node) {
    if ($node -is [Management.Automation.Language.VariableExpressionAst]) { return $node }
    if ($node -is [Management.Automation.Language.AttributedExpressionAst]) { return Get-Target $node.Child }
    if ($node -is [Management.Automation.Language.ArrayLiteralAst]) { $node.Elements | ForEach-Object { Get-Target $_ } }
}
function Get-Declared($ast) {
    foreach ($n in $ast.FindAll({ $true }, $true)) {
        if ($n -is [Management.Automation.Language.AssignmentStatementAst]) { Get-Target $n.Left }
        elseif ($n -is [Management.Automation.Language.ForEachStatementAst]) { $n.Variable }
        elseif ($n -is [Management.Automation.Language.ParameterAst]) { $n.Name }
        elseif ($n -is [Management.Automation.Language.UnaryExpressionAst] -and "$($n.TokenKind)" -match 'PlusPlus|MinusMinus') { Get-Target $n.Child }
    }
}

# Where a node sits: '' at the top level of the file, else the nearest function, or the call a script block is given to.
function Get-Place($node) {
    $block = ''
    for ($p = $node.Parent; $p; $p = $p.Parent) {
        if ($p -is [Management.Automation.Language.FunctionDefinitionAst]) { return $p.Name }
        if ($p -is [Management.Automation.Language.ScriptBlockExpressionAst] -and -not $block) {
            $call = $p.Parent
            $block = if ($call -is [Management.Automation.Language.InvokeMemberExpressionAst]) { "$($call.Expression.Extent.Text).$($call.Member.Extent.Text)" } else { 'a script block' }
        }
    }
    $block
}

$main = Read-Ast $App
$files = @($App)
foreach ($m in [regex]::Matches($main.Extent.Text, "(?m)^\. \(Join-Path \`$PSScriptRoot '([^']+)'\)")) { $files += Join-Path (Split-Path $App) $m.Groups[1].Value }
$asts = @($files | ForEach-Object { Read-Ast $_ })
$found = @(for ($i = 0; $i -lt $files.Count; $i++) {
    $file = $files[$i]
    foreach ($v in Get-Declared $asts[$i]) {
        @{ File = Split-Path $file -Leaf; Line = $v.Extent.StartLineNumber; Name = $v.VariablePath.UserPath; Place = (Get-Place $v) }
    }
})

# Which names does something read that it neither declares itself nor gets from an enclosing function? Only hiding those can break
# anything: the other top-level variables are the loop variables of the code that builds the screens.
function Get-Scopes($node) {
    for ($p = $node.Parent; $p; $p = $p.Parent) {
        if ($p -is [Management.Automation.Language.FunctionDefinitionAst] -or $p -is [Management.Automation.Language.ScriptBlockExpressionAst]) { $p }
    }
}
$fromOutside = @{}
foreach ($ast in $asts) {
    $local = @{}
    foreach ($v in Get-Declared $ast) {
        $scope = Get-Scopes $v | Select-Object -First 1
        if ($scope) { $local["$($scope.Extent.StartOffset)/$($v.VariablePath.UserPath)"] = $true }
    }
    foreach ($v in $ast.FindAll({ param($n) $n -is [Management.Automation.Language.VariableExpressionAst] }, $true)) {
        $scopes = @(Get-Scopes $v)
        if (-not $scopes.Count) { continue }
        $name = $v.VariablePath.UserPath -replace '^script:'
        if (-not @($scopes | Where-Object { $local.ContainsKey("$($_.Extent.StartOffset)/$name") }).Count) { $fromOutside[$name] = $true }
    }
}

# the app's own names: assigned at the top level, or with "$script:" from anywhere
$own = @{}
foreach ($f in $found) {
    $name = $null
    if ($f.Name -match '^script:(.+)$') { $name = $Matches[1] }
    elseif (-not $f.Place -and $f.Name -notmatch ':') { $name = $f.Name }
    if ($name -and $fromOutside.ContainsKey($name)) { $own[$name] = $true }
}

$failed = 0; $used = @{}
foreach ($f in $found) {
    if (-not $f.Place) { continue }
    $name = $f.Name -replace '^(local|private):', ''
    if ($name -match ':' -or -not $own.ContainsKey($name)) { continue }
    $key = "$($f.Place)/$name"
    if ($allowed.ContainsKey($key)) { $used[$key] = $true; continue }
    $failed++
    "FAIL: $($f.File):$($f.Line) $($f.Place) hides the app's `$$name"
}
foreach ($key in $allowed.Keys) { if (-not $used.ContainsKey($key)) { $failed++; "FAIL: the list of harmless places names '$key', which is not there" } }
if ($own.Count -lt 10 -or -not $own.ContainsKey('State')) { $failed++; 'FAIL: the app''s variables were not found' }

"app names: $failed failed"
if ($failed) { exit 1 }
